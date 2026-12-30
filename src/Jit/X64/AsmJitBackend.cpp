// 基于 AsmJit 实现 ProjectFeather 的 x64 JIT 后端，将 SSA IR 降低为本地 x64 机器码，
// 支持常规物理激活帧入口（Entry）与免装箱直接调用入口（DirectEntry），并处理 GC 根栈、反优化与 FFI 调用。
#include "../Backend.h"
#include "../../ForeignAbi.hpp"
#include "CallingConvention.h"
#include "LinearScan.h"
#include "Unwind.h"
#include "../../Codegen/BoxedType.hpp"
#include "../../Codegen/IrInternal.h"
#include "../../Codegen/ObjectLayout.h"
#include <algorithm>
#include <bit>
#include <cmath>

namespace Feather::Jit
{
namespace
{
using namespace asmjit;
using namespace asmjit::x86;
using namespace X64;
using K = Codegen::IrOp;
using Layout = NativeObjectLayout;

// AsmJit 发射错误适配器：将底层编码错误转换为异常以便上层安全中止编译
class EmitErrors final : public ErrorHandler
{
public:
    void handle_error(Error, const char* Message, BaseEmitter*) override
    {
        throw std::logic_error(Message);
    }
};

// x64 SSA IR 代码发射器：负责栈帧布局、寄存器与栈槽读写、GC 根发布、内联帧反优化及指令级 lowering
struct Emitter
{
    const FunctionIR& F;
    const std::vector<const FunctionRuntime*>& Functions;
    const bool* Pending;
    Assembler A;
    Allocation Places;
    const FeatherRuntimeAbi* Abi = FeatherGetRuntimeAbi();
    std::vector<Label> Blocks;
    Label Done, Transfer;
    std::map<std::tuple<BlockId, StateId, bool>, Label> Cold;
    std::map<std::pair<ValueId, unsigned>, unsigned> Outputs;
    unsigned Capacity = 1, FrameBytes, Scratch, Spills, Saved, Pos = 0;
    // Each scalar-replaced literal owns its boxed captures and optional recovered identity.
    std::map<ValueId, unsigned> ClosureOffsets;
    unsigned ClosureBytes = 0, ClosureBase = 0;
    std::vector<unsigned> Uses;
    BlockId B = 0;
    bool ColdPath = false, Fast, KnownClear;
    bool MayCollect = true;

    // 已发布的 JIT 入口是不可变的；未知目标即使后续预热也保持保守假设。
    // 自递归边共享当前 DirectEntry 的无 GC 证明结果。
    bool TargetMayCollect(const IrNode& N) const
    {
        if (N.Op != K::CallDirect)
            return true;
        if (N.Target == F.Function)
            return MayCollect;
        auto* Target = Functions[N.Target];
        return !Target || !Target->Sites.Native || Target->Sites.Native->MayCollect;
    }

    unsigned Actuals, Context, Depth, ParameterPrefix = 0;
    Label Entry, SelfDirect;
#ifdef _WIN32
    UnwindInfo Unwind;
    RUNTIME_FUNCTION UnwindRow{};
#endif
    unsigned ForeignArgs = 0, ForeignCount = 0;
    unsigned Next, StartPc, Temp, CallSave, OutputsBase, SavedXmm;

    static unsigned Before(uint32_t Mask, unsigned I)
    {
        return std::popcount(Mask & ((1u << I) - 1));
    }

    uint32_t NonvolatileGp() const
    {
        return (Places.GpMask & PreservedGp) | (Fast ? 0 : 0xc000);
    }

    unsigned CallGp(unsigned I)
    {
        return CallSave + Before(Places.GpMask & ~PreservedGp, I) * 8;
    }

    unsigned CallXmm(unsigned I)
    {
        return CallGp(16) + Before(Places.XmmMask & ~PreservedXmm, I) * 8;
    }

    bool Capturing() const
    {
        return BodyOf(F, F.Function).CaptureCount != 0;
    }

    bool Indirect(const IrNode& N) const
    {
        if (N.Op == K::CallVirtual)
            return true;
        if (N.Op != K::CallDynamic)
            return false;
        auto OpCode = InstructionOf(F, N).Code;
        return OpCode == Op::Call || OpCode == Op::CallGlobal || OpCode == Op::CallMethod;
    }

    Emitter(CodeHolder& Code, const FunctionIR& F, const std::vector<const FunctionRuntime*>& Functions,
            const bool* Flag, bool Fast = false)
        : F(F), Functions(Functions), Pending(Flag), A(&Code), Places(F, Fast), Fast(Fast),
          KnownClear(Fast && !MayCollectOnDirectPath(F))
    {
        if (KnownClear)
        {
            MayCollect =
                std::ranges::any_of(F.Nodes, [&](const IrNode& N)
                                    { return N.Op == K::CallDirect && N.Target != F.Function && TargetMayCollect(N); });
        }
        if (Fast && !Capturing())
        {
            for (auto V : F.Blocks.front().Code)
            {
                auto& N = F.Nodes[V];
                if (N.Op != K::Parameter && N.Op != K::Null && N.Op != K::Absent && N.Op != K::Constant)
                    break;
                ++ParameterPrefix;
            }
        }
        Uses.resize(F.Nodes.size());
        auto Use = [&](ValueId V)
        {
            if (V != NoId)
                ++Uses[V];
        };
        std::vector<bool> Counted(F.States.size());
        auto UseState = [&](StateId Id)
        {
            while (Id != NoId && !Counted[Id])
            {
                Counted[Id] = true;
                const auto& S = F.States[Id];
                for (auto& Slot : S.Slots)
                {
                    if (!Slot.Home)
                        Use(Slot.Value);
                    Use(Slot.Present);
                }
                for (auto V : S.Arguments)
                    Use(V);
                Id = S.Caller;
            }
        };
        for (auto& Block : F.Blocks)
        {
            Use(Block.End.Input);
            UseState(Block.End.State);
            for (auto& E : Block.Exceptions)
                UseState(E.State);
            for (auto& E : Block.End.Edges)
                for (auto V : E.Args)
                    Use(V);
        }
        unsigned Outgoing = 6;
        for (ValueId Id = 0; Id < F.Nodes.size(); ++Id)
        {
            const auto& N = F.Nodes[Id];
            if (N.VirtualClosure == Id)
            {
                ClosureOffsets.emplace(Id, ClosureBytes);
                ClosureBytes += unsigned(2 + F.Nodes[LiteralDefinition(F, Id)].Inputs.size()) * 8;
            }
            UseState(N.State);
            UseState(N.Committed);
            for (auto V : N.Inputs)
                Use(V);
            for (auto V : N.Roots)
                Use(V);
            Capacity = std::max(Capacity, unsigned(N.Roots.size()));
            if (N.Op == K::CallForeign && !N.Inputs.empty() && F.Nodes[N.Inputs.back()].Type == Repr::Ptr)
            {
                auto Arity = unsigned(N.Inputs.size() - 1);
                ForeignCount = std::max(ForeignCount, Arity + 1);
                Outgoing = std::max(Outgoing, Arity);
            }
            if (Indirect(N))
                Capacity = std::max(Capacity, unsigned(N.Inputs.size()) + (N.Op == K::CallVirtual));
            // Worker operands and published roots must coexist during a collecting call.
            if (N.Op == K::RuntimeOp || N.Op == K::CallDynamic)
                Capacity = std::max(Capacity, unsigned(N.Roots.size() + N.Inputs.size()));
            if (N.Op == K::CallScalar)
                Outgoing =
                    std::max(Outgoing, unsigned(N.Inputs.size() - (F.Nodes[N.Inputs[0]].Type == Repr::Ptr ? 1 : 2)));
            if (Indirect(N) || CanCallDirect(F, N))
                Outgoing = std::max(Outgoing, 2 + unsigned(N.Inputs.size()));
            if (N.Op == K::ConcatStrings)
                Outgoing = std::max(Outgoing, 4 + unsigned(N.Inputs.size()));
            if (N.Op == K::Projection)
                Outputs.try_emplace({N.Inputs[0], unsigned(N.Key)}, unsigned(Outputs.size()));
        }
        for (auto& S : F.States)
            Capacity = std::max(Capacity, unsigned(S.Arguments.size()));
        Next = Outgoing * 8;
        StartPc = Next + 8;
        Temp = Next + 16;
        Depth = Next + 24;
        Context = Next + 32;
        Actuals = Context + (Fast ? sizeof(void*) : 0);
#ifdef _WIN32
        CallSave = Actuals;
#else
        CallSave = Actuals + (Fast ? (Fn(F.Function).Body->ParameterCount + Capturing()) * 8 : 0);
#endif
        OutputsBase = CallXmm(16);
        Spills = OutputsBase + unsigned(Outputs.size()) * 8;
        ForeignArgs = Spills + Places.SpillWords * 8;
        ClosureBase = ForeignArgs + ForeignCount * 8;
        Scratch = ClosureBase + ClosureBytes + (ClosureBytes ? 8 : 0);
        Saved = (Scratch + Capacity * 8 + sizeof(FeatherRootSpan) + 15) & ~15u;
        SavedXmm = (Saved + 8 * std::popcount(NonvolatileGp()) + 15) & ~15u;
        FrameBytes = SavedXmm + 16 * std::popcount(Places.XmmMask & PreservedXmm) + 8;
#ifdef _WIN32
        // Win64 gives every native argument a contiguous home above the return address.
        if (Fast)
            Actuals = FrameBytes + 8 + 2 * 8;
#endif
        Entry = A.new_label();
        Done = A.new_label();
        Transfer = A.new_label();
        for (size_t J = 0; J < F.Blocks.size(); ++J)
            Blocks.push_back(A.new_label());
    }

    Mem Word(unsigned Off)
    {
        return qword_ptr(rsp, Off);
    }

    Location Loc(ValueId V) const
    {
        return Places.Blocks[B].at(V).Place;
    }

    std::map<uint64_t, Label> Literals;

    Mem Memory(Location L)
    {
        if (L.Kind == Bank::Argument)
            return Word(Actuals + 8 * L.Index);
        if (L.Kind != Bank::Literal)
            return Word(L.Kind == Bank::Temporary ? Temp : Spills + L.Index * 8);
        const auto& N = F.Nodes[L.Index];
        uint64_t Bits = VmValue::NullTag;
        if (N.Op == K::Constant)
            Bits = N.Type == Repr::Boxed ? Fn(N.Function).Constants[N.Key].Bits : N.Key;
        if (N.Op == K::Box)
            Bits = VmValue::FromNumber(std::bit_cast<double>(F.Nodes[N.Inputs[0]].Key)).Bits;
        return LiteralWord(Bits);
    }

    Mem LiteralWord(uint64_t Bits)
    {
        auto [It, New] = Literals.try_emplace(Bits);
        if (New)
            It->second = A.new_label();
        return qword_ptr(It->second);
    }

    void Read(Gp R, Location L)
    {
        if (L.Kind == Bank::Gp)
        {
            if (R.id() != L.Index)
                A.mov(R, gp64(L.Index));
        }
        else if (L.Kind == Bank::Xmm)
            A.movq(R, xmm(L.Index));
        else
            A.mov(R, Memory(L));
    }

    void Float(Vec R, Location L)
    {
        if (L.Kind == Bank::Xmm)
        {
            if (R.id() != L.Index)
                A.movaps(R, xmm(L.Index));
        }
        else if (L.Kind == Bank::Gp)
            A.movq(R, gp64(L.Index));
        else
            A.movsd(R, Memory(L));
    }

    Gp GpOperand(Location L, Gp Scratch)
    {
        if (L.Kind == Bank::Gp)
            return gp64(L.Index);
        Read(Scratch, L);
        return Scratch;
    }

    Vec FloatOperand(Location L, Vec Scratch)
    {
        if (L.Kind == Bank::Xmm)
            return xmm(L.Index);
        Float(Scratch, L);
        return Scratch;
    }

    void Write(Location L, Gp R)
    {
        if (L.Kind == Bank::Gp)
        {
            if (R.id() != L.Index)
                A.mov(gp64(L.Index), R);
        }
        else if (L.Kind == Bank::Xmm)
            A.movq(xmm(L.Index), R);
        else
            A.mov(Memory(L), R);
    }

    void Move(Location To, Location From)
    {
        if (To == From)
            return;
        if (To.Kind == Bank::Gp)
            Read(gp64(To.Index), From);
        else if (To.Kind == Bank::Xmm)
            Float(xmm(To.Index), From);
        else
        {
            Read(rax, From);
            Write(To, rax);
        }
    }

    // SSE2 在有限加减常量与非零有限乘除常量运算下保持规范 quiet NaN，沿 SSA 操作数链追踪以省略重复规范化。
    std::vector<int8_t> Canonical;

    bool CanonicalFloat(ValueId V)
    {
        if (Canonical.empty())
            Canonical.assign(F.Nodes.size(), -1);
        std::vector<ValueId> Path;
        while (Canonical[V] < 0)
        {
            const auto& N = F.Nodes[V];
            if (N.Op != K::F64Bin)
            {
                Canonical[V] = N.Op == K::Unbox || N.Op == K::I64ToF64 || N.Op == K::ByteToF64 ||
                               (N.Op == K::Constant && VmValue::FromNumber(std::bit_cast<double>(N.Key)).Bits == N.Key);
                break;
            }
            const auto& R = F.Nodes[N.Inputs[1]];
            double KValue = std::bit_cast<double>(R.Key);
            auto O = Op(N.Key);
            if (R.Op != K::Constant || !std::isfinite(KValue) ||
                !(O == Op::Add || O == Op::Sub || ((O == Op::Mul || O == Op::Div) && KValue != 0)))
            {
                Canonical[V] = false;
                break;
            }
            Path.push_back(V);
            V = N.Inputs[0];
        }
        for (auto U : Path)
            Canonical[U] = Canonical[V];
        return Canonical[V];
    }

    void AccessCell(StorageKind Kind, Repr Type, bool Load, x86::Mem Byte, x86::Mem Word)
    {
        if (StorageWidth(Kind) == 1)
        {
            if (!Load)
                A.mov(Byte, al);
            else
            {
                A.movzx(eax, Byte);
                if (Type == Repr::Boxed)
                    A.or_(rax, LiteralWord(Kind == StorageKind::Bool8 ? VmValue::BoolTag : VmValue::ByteTag));
            }
        }
        else if (!Load)
            A.mov(Word, rax);
        else
        {
            A.mov(rax, Word);
            if (Kind == StorageKind::Float64 && Type == Repr::Boxed)
            {
                A.movq(xmm0, rax);
                A.ucomisd(xmm0, xmm0);
                A.cmovp(rax, LiteralWord(UINT64_C(0x7ff8000000000000)));
            }
        }
    }

    template <class Emit> void DispatchStorage(StorageKind LayoutKind, Emit Access)
    {
        if (LayoutKind == StorageKind::Runtime)
        {
            auto Done = A.new_label();
            for (auto Kind : {StorageKind::Boxed, StorageKind::Bool8, StorageKind::Byte8})
            {
                auto Next = A.new_label();
                A.cmp(eax, uint8_t(Kind));
                A.jne(Next);
                Access(Kind);
                A.jmp(Done);
                A.bind(Next);
            }
            Access(StorageKind::Float64);
            A.bind(Done);
        }
        else
            Access(LayoutKind);
    }

    // 将非装箱 SSA 值（F64/Bool/I64）转换为 NaN-boxed 的 VmValue 表示存入 RAX
    void Box(ValueId V)
    {
        Read(rax, Loc(V));
        const auto& N = F.Nodes[V];
        switch (N.Type)
        {
        case Repr::F64:
        {
            if (CanonicalFloat(V))
                break;
            if (N.Op == K::Constant)
            {
                A.mov(rax, VmValue::FromNumber(std::bit_cast<double>(N.Key)).Bits);
                break;
            }
            auto Source = Loc(V);
            auto X = Source.Kind == Bank::Xmm ? xmm(Source.Index) : xmm0;
            if (Source.Kind != Bank::Xmm)
                A.movq(X, rax);
            A.ucomisd(X, X);
            A.cmovp(rax, LiteralWord(UINT64_C(0x7ff8000000000000)));
            break;
        }
        case Repr::Bool:
            A.mov(r10, VmValue::BoolTag);
            A.or_(rax, r10);
            break;
        case Repr::I64:
            if (N.Fact.Tag == Bytecode::Kind::Byte)
            {
                A.mov(r10, VmValue::ByteTag);
                A.or_(rax, r10);
            }
            else
            {
                A.cvtsi2sd(xmm0, rax);
                A.movq(rax, xmm0);
            }
            break;
        default:
            break;
        }
    }

    // 序言/尾声中保存与恢复平台 ABI 规定的 callee-saved GP/XMM 寄存器，并在 Windows 上记录 unwind 信息
    void SaveNonvolatile(bool Save)
    {
        uint32_t GP = NonvolatileGp();
        for (unsigned I = 0; I < 16; ++I)
        {
            if (GP & (1u << I))
            {
                unsigned Offset = Saved + Before(GP, I) * 8;
                auto M = Word(Offset);
                if (Save)
                    A.mov(M, gp64(I));
                else
                    A.mov(gp64(I), M);
#ifdef _WIN32
                if (Save)
                    Unwind.Save(A.offset(), false, I, Offset);
#endif
            }
            if (Places.XmmMask & PreservedXmm & (1u << I))
            {
                unsigned Offset = SavedXmm + Before(Places.XmmMask & PreservedXmm, I) * 16;
                auto M = ptr(rsp, Offset);
                if (Save)
                    A.movaps(M, xmm(I));
                else
                    A.movaps(xmm(I), M);
#ifdef _WIN32
                if (Save)
                    Unwind.Save(A.offset(), true, I, Offset);
#endif
            }
        }
    }

    // 围绕辅助/外部调用保存与恢复当前活跃点（Pos）处占用的 caller-saved 寄存器
    void SaveVolatile(bool Save, bool ThroughOnly = false)
    {
        uint32_t GP = 0, XMM = 0;
        for (auto& [V, S] : Places.Blocks[B])
        {
            if (!ColdPath && (Pos < S.First || Pos > S.Last))
                continue;
            if (ThroughOnly && (Pos == S.First || Pos == S.Last))
                continue;
            if (S.Place.Kind == Bank::Gp)
                GP |= 1u << S.Place.Index;
            if (S.Place.Kind == Bank::Xmm)
                XMM |= 1u << S.Place.Index;
        }
        for (unsigned I = 0; I < 16; ++I)
        {
            if (GP & ~PreservedGp & (1u << I))
            {
                if (Save)
                    A.mov(Word(CallGp(I)), gp64(I));
                else
                    A.mov(gp64(I), Word(CallGp(I)));
            }
            if (XMM & ~PreservedXmm & (1u << I))
            {
                if (Save)
                    A.movsd(Word(CallXmm(I)), xmm(I));
                else
                    A.movsd(xmm(I), Word(CallXmm(I)));
            }
        }
    }

    // Arguments are staged before occupying fixed ABI registers. This also
    // permits an operand to already live in another argument's destination.
    void Arg(unsigned I, Gp R)
    {
        A.mov(Word(8 * I), R);
    }

    // 在可能触发 GC 分配的调用前后，将当前原生帧内的装箱根对象链接/摘链到激活帧的 FeatherRootSpan 链表中。
    void RootSpan(const IrNode& N, bool Enter)
    {
        if (N.Roots.empty())
            return;
        unsigned Record = Scratch + Capacity * 8;
        if (Enter)
            Pack(N.Roots);
        // Leave the worker result in rax intact when unlinking the span.
        auto Head = qword_ptr(Activation(Enter ? rax : r11), offsetof(FeatherNativeActivation, Roots));
        if (Enter)
        {
            A.mov(r10, Head);
            A.mov(Word(Record + offsetof(FeatherRootSpan, Parent)), r10);
            A.lea(r10, ptr(rsp, Scratch));
            A.mov(Word(Record + offsetof(FeatherRootSpan, Values)), r10);
            A.mov(dword_ptr(rsp, Record + offsetof(FeatherRootSpan, Count)), unsigned(N.Roots.size()));
            A.lea(r10, ptr(rsp, Record));
        }
        else
            A.mov(r10, Word(Record + offsetof(FeatherRootSpan, Parent)));
        A.mov(Head, r10);
    }

    Gp Activation(Gp Temp)
    {
        if (!Fast)
            return r15;
        A.mov(Temp, Word(Context));
        return Temp;
    }

    void ActivationArg()
    {
        Arg(0, Activation(rax));
    }

    void ImmArg(unsigned I, uint64_t N)
    {
        A.mov(rax, N);
        Arg(I, rax);
    }

    void AddrArg(unsigned I, unsigned Off)
    {
        A.lea(rax, ptr(rsp, Off));
        Arg(I, rax);
    }

    void CallTarget(unsigned Count)
    {
        SaveVolatile(true);
        for (unsigned I = 0; I < std::min<size_t>(Count, Arguments.size()); ++I)
            A.mov(Arguments[I], Word(8 * I));
#ifndef _WIN32
        for (unsigned I = unsigned(Arguments.size()); I < Count; ++I)
        {
            A.mov(rax, Word(8 * I));
            A.mov(Word(8 * (I - Arguments.size())), rax);
        }
#endif
        A.call(r11);
        SaveVolatile(false);
    }

    template <class T> void Call(T Target, unsigned Count)
    {
        A.mov(r11, reinterpret_cast<uintptr_t>(Target));
        CallTarget(Count);
    }

    void PublishedValue(ValueId Id, bool Materialize)
    {
        auto Source = F.Nodes[Id].VirtualClosure;
        if (Source == NoId)
        {
            Box(Id);
            return;
        }
        unsigned Slot = ClosureBase + ClosureOffsets.at(Source);
        A.mov(rax, Word(Slot));
        if (!Materialize)
            return; // Root maps separately include all captured values.
        auto Hit = A.new_label();
        A.cmp(rax, LiteralWord(VmValue::NullTag));
        A.jne(Hit);
        // The spill destination or saved direct-frame buffer can reside in r11.
        A.mov(Word(ClosureBase + ClosureBytes), r11);
        ActivationArg();
        ImmArg(1, InstructionOf(F, F.Nodes[LiteralDefinition(F, Source)]).BC.B);
        AddrArg(2, Slot + 16);
        A.mov(rax, Word(Slot + 8));
        Arg(3, rax);
        Call(Abi->MaterializeClosure, 4);
        A.cmp(rax, -1);
        A.je(Transfer);
        A.mov(Word(Slot), rax);
        A.mov(r11, Word(ClosureBase + ClosureBytes));
        A.bind(Hit);
    }

    void Pack(const std::vector<ValueId>& Values, bool Materialize = false, unsigned Offset = 0)
    {
        for (unsigned I = 0; I < Values.size(); ++I)
        {
            PublishedValue(Values[I], Materialize);
            A.mov(Word(Scratch + Offset + 8 * I), rax);
        }
    }

    void Spill(const FrameState& S, Gp Base)
    {
        for (auto& Slot : S.Slots)
            if (!Slot.Home)
            {
                PublishedValue(Slot.Value, true);
                if (Slot.Present != NoId)
                {
                    auto Valid = GpOperand(Loc(Slot.Present), r10);
                    A.test(Valid, Valid);
                    A.cmovz(rax, LiteralWord(VmValue::NullTag));
                }
                A.mov(qword_ptr(Base, Slot.Register * 8), rax);
            }
    }

    // 将外层及所有已内联帧的寄存器状态回写到物理激活帧，用于反优化、慢路径步进或异常展开
    unsigned Publish(StateId Id)
    {
        auto Chain = FrameChain(F, Id);
        Spill(*Chain.front(), r14);
        for (unsigned J = 1; J < Chain.size(); ++J)
        {
            auto& Child = *Chain[J];
            Pack(Child.Arguments, true);
            ActivationArg();
            ImmArg(1, Chain[J - 1]->Pc);
            ImmArg(2, Child.Function);
            AddrArg(3, Scratch);
            ImmArg(4, Child.Arguments.size());
            Call(Abi->RestoreInline, 5);
            A.test(rax, rax);
            A.jz(Transfer);
            A.mov(r11, rax);
            Spill(Child, r11);
        }
        return unsigned(Chain.size() - 1);
    }

    Label ExitAt(StateId S, bool DirectTransfer = false)
    {
        auto [It, New] = Cold.try_emplace({B, S, DirectTransfer && !Fast});
        if (New)
            It->second = A.new_label();
        return It->second;
    }

    void CheckFlag(Label Miss, bool Poll = false)
    {
        if (KnownClear && !Poll)
            return;
        A.mov(r10, reinterpret_cast<uintptr_t>(Pending));
        A.cmp(byte_ptr(r10), 0);
        A.jne(Miss);
    }

    // 慢路径回退：发布当前帧状态并调用 VM 的 StepState 解释执行单条字节码（或执行安全点轮询）
    void Step(ValueId V, bool Poll = false)
    {
        if (Fast || HasInlineTailCaller(F, F.Nodes[V].State))
        {
            A.jmp(ExitAt(F.Nodes[V].State));
            return;
        }
        auto& N = F.Nodes[V];
        unsigned Depth = Publish(N.State);
        Pack(N.Roots);
        ActivationArg();
        ImmArg(1, N.Pc);
        AddrArg(2, Scratch);
        ImmArg(3, N.Roots.size());
        ImmArg(4, Poll);
        AddrArg(5, Next);
        Call(Abi->StepState, 6);
        A.test(rax, rax);
        A.jz(Transfer);
        auto& I = InstructionOf(F, N);
        if (!Poll && N.Type != Repr::Void)
        {
            auto It = Outputs.lower_bound({V, 0});
            for (; It != Outputs.end() && It->first.first == V; ++It)
            {
                A.mov(r10, qword_ptr(rax, 8 * It->first.second));
                A.mov(Word(OutputsBase + It->second * 8), r10);
            }
            if (N.Type == Repr::Bool)
            {
                A.cmp(dword_ptr(rsp, Next), N.Pc + 1);
                A.setne(r10b);
                A.movzx(r10d, r10b);
            }
            else
                A.mov(r10, qword_ptr(rax, 8 * I.A));
            Write(Loc(V), r10);
        }
        if (Depth)
        {
            ActivationArg();
            ImmArg(1, Depth);
            Call(Abi->ReleaseInline, 2);
        }
        A.mov(r14, rax);
    }

    void GuardRange(uint64_t First, uint64_t Limit, Label Miss)
    {
        if (!First)
            A.cmp(rax, LiteralWord(Limit));
        else
        {
            A.mov(r10, rax);
            A.sub(r10, LiteralWord(First));
            if (Limit - First <= INT32_MAX)
                A.cmp(r10, int32_t(Limit - First));
            else
                A.cmp(r10, LiteralWord(Limit - First));
        }
        A.jae(Miss);
    }

    void ScriptObject(Label Miss)
    {
        A.mov(r10, rax);
        A.shr(r10, 48);
        A.cmp(r10d, unsigned(VmValue::ScriptTag >> 48));
        A.jne(Miss);
        A.mov(r10, VmValue::Payload);
        A.and_(r10, rax);
    }

    void GuardOpenObject(Label Miss)
    {
        auto Done = A.new_label();
        A.cmp(rax, LiteralWord(VmValue::NullTag));
        A.je(Done);
        ScriptObject(Miss);
        A.cmp(qword_ptr(r10, Layout::InstanceType), 0);
        A.jne(Miss);
        A.bind(Done);
    }

    void GuardArray(uint8_t Mask, Label Miss)
    {
        ScriptObject(Miss);
        A.test(byte_ptr(r10, Layout::State), ScriptIndexed);
        A.je(Miss);
        if (Mask)
        {
            A.cmp(byte_ptr(r10, Layout::ElementMask), Mask);
            A.jne(Miss);
        }
    }

    void ObjectPointer(ValueId V)
    {
        A.mov(r11, VmValue::Payload);
        Read(rax, Loc(V));
        A.and_(r11, rax);
    }

    // Capturing workers receive the boxed callable after the ordinary arguments.
    void LoadClosure(Gp Dest)
    {
        A.mov(Dest, Word(Actuals + 8 * Fn(F.Function).Body->ParameterCount));
        A.and_(Dest, LiteralWord(VmValue::Payload));
    }

    void ReadEnvironment(const IrNode& N)
    {
        if (auto Id = InlineClosure(F, N.State); Id != NoId)
        {
            ObjectPointer(Id);
            A.mov(rax, qword_ptr(r11, Layout::ClosureEnvironment));
        }
        else if (Fast && Capturing() && F.States[N.State].Caller == NoId)
        {
            LoadClosure(rax);
            A.mov(rax, qword_ptr(rax, Layout::ClosureEnvironment));
        }
        else if (!Fast && F.States[N.State].Caller == NoId)
            A.mov(rax, qword_ptr(r15, offsetof(FeatherNativeActivation, TypeEnvironment)));
        else
            A.xor_(eax, eax);
    }

    const FunctionRuntime& Fn(unsigned Id)
    {
        return *Functions.at(Id);
    }

    void ReturnCheck(unsigned Id, ValueId Input, Label Miss)
    {
        if (ProvenReturn(F, Id, Input))
            return;
        GuardRange(0, VmValue::RaisedTag, Miss);
        if (!Fn(Id).Sites.CheckReturn)
            return;
        auto Range = PrimitiveRange(Fn(Id).Body->ReturnType);
        if (Range.Limit)
            GuardRange(Range.First, Range.Limit, Miss);
        else
            A.jmp(Miss);
    }

    void ShapeCache(const IrNode& N)
    {
        A.mov(r11, reinterpret_cast<uintptr_t>(&Fn(N.Function).ShapeCache.at(N.Pc)));
    }

    void Compare(Op O, bool Floating)
    {
        if (Floating)
        {
            // Reversed operands make unordered false for ordered < and <=.
            if (O == Op::Less || O == Op::LessEqual)
            {
                A.ucomisd(xmm1, xmm0);
                if (O == Op::Less)
                    A.seta(al);
                else
                    A.setae(al);
            }
            else
            {
                A.ucomisd(xmm0, xmm1);
                A.setnp(r10b);
                A.sete(al);
                A.and_(al, r10b);
                if (O == Op::NotEqual)
                    A.xor_(al, 1);
            }
        }
        else
        {
            A.cmp(rax, r10);
            if (O == Op::Less)
                A.setl(al);
            else if (O == Op::LessEqual)
                A.setle(al);
            else if (O == Op::Equal)
                A.sete(al);
            else
                A.setne(al);
        }
        A.movzx(eax, al);
    }

    // DirectEntry 发生反优化或异常时，按调用链逐层分配并填充延迟帧，返回 UINT64_MAX 通知调用方恢复解释执行
    void SaveFrames(StateId Id)
    {
        for (auto S = Id; S != NoId; S = F.States[S].Caller)
        {
            const auto& State = F.States[S];
            const unsigned Count = BodyOf(F, State.Function).ParameterCount;
            ActivationArg();
            ImmArg(1, State.Function);
            ImmArg(2, State.Pc);
            if (State.Caller == NoId && Capturing())
            {
                LoadClosure(rax);
                Arg(3, rax);
            }
            else
                ImmArg(3, 0);
            Call(Abi->BeginDirectExit, 4);
            A.test(rax, rax);
            A.jz(Transfer);
            A.mov(r11, rax);
            for (unsigned J = 0; J < Count; ++J)
            {
                if (State.Caller == NoId)
                    A.mov(rax, Word(Actuals + 8 * J));
                else
                    PublishedValue(State.Arguments[J], true);
                A.mov(qword_ptr(r11, 8 * J), rax);
            }
            if (Count)
                A.add(r11, 8 * Count);
            Spill(State, r11);
        }
        A.mov(rax, UINT64_MAX);
        A.jmp(Done);
    }

    // rax holds the hidden environment. Only an absent binding falls back to self.
    void ProbeEnvironment(const Codegen::TypeGuard& Site, ValueId Self, Label Slow)
    {
        if (Self != Codegen::NoId)
        {
            auto Bound = A.new_label();
            A.test(rax, rax);
            A.jnz(Bound);
            Read(rax, Loc(Self));
            ScriptObject(Slow);
            A.mov(rax, qword_ptr(r10, Layout::InstanceType));
            A.bind(Bound);
        }
        A.mov(r11, reinterpret_cast<uintptr_t>(&Site));
        A.cmp(rax, qword_ptr(r11, offsetof(Codegen::TypeGuard, Environment)));
        A.jne(Slow);
    }

    // rax holds the boxed value and r11 the VM-local guard for this substitution.
    void ProbeTypeIdentity(Label Slow, Label Hit, bool Scalar = false)
    {
        auto Other = A.new_label();
        ScriptObject(Other);
        A.mov(rax, qword_ptr(r10, Layout::InstanceType));
        A.test(rax, rax);
        A.jz(Slow);
        A.cmp(rax, qword_ptr(r11, offsetof(Codegen::TypeGuard, Expected)));
        A.je(Hit);
        A.cmp(rax, qword_ptr(r11, offsetof(Codegen::TypeGuard, AcceptedInstance)));
        A.je(Hit);
        A.jmp(Slow);
        A.bind(Other);
        if (Scalar)
        {
            A.cmp(rax, qword_ptr(r11, Layout::ScalarFirst));
            A.jb(Slow);
            A.cmp(rax, qword_ptr(r11, Layout::ScalarLimit));
            A.jb(Hit);
        }
        A.cmp(r10d, unsigned(VmValue::NativeTag >> 48));
        A.jne(Slow);
        A.and_(rax, LiteralWord(VmValue::Payload));
        A.mov(rax, qword_ptr(rax, Layout::VerifiedSignature));
        A.test(rax, rax);
        A.jz(Slow);
        A.cmp(rax, qword_ptr(r11, offsetof(Codegen::TypeGuard, Expected)));
        A.je(Hit);
    }

    // 为静态直接调用/内联入口发射参数类型契约检查（先查基本类型范围或缓存 TypeGuard，未命中再调用 AcceptsParameter）
    void CheckCallArguments(const IrNode& N)
    {
        const auto& Target = BodyOf(F, N.Target);
        auto Args = CallArguments(F, N);
        for (unsigned J : ArgumentChecks(F, N))
        {
            auto Miss = ExitAt(N.State);
            const auto& Type = Target.ParameterTypes[J];
            if (IsOpenObjectContract(*F.Owner, Type))
            {
                Read(rax, Loc(Args[J]));
                GuardOpenObject(Miss);
                continue;
            }
            auto Range = PrimitiveRange(Type);
            if (Range.Limit)
            {
                Read(rax, Loc(Args[J]));
                GuardRange(Range.First, Range.Limit, Miss);
            }
            else
            {
                auto Hit = A.new_label();
                const auto& Guards = Fn(N.Target).ParameterGuards;
                if (J < Guards.size() && Guards[J])
                {
                    auto Slow = A.new_label();
                    if (Guards[J]->Open)
                    {
                        if (Target.CaptureCount)
                        {
                            ObjectPointer(N.Inputs.front());
                            A.mov(rax, qword_ptr(r11, Layout::ClosureEnvironment));
                        }
                        else
                            A.xor_(eax, eax);
                        ProbeEnvironment(*Guards[J], Args.front(), Slow);
                    }
                    else
                        A.mov(r11, reinterpret_cast<uintptr_t>(Guards[J]));
                    Read(rax, Loc(Args[J]));
                    ProbeTypeIdentity(Slow, Hit);
                    A.bind(Slow);
                }
                ActivationArg();
                ImmArg(1, N.Target);
                ImmArg(2, J);
                Read(rax, Loc(Args[J]));
                Arg(3, rax);
                Read(rax, Loc(Args.front()));
                Arg(4, rax);
                if (Target.CaptureCount)
                {
                    ObjectPointer(N.Inputs.front());
                    Arg(5, r11);
                }
                else
                    ImmArg(5, 0);
                Call(Abi->AcceptsParameter, 6);
                A.test(eax, eax);
                A.jz(Miss);
                A.bind(Hit);
            }
        }
    }

    // r11 持有接收者 shape 键；仅匹配该调用点观测到的多态内联缓存（PIC）条目，与模块中声明同名方法的类总数无关。
    void CachedMethod(const IrNode& N, Label Slow)
    {
        A.mov(r10, reinterpret_cast<uintptr_t>(&Fn(N.Function).MethodCache.at(N.Pc)));
        auto Hit = A.new_label();
        for (unsigned J = 0; J < PicEntries; ++J)
        {
            A.mov(rax, qword_ptr(r10, J * sizeof(MethodEntry) + offsetof(MethodEntry, Target)));
            A.cmp(r11, qword_ptr(r10, J * sizeof(MethodEntry) + offsetof(MethodEntry, Receiver)));
            A.je(Hit);
        }
        Box(N.Inputs.front());
        Arg(3, rax);
        ActivationArg();
        ImmArg(1, N.Function);
        ImmArg(2, N.Pc);
        Call(Abi->LookupVirtual, 4);
        A.cmp(rax, -1);
        A.je(Slow);
        A.bind(Hit);
    }

    void ResolveIndirect(const IrNode& N, Label Slow)
    {
        const bool Import = IsBoundImport(F, N);
        const bool Virtual = N.Op == K::CallVirtual;
        const auto Constants = reinterpret_cast<uintptr_t>(Fn(F.Function).Constants);
        const unsigned Count = unsigned(CallArguments(F, N).size());
        auto Check = A.new_label(), Ready = A.new_label();
        const auto Signature = ProvenCallSignature(F, N);
        if (Virtual)
        {
            const auto& I = InstructionOf(F, N);
            const auto& Ref = F.Owner->MethodRefs[I.BC.B];
            const auto Slot = F.Owner->MethodSlot(I.BC.B);
            ObjectPointer(N.Inputs.front());
            A.mov(r11, qword_ptr(r11, Layout::Shape));
            A.test(r11, r11);
            A.jz(Slow);
            if (!F.Owner->Classes[Ref.Owner].Interface)
            {
                // 单继承类虚调用：直接从冻结 VTable[Slot] 确定性 O(1) 取目标，零 PIC、零循环。
                A.mov(r10, qword_ptr(r11, Layout::ShapeVTable));
                A.test(r10, r10);
                A.jz(Slow);
                A.cmp(dword_ptr(r11, Layout::ShapeVTableSize), Slot);
                A.jbe(Slow);
                A.mov(rax, qword_ptr(r10, int32_t(Slot * sizeof(VmValue))));
            }
            else if (const auto* ExpectedIface =
                         Fn(N.Function).Sites.MethodInterfaces ? Fn(N.Function).Sites.MethodInterfaces[I.BC.B] : nullptr)
            {
                // 接口调用：在原生码内扫描 ObjectShape 扁平 itable（通常 1~3 项），零哈希、零 C++ 往返。
                auto Loop = A.new_label(), Found = A.new_label(), Fallback = A.new_label(), Done = A.new_label();
                A.mov(eax, dword_ptr(r11, Layout::ShapeInterfaceCount));
                A.test(eax, eax);
                A.jz(Fallback);
                A.shl(rax, 4);
                A.mov(r10, qword_ptr(r11, Layout::ShapeInterfaces));
                A.add(rax, r10);
                A.mov(r11, reinterpret_cast<uintptr_t>(ExpectedIface));
                A.bind(Loop);
                A.cmp(qword_ptr(r10, Layout::ITableInterface), r11);
                A.je(Found);
                A.add(r10, Layout::ITableStride);
                A.cmp(r10, rax);
                A.jb(Loop);
                A.jmp(Fallback);
                A.bind(Found);
                A.mov(r10, qword_ptr(r10, Layout::ITableMethods));
                A.mov(rax, qword_ptr(r10, int32_t(Slot * sizeof(VmValue))));
                A.jmp(Done);
                A.bind(Fallback);
                Box(N.Inputs.front());
                Arg(3, rax);
                ActivationArg();
                ImmArg(1, N.Function);
                ImmArg(2, N.Pc);
                Call(Abi->LookupVirtual, 4);
                A.cmp(rax, -1);
                A.je(Slow);
                A.bind(Done);
            }
            else
            {
                A.mov(r11, qword_ptr(r11, Layout::MethodKey));
                CachedMethod(N, Slow);
            }
        }
        if (Signature != NoId)
        {
            if (!Virtual)
                Read(rax, Loc(N.Inputs.front()));
            if (Signature != BoundArguments)
                GuardRange(VmValue::NativeTag, VmValue::RaisedTag, Slow);
            A.mov(r11, rax);
            A.and_(r11, LiteralWord(VmValue::Payload));
            if (Signature != BoundArguments)
            {
                A.cmp(qword_ptr(r11, Layout::ClosureEnvironment), 0);
                A.jne(Check);
            }
            A.mov(r11, qword_ptr(r11, Layout::CallableSites));
            A.test(r11, r11);
            A.jz(Slow);
            if (!Import)
            {
                A.cmp(dword_ptr(r11, offsetof(SiteView, ParameterCount)), Count);
                A.jne(Slow);
            }
            A.mov(r11, qword_ptr(r11, offsetof(SiteView, Native)));
            A.test(r11, r11);
            A.jz(Slow);
            if (!Import)
            {
                A.mov(rax, Constants);
                A.cmp(qword_ptr(r11, offsetof(NativeFunction, Constants)), rax);
                A.jne(Slow);
            }
            if (Signature != BoundArguments)
            {
                A.cmp(dword_ptr(r11, offsetof(NativeFunction, EntrySignature)), Signature);
                A.je(Ready);
            }
        }
        if (Signature == NoId)
        {
            if (!Virtual)
                Read(rax, Loc(N.Inputs.front()));
            GuardRange(VmValue::NativeTag, VmValue::RaisedTag, Slow);
            A.mov(r11, rax);
            A.and_(r11, LiteralWord(VmValue::Payload));
            A.cmp(qword_ptr(r11, Layout::CallableSites), 0);
            A.je(Slow);
        }
        if (Signature != BoundArguments)
        {
            A.bind(Check);
            // ResolveCall expects [callable, arguments...]. For virtual calls
            // the input window already starts at self.
            if (Virtual)
                A.mov(Word(Scratch), rax);
            Pack(N.Inputs, false, Virtual ? 8 : 0);
            ActivationArg();
            ImmArg(1, Import ? 0 : Constants);
            AddrArg(2, Scratch);
            ImmArg(3, Count);
            Call(ResolveCall, 4);
            A.test(rax, rax);
            A.jz(Slow);
            A.mov(r11, rax);
            A.bind(Ready);
        }
        if (Import)
        {
            A.cmp(qword_ptr(r11, offsetof(NativeFunction, DirectEntry)), 0);
            A.je(Slow);
        }
        else
        {
            A.mov(r11, qword_ptr(r11, offsetof(NativeFunction, DirectEntry)));
            A.test(r11, r11);
            A.jz(Slow);
        }
    }

    // 发射直接调用、尾递归栈帧复用与虚/动态调用的快速路径（未命中时回退到 Step）
    void Direct(ValueId V)
    {
        const auto& N = F.Nodes[V];
        if (CanReuseTailFrame(F, N) && Fn(F.Function).Sites.SimpleArity)
        {
            auto Miss = ExitAt(N.State);
            CheckFlag(Miss);
            if (!Fast)
            {
                A.cmp(dword_ptr(r15, offsetof(FeatherNativeActivation, TailReusable)), 0);
                A.je(Miss);
            }
            for (unsigned J = 0; J < N.Inputs.size(); ++J)
            {
                Box(N.Inputs[J]);
                A.mov(Fast ? Word(Actuals + 8 * J) : qword_ptr(r14, 8 * J), rax);
            }
            if (!Fast)
                A.mov(dword_ptr(rsp, StartPc), 0);
            else
                for (unsigned J = 0; J < N.Inputs.size() && J + 2 < Arguments.size(); ++J)
                    A.mov(Arguments[J + 2], Word(Actuals + 8 * J));
            A.jmp(Blocks[0]);
            return;
        }
        const bool Virtual = N.Op == K::CallVirtual;
        const bool Dynamic = Indirect(N);
        if (!Dynamic && !CanCallDirect(F, N))
        {
            Step(V);
            return;
        }
        auto Slow = A.new_label(), End = A.new_label();
        bool Self = !Dynamic && N.Target == F.Function;
        const bool Import = IsBoundImport(F, N);
        if (Dynamic)
            ResolveIndirect(N, Slow);
        else
            CheckCallArguments(N);
        CheckFlag(ExitAt(N.State));
        if (Fast)
            A.mov(eax, dword_ptr(rsp, Depth));
        else
            A.mov(eax, dword_ptr(r15, offsetof(FeatherNativeActivation, DepthBudget)));
        const auto Cost = CallDepth(F, N.State);
        A.cmp(eax, Cost + MaxInlineDepth);
        A.jb(ExitAt(N.State));
        A.sub(eax, Cost);
        A.mov(r10d, eax);
        if (!Self && !Dynamic)
        {
            A.mov(r11, reinterpret_cast<uintptr_t>(&Fn(N.Target).Sites.Native));
            A.mov(r11, qword_ptr(r11));
            A.test(r11, r11);
            A.jz(Slow);
            A.mov(r11, qword_ptr(r11, offsetof(NativeFunction, DirectEntry)));
            A.test(r11, r11);
            A.jz(Slow);
        }
        if (Import)
        {
            // The callee owns its constants until it returns or records a cold exit.
            A.mov(Word(Next), r10);
            A.mov(rax, qword_ptr(r11, offsetof(NativeFunction, Constants)));
            A.mov(qword_ptr(Activation(r10), offsetof(FeatherNativeActivation, Constants)), rax);
            A.mov(r11, qword_ptr(r11, offsetof(NativeFunction, DirectEntry)));
            A.mov(r10, Word(Next));
        }
        const bool PublishRoots = !N.Roots.empty() && TargetMayCollect(N);
        if (PublishRoots)
        {
            A.mov(Word(Next), r10);
            RootSpan(N, true);
            A.mov(r10, Word(Next));
        }
        SaveVolatile(true);
        std::vector<Copy> Args;
        auto Actual = CallArguments(F, N);
        bool PassCallable = Dynamic ? !Import && !Virtual : Fn(N.Target).Body->CaptureCount;
        for (unsigned J = 0; J < Actual.size() + PassCallable; ++J)
        {
            auto Source = Loc(J < Actual.size() ? Actual[J] : N.Inputs.front());
            unsigned Index = J + 2;
            if (Index < Arguments.size())
                Args.push_back({{Bank::Gp, Arguments[Index].id()}, Source});
            else
            {
                Read(rax, Source);
                A.mov(Word(ShadowSpace + 8 * (Index - unsigned(Arguments.size()))), rax);
            }
        }
        for (auto M : ResolveMoves(std::move(Args)))
            Move(M.To, M.From);
        A.mov(Arguments[1].r32(), r10d);
        if (Fast)
            A.mov(Arguments[0], Word(Context));
        else
            A.mov(Arguments[0], r15);
        if (Self)
            A.call(SelfDirect);
        else
            A.call(r11);
        SaveVolatile(false);
        if (PublishRoots)
            RootSpan(N, false);
        if (Import)
        {
            A.mov(r10, reinterpret_cast<uintptr_t>(Fn(F.Function).Constants));
            A.mov(qword_ptr(Activation(r11), offsetof(FeatherNativeActivation, Constants)), r10);
        }
        A.cmp(rax, -1);
        A.je(ExitAt(N.State, true));
        Write(Loc(V), rax);
        if (!Self)
        {
            A.jmp(End);
            A.bind(Slow);
            if (N.Op == K::CallDynamic)
            {
                auto Fallback = A.new_label();
                const auto Offset = unsigned(N.Roots.size()) * 8;
                RootSpan(N, true);
                Pack(N.Inputs, false, Offset);
                ActivationArg();
                AddrArg(1, Scratch + Offset);
                ImmArg(2, N.Inputs.size());
                ImmArg(3, InstructionOf(F, N).Code == Op::CallMethod);
                Call(Abi->TryCallNative, 4);
                RootSpan(N, false);
                A.cmp(rax, -1);
                A.je(Fallback);
                Write(Loc(V), rax);
                A.jmp(End);
                A.bind(Fallback);
            }
            Step(V);
            A.bind(End);
        }
    }

    void Emit(ValueId V);
    void ForeignCall(ValueId V);

    std::vector<Copy> Copies(const Edge& E)
    {
        std::vector<Copy> Moves;
        auto To = [&](ValueId V)
        {
            return Places.Blocks[E.To].at(V).Place;
        };
        for (auto L : Places.LiveIn[E.To])
            Moves.push_back({To(L), Loc(L)});
        for (unsigned J = 0; J < E.Args.size(); ++J)
            Moves.push_back({To(F.Blocks[E.To].Params[J]), Loc(E.Args[J])});
        return ResolveMoves(std::move(Moves));
    }

    void EdgeMoves(const Edge& E, const std::vector<Copy>& Moves, bool FallThrough)
    {
        for (auto M : Moves)
            Move(M.To, M.From);
        if (!FallThrough || E.To != B + 1)
            A.jmp(Blocks[E.To]);
    }

    bool FuseCompare(const IrBlock& Block) const
    {
        auto V = Block.End.Input;
        if (Block.End.Kind != Exit::CondBranch || Block.Code.empty() || Block.Code.back() != V || Uses[V] != 1 ||
            (F.Nodes[V].Op != K::F64Cmp && F.Nodes[V].Op != K::I64Cmp))
            return false;
        return true;
    }

    void Branch(const IrBlock& Block, bool Fused)
    {
        const auto& T = Block.End;
        const auto& N = F.Nodes[T.Input];
        if (Fused && N.Op == K::I64Cmp)
        {
            A.cmp(GpOperand(Loc(N.Inputs[0]), rax), GpOperand(Loc(N.Inputs[1]), r10));
        }
        else if (Fused)
        {
            auto L = Loc(N.Inputs[0]), R = Loc(N.Inputs[1]);
            auto Right = R.Kind == Bank::Xmm ? xmm(R.Index) : xmm1;
            if (R.Kind != Bank::Xmm)
                Float(Right, R);
            if (L.Kind == Bank::Stack || L.Kind == Bank::Literal)
                A.ucomisd(Right, Memory(L));
            else if (L.Kind == Bank::Xmm)
                A.ucomisd(Right, xmm(L.Index));
            else
            {
                Float(xmm0, L);
                A.ucomisd(Right, xmm0);
            }
        }
        else
        {
            Read(rax, Loc(T.Input));
            A.test(eax, eax);
        }
        auto Jump = [&](bool True, Label L)
        {
            if (!Fused)
            {
                if (True)
                    A.jnz(L);
                else
                    A.jz(L);
            }
            else if (Op(N.Key) == Op::Equal || Op(N.Key) == Op::NotEqual)
            {
                bool Equal = True == (Op(N.Key) == Op::Equal);
                auto Ordered = A.new_label();
                if (N.Op == K::F64Cmp)
                    A.jp(Equal ? Ordered : L);
                if (Equal)
                    A.je(L);
                else
                    A.jne(L);
                A.bind(Ordered);
            }
            else if (N.Op == K::I64Cmp)
            {
                if (Op(N.Key) == Op::Less)
                {
                    if (True)
                        A.jl(L);
                    else
                        A.jge(L);
                }
                else
                {
                    if (True)
                        A.jle(L);
                    else
                        A.jg(L);
                }
            }
            else if (Op(N.Key) == Op::Less)
            {
                if (True)
                    A.ja(L);
                else
                    A.jbe(L);
            }
            else
            {
                if (True)
                    A.jae(L);
                else
                    A.jb(L);
            }
        };
        unsigned Fall = T.Edges[1].To == B + 1;
        unsigned Other = 1 - Fall;
        auto Moves = Copies(T.Edges[Other]);
        if (Moves.empty())
            Jump(Other, Blocks[T.Edges[Other].To]);
        else
        {
            auto Next = A.new_label();
            Jump(Fall, Next);
            EdgeMoves(T.Edges[Other], Moves, false);
            A.bind(Next);
        }
        EdgeMoves(T.Edges[Fall], Copies(T.Edges[Fall]), true);
    }

    // 发射函数完整机器码：入口分发与栈页探测、序言、基本块主循环、冷路径反优化桩、尾声及 8 字节常量池
    void Run()
    {
        A.bind(Entry);
        auto Start = A.new_label();
        if (!Fast)
        {
            A.test(Arguments[2].r32(), Arguments[2].r32());
            A.jz(Start);
            for (auto& N : F.Nodes)
                if (N.Op == K::EntryAt)
                {
                    A.cmp(Arguments[2].r32(), unsigned(N.Key));
                    A.je(Start);
                }
            A.mov(eax, Arguments[2].r32());
            A.ret();
        }
        A.bind(Start);
        // 超过单页（4 KiB）的栈帧需逐页探测（stack probe），确保 Windows 栈保护页按序提交
        if (FrameBytes >= 4096)
        {
            auto Page = A.new_label();
            A.mov(r10, rsp);
            A.lea(r11, ptr(rsp, -int(FrameBytes)));
            A.bind(Page);
            A.sub(r10, 4096);
            A.cmp(r10, r11);
            A.cmovae(rax, r10);
            A.cmovb(rax, r11);
            A.test(byte_ptr(rax), al);
            A.cmp(r10, r11);
            A.ja(Page);
        }
#ifdef _WIN32
        Unwind.Start(A.offset());
#endif
        A.sub(rsp, FrameBytes);
#ifdef _WIN32
        Unwind.Alloc(A.offset(), FrameBytes);
#endif
        SaveNonvolatile(true);
        if (Fast)
        {
            A.mov(Word(Context), Arguments[0]);
            A.mov(dword_ptr(rsp, Depth), Arguments[1].r32());
            for (unsigned J = 0; J < Fn(F.Function).Body->ParameterCount + Capturing(); ++J)
            {
                unsigned Index = J + 2;
                if (Index < Arguments.size())
                    A.mov(Word(Actuals + 8 * J), Arguments[Index]);
                else if (!ShadowSpace)
                {
                    unsigned Offset = FrameBytes + 8 + ShadowSpace + 8 * (Index - unsigned(Arguments.size()));
                    A.mov(rax, Word(Offset));
                    A.mov(Word(Actuals + 8 * J), rax);
                }
            }
        }
        else
        {
            A.mov(r14, Arguments[0]);
            A.mov(r15, Arguments[1]);
            A.mov(Word(StartPc), Arguments[2]);
        }
        for (B = 0; B < Blocks.size(); ++B)
        {
            A.bind(Blocks[B]);
            Pos = 0;
            if (!B && ParameterPrefix)
            {
                // Simultaneous entry copies allow an assigned parameter to occupy
                // another parameter's argument register on either native ABI.
                std::vector<Copy> Params;
                for (unsigned J = 0; J < ParameterPrefix; ++J)
                {
                    auto V = F.Blocks[B].Code[J];
                    auto& N = F.Nodes[V];
                    if (N.Op != K::Parameter)
                        continue;
                    const auto& S = Places.Blocks[B].at(V);
                    if (S.First == S.Last)
                        continue;
                    unsigned Index = unsigned(N.Key) + 2;
                    Location In = Index < Arguments.size() ? Location{Bank::Gp, Arguments[Index].id()}
                                                           : Location{Bank::Argument, unsigned(N.Key)};
                    Params.push_back({S.Place, In});
                }
                for (auto M : ResolveMoves(std::move(Params)))
                    Move(M.To, M.From);
            }
            bool Fused = FuseCompare(F.Blocks[B]);
            for (auto V : F.Blocks[B].Code)
            {
                ++Pos;
                if (!Fused || V != F.Blocks[B].End.Input)
                    Emit(V);
                if (F.Nodes[V].Committed != NoId)
                    CheckFlag(ExitAt(F.Nodes[V].Committed));
                ++Pos;
            }
            ++Pos;
            const auto& T = F.Blocks[B].End;
            if (T.Kind == Exit::CondBranch)
                Branch(F.Blocks[B], Fused);
            else if (T.Kind == Exit::Jump)
                EdgeMoves(T.Edges[0], Copies(T.Edges[0]), true);
            else if (T.Kind == Exit::Return)
            {
                auto& S = F.States[T.State];
                auto Miss = ExitAt(T.State);
                CheckFlag(Miss);
                Box(T.Input);
                ReturnCheck(S.Function, T.Input, Miss);
                auto& I = Fn(S.Function).Code[S.Pc];
                if (!Fast)
                {
                    if (I.Code == Op::Return)
                        A.mov(qword_ptr(r14, I.A * 8), rax);
                    A.mov(eax, S.Pc);
                }
                A.jmp(Done);
            }
            else if (T.Kind == Exit::Throw)
            {
                if (Fast)
                {
                    SaveFrames(T.State);
                    continue;
                }
                Publish(T.State);
                ActivationArg();
                ImmArg(1, F.States[T.State].Pc);
                Call(Abi->UnwindAt, 2);
                A.jmp(Done);
            }
            else
                A.jmp(ExitAt(T.State));
        }
        // 发射所有收集到的冷路径（反优化/慢路径退出桩），放在热循环体之后以保持指令缓存局部性
        ColdPath = true;
        for (const auto& [Key, Target] : Cold)
        {
            auto [Block, State, DirectTransfer] = Key;
            B = Block;
            A.bind(Target);
            if (Fast)
            {
                SaveFrames(State);
                continue;
            }
            auto Depth = Publish(State);
            unsigned Pc = F.States[State].Pc;
            if (Depth || DirectTransfer)
            {
                ActivationArg();
                ImmArg(1, Pc);
                if (DirectTransfer)
                    Call(Abi->ResumeDirect, 2);
                else
                    Call(Abi->ResumeAt, 2);
            }
            else
                A.mov(eax, Pc);
            A.jmp(Done);
        }
        A.bind(Transfer);
        if (Fast)
            A.mov(rax, UINT64_MAX);
        else
            A.mov(eax, FEATHER_NATIVE_TRANSFER);
        A.bind(Done);
        SaveNonvolatile(false);
        A.add(rsp, FrameBytes);
        A.ret();
#ifdef _WIN32
        UnwindRow = Unwind.Finish(A);
#endif
        if (!Literals.empty())
            A.align(AlignMode::kData, 8);
        for (auto& [Bits, L] : Literals)
        {
            A.bind(L);
            A.embed(&Bits, sizeof(Bits));
        }
    }
};

// 发射直接 C ABI 外部函数（FFI）调用：参数解箱与范围检查、C ABI 传参、嵌套深度维护及返回值/ByRef 输出装箱
void Emitter::ForeignCall(ValueId V)
{
    using namespace Foreign;
    const auto& N = F.Nodes[V];
    const auto& I = InstructionOf(F, N);
    auto S = ParseSignature(F.Owner->Constants[N.Key].Text);
    if (!S.Direct(I.Flags))
    {
        Step(V);
        return;
    }
    const auto& Site = Fn(N.Function).ForeignSites[N.Key];
    auto Miss = ExitAt(N.State);
    std::array<bool, 8> DirectArg{};
    for (unsigned J = 0; J < S.Params.size(); ++J)
    {
        auto K = S.Params[J].Base;
        const auto& Input = F.Nodes[N.Inputs[J]];
        auto L = Loc(N.Inputs[J]);
        // Fixed ABI arguments cannot overwrite literals, spills or nonvolatile registers.
        if (!S.Params[J].ByRef &&
            (Input.Type == Repr::I64 || (K == Kind::F64 && Input.Fact.Tag == Bytecode::Kind::Number)) &&
            (L.Kind == Bank::Stack || L.Kind == Bank::Literal ||
             (L.Kind == Bank::Gp && (PreservedGp & (1u << L.Index))) ||
             (L.Kind == Bank::Xmm && (PreservedXmm & (1u << L.Index)))))
        {
            DirectArg[J] = true;
            continue;
        }
        Read(rax, L);
        if (Input.Type == Repr::I64)
        {
            A.mov(Word(ForeignArgs + J * 8), rax);
            continue;
        }
        if (K == Kind::Ptr || K == Kind::Utf8)
        {
            auto Null = A.new_label(), Done = A.new_label();
            A.cmp(rax, LiteralWord(VmValue::NullTag));
            A.je(Null);
            A.mov(r10, rax);
            A.shr(r10, 48);
            A.cmp(r10d, unsigned((K == Kind::Utf8 ? VmValue::StringTag : VmValue::NativeTag) >> 48));
            A.jne(Miss);
            A.and_(rax, LiteralWord(VmValue::Payload));
            if (K == Kind::Utf8)
            {
                A.cmp(byte_ptr(rax, Layout::StringNul), unsigned(VmString::NulState::Absent));
                A.jne(Miss);
                A.mov(rax, qword_ptr(rax, Layout::StringData));
            }
            else
            {
                A.cmp(byte_ptr(rax, Layout::NativeMemoryKind), unsigned(VmNativeBox::MemoryKind::ForeignPointer));
                A.jne(Miss);
                A.mov(rax, qword_ptr(rax, offsetof(VmNativeBox, ForeignAddress)));
                A.mov(rax, qword_ptr(rax));
            }
            A.jmp(Done);
            A.bind(Null);
            A.xor_(eax, eax);
            A.bind(Done);
        }
        else
        {
            if (Input.Fact.Tag != Bytecode::Kind::Number)
            {
                A.cmp(rax, LiteralWord(VmValue::NullTag));
                A.jae(Miss);
            }
            if (K == Kind::F32)
            {
                A.movq(xmm0, rax);
                A.btr(rax, 63);
                auto Fits = A.new_label();
                A.cmp(rax, LiteralWord(std::bit_cast<uint64_t>(double(std::numeric_limits<float>::max()))));
                A.jbe(Fits);
                A.cmp(rax, LiteralWord(UINT64_C(0x7ff0000000000000)));
                A.jb(Miss);
                A.bind(Fits);
                A.cvtsd2ss(xmm0, xmm0);
                A.movd(eax, xmm0);
            }
            else if (K != Kind::F64)
            {
                auto [Low, High] = IntegerBounds(K);
                A.movq(xmm0, rax);
                A.cvttsd2si(rax, xmm0);
                A.cvtsi2sd(xmm1, rax);
                A.ucomisd(xmm0, xmm1);
                A.jp(Miss);
                A.jne(Miss);
                A.cmp(rax, LiteralWord(uint64_t(Low)));
                A.jl(Miss);
                A.cmp(rax, LiteralWord(uint64_t(High)));
                A.jg(Miss);
            }
        }
        A.mov(Word(ForeignArgs + J * 8), rax);
    }
    const bool HasCells = std::ranges::any_of(S.Params, &Parameter::ByRef);
    SaveVolatile(true, !HasCells);
    Read(r11, Loc(N.Inputs.back()));
    CArguments Layout;
    for (unsigned J = 0; J < S.Params.size(); ++J)
    {
        auto& Param = S.Params[J];
        auto Raw = Word(ForeignArgs + J * 8);
        auto Arg = Layout.Next(Param);
        if (DirectArg[J])
        {
            auto Source = Loc(N.Inputs[J]);
            if (Arg.Location == CArgument::Bank::Gp)
            {
                Read(Arguments[Arg.Index], Source);
                continue;
            }
            if (Arg.Location == CArgument::Bank::Xmm)
            {
                Float(xmm(Arg.Index), Source);
                continue;
            }
            Read(rax, Source);
        }
        else if (Param.ByRef)
            A.lea(rax, Raw);
        else
            A.mov(rax, Raw);
        switch (Arg.Location)
        {
        case CArgument::Bank::Gp:
            A.mov(Arguments[Arg.Index], rax);
            break;
        case CArgument::Bank::Xmm:
            A.movq(xmm(Arg.Index), rax);
            break;
        case CArgument::Bank::Stack:
            A.mov(Word(ShadowSpace + Arg.Index * 8), rax);
            break;
        }
    }
    auto LoadDepth = [&]
    {
        if (Site.Depth)
            A.mov(r10, reinterpret_cast<uintptr_t>(Site.Depth));
        else
        {
            A.mov(r10, reinterpret_cast<uintptr_t>(&Site.Depth));
            A.mov(r10, qword_ptr(r10));
        }
    };
    LoadDepth();
    A.inc(dword_ptr(r10));
    A.call(r11);
    LoadDepth();
    A.dec(dword_ptr(r10));
    if (Floating(S.Result))
        A.movq(rax, xmm0);
    unsigned Return = ForeignArgs + unsigned(S.Params.size()) * 8;
    if (HasCells)
        A.mov(Word(Return), rax);
    SaveVolatile(false, !HasCells);
    auto BoxC = [&](Kind K, unsigned Position, unsigned Offset, ValueId Previous)
    {
        if (HasCells)
            A.mov(rax, Word(Offset));
        if (K == Kind::Ptr || K == Kind::Word || (!Position && K == Kind::U8))
        {
            Arg(2, rax);
            if (Previous == NoId)
                ImmArg(3, VmValue::NullTag);
            else
            {
                Read(rax, Loc(Previous));
                Arg(3, rax);
            }
            ImmArg(1, Position);
            A.mov(rax, reinterpret_cast<uintptr_t>(&Site));
            A.mov(rax, qword_ptr(rax, offsetof(ForeignSite, Binding)));
            Arg(0, rax);
            Call(Abi->ForeignResult, 4);
            return;
        }
        switch (K)
        {
        case Kind::Void:
            A.mov(rax, VmValue::NullTag);
            return;
        case Kind::U8:
            A.movzx(eax, al);
            A.or_(rax, LiteralWord(VmValue::ByteTag));
            return;
        case Kind::I8:
            A.movsx(rax, al);
            break;
        case Kind::I16:
            A.movsx(rax, ax);
            break;
        case Kind::U16:
            A.movzx(eax, ax);
            break;
        case Kind::I32:
            A.movsxd(rax, eax);
            break;
        case Kind::U32:
            A.mov(eax, eax);
            break;
        case Kind::F32:
        case Kind::F64:
            A.movq(xmm0, rax);
            if (K == Kind::F32)
                A.cvtss2sd(xmm0, xmm0);
            A.movq(rax, xmm0);
            A.ucomisd(xmm0, xmm0);
            A.cmovp(rax, LiteralWord(UINT64_C(0x7ff8000000000000)));
            return;
        default:
            throw std::logic_error("invalid foreign result");
        }
        A.cvtsi2sd(xmm0, rax);
        A.movq(rax, xmm0);
    };
    for (unsigned J = 0; J < S.Params.size(); ++J)
    {
        if (!S.Params[J].ByRef)
            continue;
        auto Out = Outputs.find({V, I.A + 1 + J});
        if (Out == Outputs.end())
            continue;
        BoxC(S.Params[J].Base, J + 1, ForeignArgs + J * 8, N.Inputs[J]);
        A.mov(Word(OutputsBase + Out->second * 8), rax);
    }
    BoxC(S.Result, 0, Return, NoId);
    Write(Loc(V), rax);
}

// 将单条 SSA IR 节点降低为 x64 机器码（涵盖类型守卫、算术/比较、对象/数组/字符串/缓冲区访问、写屏障与内联缓存）
void Emitter::Emit(ValueId V)
{
    const auto& N = F.Nodes[V];
    if (N.Type != Repr::Void && Loc(V).Kind == Bank::Literal)
        return;
    if (N.Op == K::Parameter && !B && Pos <= 2 * ParameterPrefix)
        return;
    const auto& I = InstructionOf(F, N);
    auto Input = [&](unsigned J)
    {
        return Loc(N.Inputs.at(J));
    };
    auto Left = [&]
    {
        Read(rax, Input(0));
    };
    auto Miss = [&]
    {
        return ExitAt(N.State);
    };
    auto Result = [&]
    {
        Write(Loc(V), rax);
    };
    auto FloatResult = [&]
    {
        Move(Loc(V), {Bank::Xmm, 0});
    };
    auto BinaryFloat = [&]
    {
        Float(xmm0, Input(0));
        Float(xmm1, Input(1));
    };
    unsigned Key = unsigned(N.Key);
    switch (N.Op)
    {
    case K::EntryAt:
        A.cmp(dword_ptr(rsp, StartPc), Key);
        A.sete(al);
        A.movzx(eax, al);
        break;
    case K::EntrySlot:
    case K::CatchSlot:
    case K::HomeLoad:
    case K::Parameter:
        if (!Fast)
            A.mov(rax, qword_ptr(r14, 8 * Key));
        else if (auto Count = Fn(F.Function).Body->CaptureCount; Key < Count)
        {
            LoadClosure(rax);
            A.mov(rax, qword_ptr(rax, Layout::Captures));
            A.mov(rax, qword_ptr(rax, 8 * Key));
        }
        else
            A.mov(rax, Word(Actuals + 8 * (Key - Count)));
        break;
    case K::HomeStore:
        Left();
        A.mov(qword_ptr(r14, 8 * Key), rax);
        return;
    case K::Projection:
        A.mov(rax, Word(OutputsBase + 8 * Outputs.at({N.Inputs[0], Key})));
        break;
    case K::InlineArgument:
        Move(Loc(V), Input(0));
        return;
    case K::InlineLeave:
        return;
    case K::CheckValue:
        Left();
        GuardRange(0, VmValue::RaisedTag, Miss());
        break;
    case K::CheckReturn:
        Left();
        ReturnCheck(N.Function, N.Inputs[0], Miss());
        break;
    case K::GuardBool:
        Left();
        GuardRange(VmValue::BoolTag, VmValue::BoolTag + 2, Miss());
        break;
    case K::LoadImport:
        A.mov(rax, reinterpret_cast<uintptr_t>(Fn(N.Function).Imports + N.Key));
        A.mov(rax, qword_ptr(rax));
        A.cmp(rax, LiteralWord(VmValue::NullTag));
        A.je(Miss());
        break;
    case K::LoadExport:
    {
        Left();
        GuardRange(VmValue::NativeTag, VmValue::RaisedTag, Miss());
        auto& Site = Fn(N.Function).ExportSites.at(N.Pc);
        A.mov(r10, reinterpret_cast<uintptr_t>(&Site));
        A.cmp(rax, qword_ptr(r10, offsetof(Codegen::ExportSite, Namespace)));
        A.jne(Miss());
        A.mov(rax, qword_ptr(r10, offsetof(Codegen::ExportSite, Callable)));
        break;
    }
    case K::ResolveScalar:
    {
        auto& Site = Fn(N.Function).ExportSites.at(Key);
        A.mov(rax, reinterpret_cast<uintptr_t>(&Site.FastEntry));
        A.mov(rax, qword_ptr(rax));
        A.test(rax, rax);
        A.jz(Miss());
        break;
    }
    case K::CallScalar:
    {
        const bool Bound = F.Nodes[N.Inputs[0]].Type == Repr::Ptr;
        if (Bound)
        {
            Read(r11, Input(0));
        }
        else
        {
            CheckFlag(Miss());
            Left();
            A.cmp(rax, LiteralWord(VmValue::NullTag));
            A.jne(Miss());
            Read(rax, Input(1));
            GuardRange(VmValue::NativeTag, VmValue::RaisedTag, Miss());
            A.and_(rax, LiteralWord(VmValue::Payload));
            A.mov(r11, qword_ptr(rax, Layout::FastNative));
            A.test(r11, r11);
            A.jz(Miss());
            A.cmp(word_ptr(r11, offsetof(FastNativeTarget, Signature)), Key);
            A.jne(Miss());
        }
        CArguments Layout;
        std::vector<Copy> Moves;
        SaveVolatile(true, true);
        for (unsigned J = Bound ? 1 : 2; J < N.Inputs.size(); ++J)
        {
            auto Arg = Layout.Next(F.Nodes[N.Inputs[J]].Type == Repr::F64);
            if (Arg.Location == CArgument::Bank::Stack)
            {
                Read(rax, Input(J));
                A.mov(Word(ShadowSpace + Arg.Index * 8), rax);
            }
            else
            {
                auto To = Arg.Location == CArgument::Bank::Gp ? Location{Bank::Gp, Arguments[Arg.Index].id()}
                                                              : Location{Bank::Xmm, Arg.Index};
                Moves.push_back({To, Input(J)});
            }
        }
        for (auto M : ResolveMoves(std::move(Moves)))
            Move(M.To, M.From);
        auto Depth = reinterpret_cast<uintptr_t>(Fn(N.Function).Sites.NativeDepth);
        A.mov(r10, Depth);
        A.inc(dword_ptr(r10));
        if (Bound)
            A.call(r11);
        else
            A.call(qword_ptr(r11, offsetof(FastNativeTarget, Entry)));
        A.mov(r10, Depth);
        A.dec(dword_ptr(r10));
        if (N.Type == Repr::F64)
            A.movq(rax, xmm0);
        else
            A.movzx(eax, al);
        SaveVolatile(false, true);
        break;
    }
    case K::GuardNumber:
        Left();
        GuardRange(0, VmValue::NullTag, Miss());
        break;
    case K::GuardNonNull:
        Left();
        A.cmp(rax, LiteralWord(VmValue::NullTag));
        A.je(Miss());
        break;
    case K::GuardType:
    {
        const auto& T = F.Owner->Types[Key];
        auto Range = T.IsScalarContract() ? PrimitiveRange(T.Name) : BoxedTypeRange{};
        Left();
        if (T.Kind == TypeKind::DeclRef && IsOpenObjectContract(*F.Owner, T.Name))
        {
            GuardOpenObject(Miss());
            break;
        }
        if (Range.Limit)
        {
            GuardRange(Range.First, Range.Limit, Miss());
            break;
        }
        if (auto Mask = ArrayContractMask(*F.Owner, T))
        {
            GuardArray(*Mask, Miss());
            break;
        }
        auto& Site = Fn(N.Function).TypeGuards[Key];
        auto Slow = A.new_label(), Hit = A.new_label();
        bool Open = !F.Owner->IsClosedType(static_cast<TypeId>(Key));
        bool PhysicalEnv =
            Open && (InlineClosure(F, N.State) != NoId || ((!Fast || Capturing()) && F.States[N.State].Caller == NoId));
        if (Open)
        {
            if (PhysicalEnv)
                ReadEnvironment(N);
            else
                A.xor_(eax, eax);
            ProbeEnvironment(Site, N.Inputs.size() == 2 ? N.Inputs[1] : NoId, Slow);
            Left();
        }
        else
            A.mov(r11, reinterpret_cast<uintptr_t>(&Site));
        ProbeTypeIdentity(Slow, Hit, T.Kind == TypeKind::TypeParam);
        A.bind(Slow);
        ImmArg(0, reinterpret_cast<uintptr_t>(&Site));
        Left();
        Arg(1, rax);
        if (PhysicalEnv)
        {
            ReadEnvironment(N);
            Arg(2, rax);
        }
        else
            ImmArg(2, 0);
        if (N.Inputs.size() == 2)
        {
            Read(rax, Input(1));
            Arg(3, rax);
        }
        else
            ImmArg(3, VmValue::NullTag);
        Call(Abi->MatchType, 4);
        A.test(eax, eax);
        A.jz(Miss());
        A.bind(Hit);
        Left();
        break;
    }
    case K::Box:
        Box(N.Inputs[0]);
        break;
    case K::Unbox:
        if (N.Type == Repr::F64)
        {
            Move(Loc(V), Input(0));
            return;
        }
        Left();
        A.and_(eax, N.Type == Repr::Bool ? 1 : 255);
        break;
    case K::F64Neg:
        Left();
        A.btc(rax, 63);
        break;
    case K::F64MinAssign:
        // MINSD selects its second operand for equality and unordered inputs.
        Float(xmm0, Input(1));
        Float(xmm1, Input(0));
        A.minsd(xmm0, xmm1);
        FloatResult();
        return;
    case K::F64Bin:
    {
        auto Dest = Loc(V);
        auto Left = Input(0), Right = Input(1);
        auto Out = Dest.Kind == Bank::Xmm && (Dest != Right || Left == Right) ? xmm(Dest.Index) : xmm0;
        const auto OpCode = Op(Key);
        if (OpCode == Op::Div)
        {
            const auto& Divisor = F.Nodes[N.Inputs[1]];
            bool NonZeroConstant = Divisor.Op == K::Constant && std::bit_cast<double>(Divisor.Key) != 0.0;
            if (!NonZeroConstant)
            {
                Read(rax, Right);
                A.shl(rax, 1);
                A.jz(Miss());
            }
        }
        asmjit::InstId Id;
        switch (OpCode)
        {
        case Op::Add:
            Id = asmjit::x86::Inst::kIdAddsd;
            break;
        case Op::Sub:
            Id = asmjit::x86::Inst::kIdSubsd;
            break;
        case Op::Mul:
            Id = asmjit::x86::Inst::kIdMulsd;
            break;
        case Op::Div:
            Id = asmjit::x86::Inst::kIdDivsd;
            break;
        case Op::Mod:
        {
            auto Slow = A.new_label(), Done = A.new_label();
            Float(xmm1, Right);
            // Round trips prove integrality. Exclude the indefinite conversion sentinel
            // to avoid signed division overflow. Restore the dividend sign for a zero result.
            auto Convert = [&](Vec X, Gp Int)
            {
                A.cvttsd2si(Int, X);
                A.cmp(Int, LiteralWord(UINT64_C(1) << 63));
                A.je(Slow);
                A.cvtsi2sd(xmm0, Int);
            };
            Convert(xmm1, r10);
            A.ucomisd(xmm0, xmm1);
            A.jne(Slow);
            A.test(r10, r10);
            A.jz(Slow);
            Float(xmm1, Left);
            Convert(xmm1, rax);
            A.ucomisd(xmm0, xmm1);
            A.jne(Slow);
            A.mov(Word(0), rdx);
            A.cqo();
            A.idiv(r10);
            A.cvtsi2sd(xmm0, rdx);
            A.test(rdx, rdx);
            A.mov(rdx, Word(0));
            A.jnz(Done);
            A.movq(rax, xmm1);
            A.and_(rax, LiteralWord(UINT64_C(1) << 63));
            A.movq(xmm0, rax);
            A.jmp(Done);
            A.bind(Slow);
            Read(rax, Left);
            Arg(0, rax);
            Read(rax, Right);
            Arg(1, rax);
            Call(Abi->Remainder, 2);
            A.movq(xmm0, rax);
            A.bind(Done);
            FloatResult();
            return;
        }
        default:
            throw std::logic_error("invalid floating-point operation");
        }
        Float(Out, Left);
        if (Right.Kind == Bank::Stack || Right.Kind == Bank::Literal)
            A.emit(Id, Out, Memory(Right));
        else if (Right.Kind == Bank::Xmm)
            A.emit(Id, Out, xmm(Right.Index));
        else
        {
            Float(xmm1, Right);
            A.emit(Id, Out, xmm1);
        }
        Move(Dest, {Bank::Xmm, Out.id()});
        return;
    }
    case K::F64Cmp:
        BinaryFloat();
        Compare(Op(Key), true);
        break;
    case K::ToIntegerBits:
    {
        auto Done = A.new_label();
        A.cvttsd2si(rax, FloatOperand(Input(0), xmm0));
        A.cmp(rax, LiteralWord(UINT64_C(1) << 63));
        A.jne(Done);
        Read(rax, Input(0));
        Arg(0, rax);
        Call(Abi->IntegerBits, 1);
        A.bind(Done);
        A.mov(eax, eax);
        break;
    }
    case K::I64Bin:
        if (Key >= unsigned(Op::BitAnd) && Key <= unsigned(Op::ShiftRight))
        {
            Left();
            Read(r10, Input(1));
            switch (Op(Key))
            {
            case Op::BitAnd:
                A.and_(eax, r10d);
                break;
            case Op::BitOr:
                A.or_(eax, r10d);
                break;
            case Op::BitXor:
                A.xor_(eax, r10d);
                break;
            default:
                A.xchg(rcx, r10);
                if (Op(Key) == Op::ShiftLeft)
                    A.shl(eax, cl);
                else
                    A.sar(eax, cl);
                A.mov(rcx, r10);
                break;
            }
            A.movsxd(rax, eax);
            break;
        }
        Left();
        Read(r10, Input(1));
        if (Op(Key) == Op::Add)
            A.add(rax, r10);
        else if (Op(Key) == Op::Sub)
            A.sub(rax, r10);
        else
            A.imul(rax, r10);
        break;
    case K::I64Cmp:
        Left();
        Read(r10, Input(1));
        Compare(Op(Key), false);
        break;
    case K::ByteToF64:
    case K::I64ToF64:
        Left();
        A.cvtsi2sd(xmm0, rax);
        FloatResult();
        return;
    case K::CounterStart:
    case K::F64ToI64Checked:
    {
        if (N.Op == K::CounterStart)
        {
            Left();
            auto Lower = F.Nodes[N.Inputs[1]].Key;
            if (F.Nodes[N.Inputs[0]].Type == Repr::I64)
            {
                if (Lower)
                {
                    A.cmp(rax, LiteralWord(Lower));
                    A.jb(Miss());
                }
                A.cmp(rax, LiteralWord(N.Key));
                A.ja(Miss());
                break;
            }
            if (Lower)
            {
                A.cmp(rax, LiteralWord(std::bit_cast<uint64_t>(double(Lower))));
                A.jb(Miss());
            }
            A.cmp(rax, LiteralWord(std::bit_cast<uint64_t>(double(N.Key))));
            A.ja(Miss());
        }
        auto X = FloatOperand(Input(0), xmm0);
        A.cvttsd2si(rax, X);
        if (N.Op != K::CounterStart)
        {
            A.test(rax, rax);
            A.js(Miss());
        }
        A.cvtsi2sd(xmm1, rax);
        A.ucomisd(X, xmm1);
        if (N.Op != K::CounterStart)
            A.jp(Miss());
        A.jne(Miss());
        break;
    }
    case K::GuardBounds:
        A.cmp(GpOperand(Input(0), rax), GpOperand(Input(1), r10));
        A.jae(Miss());
        return;
    case K::IsType:
    {
        Left();
        if (!Bytecode::PlainValue(F.Nodes[N.Inputs[0]].Fact.Tag))
            GuardRange(0, VmValue::RaisedTag, Miss());
        const auto& T = F.Owner->Types[Key];
        if (auto Mask = ArrayContractMask(*F.Owner, T))
        {
            auto No = A.new_label(), Done = A.new_label();
            GuardArray(*Mask, No);
            A.mov(eax, 1);
            A.jmp(Done);
            A.bind(No);
            A.xor_(eax, eax);
            A.bind(Done);
            break;
        }
        auto Range = T.IsScalarContract() ? PrimitiveRange(T.Name) : BoxedTypeRange{};
        if (Range.Limit)
        {
            if (Range.First)
                A.sub(rax, LiteralWord(Range.First));
            A.cmp(rax, LiteralWord(Range.Limit - Range.First));
            A.setb(al);
            A.movzx(eax, al);
            break;
        }
        auto& Site = Fn(N.Function).TypeGuards[Key];
        bool Open = !F.Owner->IsClosedType(static_cast<TypeId>(Key));
        bool PhysicalEnv =
            Open && (InlineClosure(F, N.State) != NoId || ((!Fast || Capturing()) && F.States[N.State].Caller == NoId));
        ImmArg(0, reinterpret_cast<uintptr_t>(&Site));
        Left();
        Arg(1, rax);
        if (PhysicalEnv)
        {
            ReadEnvironment(N);
            Arg(2, rax);
        }
        else
            ImmArg(2, 0);
        if (N.Inputs.size() == 2)
        {
            Read(rax, Input(1));
            Arg(3, rax);
        }
        else
            ImmArg(3, VmValue::NullTag);
        Call(Abi->IsType, 4);
        A.cmp(eax, -1);
        A.je(Miss());
        break;
    }
    case K::GuardBuffer:
    case K::GuardString:
    {
        Left();
        auto Expected = N.Op == K::GuardBuffer ? VmValue::NativeTag : VmValue::StringTag;
        A.mov(r10, rax);
        A.shr(r10, 48);
        A.cmp(r10d, unsigned(Expected >> 48));
        A.jne(Miss());
        if (N.Op == K::GuardBuffer)
        {
            ObjectPointer(N.Inputs[0]);
            A.cmp(byte_ptr(r11, Layout::NativeMemoryKind), unsigned(VmNativeBox::MemoryKind::Buffer));
            A.jne(Miss());
        }
        break;
    }
    case K::LoadStringByte:
        ObjectPointer(N.Inputs[0]);
        A.mov(r11, qword_ptr(r11, Layout::StringData));
        Read(r10, Input(1));
        A.movzx(eax, byte_ptr(r11, r10));
        break;
    case K::StringLength:
        ObjectPointer(N.Inputs[0]);
        A.mov(rax, qword_ptr(r11, Layout::StringLength));
        break;
    case K::StoreBufferByte:
    case K::LoadBufferByte:
    case K::BufferLength:
    {
        if (N.Op == K::StoreBufferByte)
        {
            Left();
            Arg(0, rax);
            Call(Abi->CanStoreBufferByte, 1);
            A.test(eax, eax);
            A.jz(Miss());
        }
        ObjectPointer(N.Inputs[0]);
        A.mov(r11, qword_ptr(r11, Layout::NativeMemory));
        if (N.Op == K::BufferLength)
        {
            A.mov(rax, qword_ptr(r11, Layout::BufferSize));
            break;
        }
        A.mov(r11, qword_ptr(r11, Layout::BufferData));
        Read(r10, Input(1));
        if (N.Op == K::LoadBufferByte)
            A.movzx(eax, byte_ptr(r11, r10));
        else
        {
            Read(rax, Input(2));
            A.mov(byte_ptr(r11, r10), al);
            return;
        }
        break;
    }
    case K::StringQuery:
        ImmArg(0, Key);
        for (unsigned J = 0; J < N.Inputs.size(); ++J)
        {
            Read(rax, Input(J));
            Arg(1 + J, rax);
        }
        if (N.Inputs.size() == 2)
            ImmArg(3, UINT64_MAX);
        Call(Abi->StringQuery, 4);
        A.cmp(rax, -1);
        A.je(Miss());
        break;
    case K::TryConcat:
    case K::ConcatStrings:
    case K::StringSubstring:
    {
        auto Done = A.new_label();
        if (N.Op == K::TryConcat)
        {
            ActivationArg();
            Left();
            Arg(1, rax);
            Read(rax, Input(1));
            Arg(2, rax);
            Call(Abi->TryConcat, 3);
            A.cmp(rax, -1);
            A.jne(Done);
        }
        RootSpan(N, true);
        ActivationArg();
        if (N.Op == K::StringSubstring)
        {
            for (unsigned J = 0; J < N.Inputs.size(); ++J)
            {
                Read(rax, Input(J));
                Arg(1 + J, rax);
            }
            if (N.Inputs.size() == 2)
                ImmArg(3, 0);
            ImmArg(4, N.Inputs.size() == 3);
            Call(Abi->Substring, 5);
        }
        else
        {
            for (unsigned J = 0; J < N.Inputs.size(); ++J)
            {
                Read(rax, Input(J));
                Arg(4 + J, rax);
            }
            AddrArg(1, 32);
            ImmArg(2, N.Inputs.size());
            Call(Abi->ConcatStrings, 3);
        }
        RootSpan(N, false);
        A.cmp(rax, -1);
        A.je(Miss());
        A.bind(Done);
        break;
    }
    case K::LookupStringSlot:
        ActivationArg();
        Left();
        Arg(1, rax);
        Read(rax, Input(1));
        Arg(2, rax);
        Call(Abi->LookupStringSlot, 3);
        A.test(rax, rax);
        A.je(Miss());
        break;
    case K::LoadDictionaryValue:
        Left();
        A.mov(rax, qword_ptr(rax));
        GuardRange(0, VmValue::RaisedTag, Miss());
        break;
    case K::StoreDictionaryValue:
        Read(rax, Input(1));
        if (!Bytecode::PlainValue(F.Nodes[N.Inputs[1]].Fact.Tag))
            GuardRange(0, VmValue::RaisedTag, Miss());
        Read(r10, Input(0));
        A.mov(qword_ptr(r10), rax);
        return;
    case K::LoadArrayData:
    case K::LoadArrayLen:
        ObjectPointer(N.Inputs[0]);
        A.mov(rax, qword_ptr(r11, N.Op == K::LoadArrayData ? Layout::Data : Layout::Count));
        break;
    case K::GuardAppendCapacity:
    {
        auto Ready = A.new_label();
        ObjectPointer(N.Inputs[0]);
        A.mov(rax, qword_ptr(r11, Layout::Count));
        A.cmp(rax, qword_ptr(r11, Layout::Capacity));
        A.jb(Ready);
        RootSpan(N, true);
        ActivationArg();
        Read(rax, Input(0));
        Arg(1, rax);
        Call(Abi->TryGrowArray, 2);
        RootSpan(N, false);
        A.test(eax, eax);
        A.jz(Miss());
        ObjectPointer(N.Inputs[0]);
        A.mov(rax, qword_ptr(r11, Layout::Count));
        A.bind(Ready);
        break;
    }
    case K::ArrayAppend:
    case K::StoreArrayElem:
    case K::LoadArrayElem:
    {
        const bool Append = N.Op == K::ArrayAppend, Load = N.Op == K::LoadArrayElem;
        const bool Runtime = N.Elements == ArrayLayout::Runtime;
        if (Append || Runtime)
            ObjectPointer(N.Inputs[0]);
        if (Runtime)
            A.movzx(eax, byte_ptr(r11, Layout::Kind));
        Read(r10, Input(Append ? 1 : 2));
        if (Append)
            A.mov(r11, qword_ptr(r11, Layout::Data));
        else
            Read(r11, Input(1));
        DispatchStorage(N.Elements,
                        [&](StorageKind Kind)
                        {
                            if (!Load)
                                Read(rax, Input(Append ? 2 : 3));
                            AccessCell(Kind, N.Type, Load, byte_ptr(r11, r10), qword_ptr(r11, r10, 3));
                        });
        if (Append)
        {
            ObjectPointer(N.Inputs[0]);
            A.inc(qword_ptr(r11, Layout::Count));
        }
        if (!Load)
            return;
        if (N.Effects & MayThrow)
            GuardRange(0, VmValue::RaisedTag, Miss());
        break;
    }
    case K::GuardShape:
        Left();
        ScriptObject(Miss());
        if (I.Code == Op::GetIndex || I.Code == Op::GetIndexOffset || I.Code == Op::SetIndex)
        {
            A.test(byte_ptr(r10, Layout::State), ScriptIndexed);
            A.je(Miss());
        }
        else
        {
            ShapeCache(N);
            A.mov(r11, qword_ptr(r11, offsetof(ShapeSite, Shape)));
            A.test(r11, r11);
            A.jz(Miss());
            A.cmp(r11, qword_ptr(r10, Layout::Shape));
            A.jne(Miss());
        }
        break;
    case K::CheckStore:
    {
        if (I.Code == Op::StoreSlot)
        {
            ObjectPointer(N.Inputs[0]);
            A.mov(r10, qword_ptr(r11, Layout::Shape));
            ShapeCache(N);
            A.test(r10, r10);
            A.jz(Miss());
            A.cmp(r10, qword_ptr(r11, offsetof(ShapeSite, Shape)));
            A.jne(Miss());
        }
        bool Field = I.Code == Op::SetField || I.Code == Op::StoreSlot;
        if (!Field && Codegen::IsDynamicArray(*F.Owner, F.Nodes[N.Inputs[0]].Fact))
        {
            if (!Bytecode::PlainValue(F.Nodes[N.Inputs[1]].Fact.Tag))
            {
                Read(rax, Input(1));
                GuardRange(0, VmValue::RaisedTag, Miss());
            }
            return;
        }
        auto Accepted = A.new_label();
        if (Field)
        {
            if (I.Code == Op::SetField)
                ShapeCache(F.Nodes[N.Inputs[0]]);
            A.movzx(r10d, byte_ptr(r11, offsetof(ShapeSite, AcceptedTypes)));
        }
        else
        {
            ObjectPointer(N.Inputs[0]);
            A.movzx(r10d, byte_ptr(r11, Layout::StoreMask));
            auto Primitive = A.new_label();
            A.test(r10d, r10d);
            A.jnz(Primitive);
            Arg(0, r11);
            Read(rax, Input(1));
            Arg(1, rax);
            Call(Abi->AcceptsArrayElement, 2);
            A.test(eax, eax);
            A.jz(Miss());
            A.jmp(Accepted);
            A.bind(Primitive);
        }
        if (auto Type = Bytecode::PrimitiveValueType(F.Nodes[N.Inputs[1]].Fact.Tag))
        {
            A.test(r10d, TypeBit(*Type));
            A.jz(Miss());
            A.bind(Accepted);
            return;
        }
        if (!Field)
        {
            Read(rax, Input(1));
            if (!Bytecode::PlainValue(F.Nodes[N.Inputs[1]].Fact.Tag))
            {
                A.cmp(rax, LiteralWord(VmValue::RaisedTag));
                A.jae(Miss());
            }
            A.cmp(r10d, UINT8_MAX);
            A.je(Accepted);
            A.shr(rax, 48);
            for (auto [Bits, Type] : {std::pair{VmValue::NullTag, ValueType::Number},
                                      {VmValue::BoolTag, ValueType::Bool},
                                      {VmValue::ByteTag, ValueType::Byte},
                                      {VmValue::NullTag, ValueType::Null},
                                      {VmValue::StringTag, ValueType::String}})
            {
                auto Next = A.new_label();
                A.cmp(eax, unsigned(Bits >> 48));
                if (Type == ValueType::Number)
                    A.jae(Next);
                else
                    A.jne(Next);
                A.test(r10d, TypeBit(Type));
                A.jnz(Accepted);
                A.jmp(Miss());
                A.bind(Next);
            }
            A.test(r10d, TypeBit(ValueType::Object));
            A.jz(Miss());
            A.bind(Accepted);
            return;
        }
        auto Accept = +[](uint64_t Bits, unsigned Mask, const ShapeSite* Site) -> uint32_t
        {
            VmValue Value{Bits};
            if (Value.IsRaised())
                return false;
            if (Mask & TypeBit(Value.ValueTypeTag()))
                return true;
            return Site && Site->AcceptedInstance && Value.IsScriptObject() &&
                   Value.AsScriptObject()->GetTypeDescriptor() == Site->AcceptedInstance;
        };
        Read(rax, Input(1));
        Arg(0, rax);
        Arg(1, r10);
        Arg(2, r11);
        Call(Accept, 3);
        A.test(eax, eax);
        A.jz(Miss());
        A.bind(Accepted);
        return;
    }
    case K::LoadSlot:
    case K::LoadDynField:
    case K::StoreSlot:
    case K::StoreDynField:
    {
        bool Dynamic = N.Op == K::LoadDynField || N.Op == K::StoreDynField;
        if (Dynamic && !N.Guarded)
        {
            if (N.Op == K::LoadDynField)
            {
                RootSpan(N, true);
                ActivationArg();
                ImmArg(1, N.Function);
                ImmArg(2, N.Pc);
                Left();
                Arg(3, rax);
                Call(Abi->GetMemberSlow, 4);
                RootSpan(N, false);
                A.cmp(rax, -1);
                A.je(Miss());
                Result();
                return;
            }
            Step(V);
            return;
        }
        auto Base = r10;
        auto Kind = StorageKind::Runtime;
        if (Dynamic)
        {
            ObjectPointer(N.Inputs[0]);
            // A named field hit guarantees at least one word of payload.
            A.lea(Base, ptr(r11, Layout::InlineFields));
            A.cmp(dword_ptr(r11, Layout::ExternalCapacity), 0);
            A.cmovne(Base, qword_ptr(r11, Layout::InlineFields));
            ShapeCache(F.Nodes[N.Inputs[0]]);
            if (N.Type == Repr::F64)
            {
                A.test(byte_ptr(r11, offsetof(ShapeSite, AcceptedTypes)), TypeBit(ValueType::Number));
                A.jz(Miss());
                Kind = StorageKind::Boxed;
            }
            else if (N.Op == K::StoreDynField && F.Nodes[N.Inputs.back()].Fact.Tag == Bytecode::Kind::Number)
                Kind = StorageKind::Boxed; // CheckStore excludes both narrow layouts.
            else
                A.movzx(eax, byte_ptr(r11, offsetof(ShapeSite, FieldKind)));
            A.mov(r11d, dword_ptr(r11, offsetof(ShapeSite, Index)));
            A.add(Base, r11);
        }
        else
        {
            auto Field = F.Owner->FieldStorage(I.BC.C);
            Kind = Field.Kind;
            ObjectPointer(N.Inputs[0]);
            A.lea(Base, ptr(r11, Layout::InlineFields + (Field.Offset == UINT32_MAX ? 0 : Field.Offset)));
            if (Kind == StorageKind::Runtime || Field.Offset == UINT32_MAX)
            {
                A.mov(r11, qword_ptr(r11, Layout::Shape));
                A.mov(r11, qword_ptr(r11, Layout::Locations));
                if (Kind == StorageKind::Runtime)
                    A.movzx(eax, byte_ptr(r11, int(Key * sizeof(FieldLocation) + offsetof(FieldLocation, Kind))));
                if (Field.Offset == UINT32_MAX)
                {
                    A.mov(r11d, dword_ptr(r11, int(Key * sizeof(FieldLocation) + offsetof(FieldLocation, Offset))));
                    A.add(Base, r11);
                }
            }
        }
        bool Load = N.Op == K::LoadSlot || N.Op == K::LoadDynField;
        DispatchStorage(Kind,
                        [&](StorageKind Knd)
                        {
                            if (!Load)
                                Read(rax, Loc(N.Inputs.back()));
                            AccessCell(Knd, N.Type, Load, byte_ptr(Base), qword_ptr(Base));
                        });
        if (Dynamic && N.Type == Repr::F64)
            GuardRange(0, VmValue::NullTag, Miss());
        else if (Load && (N.Effects & MayThrow))
            GuardRange(0, VmValue::RaisedTag, Miss());
        if (N.Type == Repr::Void)
            return;
        break;
    }
    case K::WriteBarrier:
    {
        auto ValueTag = F.Nodes[N.Inputs[1]].Fact.Tag;
        if (Bytecode::PrimitiveValueType(ValueTag) && ValueTag != Bytecode::Kind::String)
            return;
        auto Skip = A.new_label();
        if (ValueTag != Bytecode::Kind::NonNullClass && ValueTag != Bytecode::Kind::String)
        {
            Read(rax, Input(1));
            A.shr(rax, 48);
            A.sub(eax, unsigned(VmValue::ScriptTag >> 48));
            A.cmp(eax, 1);
            A.ja(Skip);
        }
        ObjectPointer(N.Inputs[0]);
        A.cmp(byte_ptr(r11, Layout::Age), unsigned(ScriptAge::Old));
        A.jne(Skip);
        A.mov(rax, qword_ptr(r11, Layout::OwnerVm));
        A.mov(r10, qword_ptr(rax, Layout::RememberedHead));
        A.mov(qword_ptr(r11, Layout::RememberedNext), r10);
        A.mov(qword_ptr(rax, Layout::RememberedHead), r11);
        A.mov(byte_ptr(r11, Layout::Age), unsigned(ScriptAge::Remembered));
        A.bind(Skip);
        return;
    }
    case K::SafepointPoll:
        // Disabled for KnownClear loops (single-threaded VM cannot set CollectionPending here).
        // Remove this early return if async loop interruption is added later.
        if (KnownClear)
            return;
        CheckFlag(Miss(), true);
        return;
    case K::GuardClosure:
        Left();
        GuardRange(VmValue::NativeTag, VmValue::RaisedTag, Miss());
        ObjectPointer(N.Inputs.front());
        A.mov(r10, reinterpret_cast<uintptr_t>(&Fn(N.Target).Sites));
        A.cmp(qword_ptr(r11, Layout::CallableSites), r10);
        A.jne(Miss());
        A.cmp(qword_ptr(r11, Layout::ClosureEnvironment), 0);
        A.jne(Miss());
        break;
    case K::LoadCapture:
        ObjectPointer(N.Inputs.front());
        A.mov(r11, qword_ptr(r11, Layout::Captures));
        A.mov(rax, qword_ptr(r11, Key * 8));
        break;
    case K::GuardCallable:
    {
        auto Target = Fn(N.Function).Constants[N.Target].Bits;
        Left();
        if (I.Code == Op::CallVirtual)
        {
            ObjectPointer(N.Inputs.front());
            A.mov(r10, qword_ptr(r11, Layout::Shape));
            A.mov(r10, qword_ptr(r10, Layout::MethodKey));
            auto& Method = Fn(N.Function).MethodCache.at(N.Pc);
            auto Hit = A.new_label();
            A.mov(r11, reinterpret_cast<uintptr_t>(&Method));
            A.mov(rax, Target);
            for (unsigned J = 0; J < PicEntries; ++J)
            {
                auto NextEntry = A.new_label();
                A.cmp(r10, qword_ptr(r11, J * sizeof(MethodEntry)));
                A.jne(NextEntry);
                A.cmp(rax, qword_ptr(r11, J * sizeof(MethodEntry) + offsetof(MethodEntry, Target)));
                A.je(Hit);
                A.bind(NextEntry);
            }
            A.jmp(Miss());
            A.bind(Hit);
        }
        else
        {
            A.mov(r10, Target);
            A.cmp(rax, r10);
            A.jne(Miss());
            if (I.Code == Op::CallMethod)
            {
                Read(rax, Input(1));
                ScriptObject(Miss());
            }
        }
        return;
    }
    case K::GuardAllocation:
        CheckFlag(Miss());
        if (!Fast && N.Key)
        {
            A.cmp(dword_ptr(r15, offsetof(FeatherNativeActivation, DepthBudget)), Key);
            A.jb(Miss());
        }
        return;
    case K::InlineEnter:
    {
        unsigned Depth = CallDepth(F, N.State);
        CheckFlag(Miss());
        if (!Fast)
        {
            A.cmp(dword_ptr(r15, offsetof(FeatherNativeActivation, DepthBudget)), Depth);
            A.jb(Miss());
        }
        CheckCallArguments(N);
        return;
    }
    case K::CallVirtual:
    case K::CallDirect:
        Direct(V);
        return;
    case K::ResolveForeign:
        A.mov(rax, reinterpret_cast<uintptr_t>(&Fn(N.Function).ForeignSites[N.Key].Entry));
        A.mov(rax, qword_ptr(rax));
        A.test(rax, rax);
        A.jz(Miss());
        break;
    case K::CallForeign:
        ForeignCall(V);
        return;
    case K::StringDefault:
        A.mov(rax, Fn(unsigned(N.Key >> 32)).StringDefaults.at(Key).Bits);
        break;
    case K::LoadGlobal:
    {
        auto Slow = A.new_label(), Done = A.new_label();
        A.mov(r11, reinterpret_cast<uintptr_t>(&Fn(N.Function).GlobalCache.at(N.Pc)));
        A.mov(r11, qword_ptr(r11));
        A.test(r11, r11);
        A.jz(Slow);
        A.mov(rax, qword_ptr(r11));
        GuardRange(0, VmValue::RaisedTag, Miss());
        A.jmp(Done);
        A.bind(Slow);
        ActivationArg();
        ImmArg(1, N.Function);
        ImmArg(2, N.Pc);
        ImmArg(3, Key);
        Call(Abi->LoadGlobalSlow, 4);
        A.cmp(rax, -1);
        A.je(Miss());
        A.bind(Done);
        break;
    }
    case K::RuntimeOp:
        if (N.IsLeafArrayCall())
        {
            ImmArg(0, I.BC.C);
            for (unsigned J = 0; J < 3; ++J)
            {
                if (J < N.Inputs.size())
                {
                    Box(N.Inputs[J]);
                    Arg(J + 1, rax);
                }
                else
                    ImmArg(J + 1, UINT64_MAX);
            }
            Call(Abi->ArrayOp, 4);
            A.cmp(rax, -1);
            A.je(Miss());
            break;
        }
        if (N.VirtualClosure == NoId && Codegen::UsesWorkerOp(I.Code))
        {
            RootSpan(N, true);
            const auto Offset = unsigned(N.Roots.size()) * 8;
            Pack(N.Inputs, false, Offset);
            ActivationArg();
            ImmArg(1, N.Function);
            ImmArg(2, N.Pc);
            if (I.Code == Op::BindFactory && !F.Owner->IsClosedType(I.Bx))
            {
                ReadEnvironment(N);
                Arg(3, rax);
            }
            else
                ImmArg(3, 0);
            AddrArg(4, Scratch + Offset);
            ImmArg(5, 0);
            Call(Abi->WorkerOp, 6);
            RootSpan(N, false);
            A.cmp(rax, -1);
            A.je(Miss());
            break;
        }
        if (N.VirtualClosure != NoId)
        {
            unsigned Slot = ClosureBase + ClosureOffsets.at(V);
            A.mov(rax, VmValue::NullTag);
            A.mov(Word(Slot), rax);
            auto Def = LiteralDefinition(F, V);
            const auto& Literal = F.Nodes[Def];
            if (Def == V)
            {
                A.xor_(eax, eax);
                A.mov(Word(Slot + 8), rax);
                for (unsigned J = 0; J < Literal.Inputs.size(); ++J)
                {
                    Box(Literal.Inputs[J]);
                    A.mov(Word(Slot + 16 + 8 * J), rax);
                }
                A.mov(rax, Fn(N.Function).Constants[I.BC.B].Bits);
            }
            else
            {
                auto Inner = ClosureOffsets.find(Def);
                if (Inner == ClosureOffsets.end())
                {
                    ObjectPointer(Def);
                    A.mov(r11, qword_ptr(r11, Layout::Captures));
                }
                for (unsigned J = 0; J < Literal.Inputs.size(); ++J)
                {
                    A.mov(rax, Inner == ClosureOffsets.end() ? qword_ptr(r11, 8 * J)
                                                             : Word(ClosureBase + Inner->second + 16 + 8 * J));
                    A.mov(Word(Slot + 16 + 8 * J), rax);
                }
                ActivationArg();
                ImmArg(1, N.Function);
                ImmArg(2, N.Pc);
                ImmArg(3, InstructionOf(F, Literal).BC.B);
                ReadEnvironment(N);
                Arg(4, rax);
                if (N.Inputs.size() == 2)
                {
                    Read(rax, Input(1));
                    Arg(5, rax);
                }
                else
                    ImmArg(5, VmValue::NullTag);
                Call(Abi->ClosurePrototype, 6);
                A.cmp(rax, -1);
                A.je(Miss());
                A.mov(r11, VmValue::Payload);
                A.and_(r11, rax);
                A.mov(r10, qword_ptr(r11, Layout::ClosureEnvironment));
                A.mov(Word(Slot + 8), r10);
            }
            break;
        }
        if (I.Code == Op::JumpIfTrue || I.Code == Op::JumpIfFalse)
        {
            Left();
            auto Tag = F.Nodes[N.Inputs[0]].Fact.Tag;
            if (!Bytecode::PlainValue(Tag))
                GuardRange(0, VmValue::RaisedTag, Miss());
            if (Tag == Bytecode::Kind::String || !Bytecode::PlainValue(Tag))
            {
                A.mov(r10, rax);
                A.shr(r10, 48);
                A.cmp(r10d, unsigned(VmValue::StringTag >> 48));
                A.je(Miss());
            }
            auto False = A.new_label(), End = A.new_label();
            for (auto Tag : {VmValue::NullTag, VmValue::BoolTag, VmValue::ByteTag})
            {
                A.mov(r10, Tag);
                A.cmp(rax, r10);
                A.je(False);
            }
            A.shl(rax, 1);
            A.setne(al);
            A.movzx(eax, al);
            A.jmp(End);
            A.bind(False);
            A.xor_(eax, eax);
            A.bind(End);
            if (I.Code == Op::JumpIfFalse)
                A.xor_(eax, 1);
            break;
        }
        if (I.Code == Op::ResolveMethod)
        {
            auto Slow = A.new_label(), Done = A.new_label();
            auto Out = Outputs.find({V, I.A + 1u});
            Left();
            ScriptObject(Slow);
            A.mov(r11, qword_ptr(r10, Layout::Shape));
            auto KeyReady = A.new_label(), TryArray = A.new_label();
            A.test(r11, r11);
            A.jz(TryArray);
            A.mov(r11, qword_ptr(r11, Layout::MethodKey));
            A.jmp(KeyReady);
            A.bind(TryArray);
            A.test(byte_ptr(r10, Layout::State), ScriptIndexed);
            A.je(Slow);
            A.mov(r11, reinterpret_cast<uintptr_t>(Fn(N.Function).Sites.ArrayReceiver));
            A.bind(KeyReady);
            CachedMethod(N, Slow);
            if (Out != Outputs.end())
            {
                Read(r10, Input(0));
                A.mov(Word(OutputsBase + 8 * Out->second), r10);
            }
            A.jmp(Done);
            A.bind(Slow);
            const auto SecondOff = unsigned(N.Roots.size()) * 8;
            RootSpan(N, true);
            ActivationArg();
            ImmArg(1, N.Function);
            ImmArg(2, N.Pc);
            Left();
            Arg(3, rax);
            AddrArg(4, Scratch + SecondOff);
            Call(Abi->ResolveMethodSlow, 5);
            RootSpan(N, false);
            A.cmp(rax, -1);
            A.je(Miss());
            if (Out != Outputs.end())
            {
                A.mov(r10, Word(Scratch + SecondOff));
                A.mov(Word(OutputsBase + 8 * Out->second), r10);
            }
            A.bind(Done);
            break;
        }
        if (I.Code == Op::Equal || I.Code == Op::NotEqual || I.Code == Op::BranchEqual || I.Code == Op::BranchNotEqual)
        {
            bool Null = F.Nodes[N.Inputs[0]].Op == K::Null || F.Nodes[N.Inputs[1]].Op == K::Null;
            Left();
            Read(r10, Input(1));
            if (Null)
            {
                const bool NullL = F.Nodes[N.Inputs[0]].Op == K::Null;
                auto OtherFact = F.Nodes[N.Inputs[NullL ? 1 : 0]].Fact.Tag;
                if (!Bytecode::PlainValue(OtherFact))
                {
                    auto Other = NullL ? r10 : rax;
                    A.mov(r11, VmValue::RaisedTag);
                    A.cmp(Other, r11);
                    A.jae(Miss());
                }
                A.cmp(rax, r10);
                A.sete(al);
            }
            else
            {
                auto Strings = A.new_label(), LeftString = A.new_label(), Mixed = A.new_label();
                auto Same = A.new_label(), Done = A.new_label();
                const bool StringL = F.Nodes[N.Inputs[0]].Fact.Tag == Bytecode::Kind::String;
                const bool StringR = F.Nodes[N.Inputs[1]].Fact.Tag == Bytecode::Kind::String;
                auto Tag = [&](Gp Bits, uint64_t Expected)
                {
                    A.mov(r11, Bits);
                    A.shr(r11, 48);
                    A.cmp(r11d, unsigned(Expected >> 48));
                };
                if (!StringL && !StringR)
                {
                    auto Num = A.new_label(), Identity = A.new_label(), CompareBits = A.new_label();
                    A.cmp(rax, LiteralWord(VmValue::NullTag));
                    A.jb(Num);
                    Tag(rax, VmValue::BoolTag);
                    A.jne(Identity);
                    Tag(r10, VmValue::BoolTag);
                    A.jne(Strings);
                    A.jmp(CompareBits);
                    A.bind(Identity);
                    auto RightIdentity = A.new_label();
                    A.cmp(rax, LiteralWord(VmValue::NullTag));
                    A.je(RightIdentity);
                    Tag(rax, VmValue::ScriptTag);
                    A.jne(Strings);
                    A.bind(RightIdentity);
                    A.cmp(r10, LiteralWord(VmValue::NullTag));
                    A.je(CompareBits);
                    Tag(r10, VmValue::ScriptTag);
                    A.jne(Strings);
                    A.bind(CompareBits);
                    A.cmp(rax, r10);
                    A.sete(al);
                    A.jmp(Done);
                    A.bind(Num);
                    A.cmp(r10, LiteralWord(VmValue::NullTag));
                    A.jae(Strings);
                    A.movq(xmm0, rax);
                    A.movq(xmm1, r10);
                    A.ucomisd(xmm0, xmm1);
                    A.sete(al);
                    A.setnp(r10b);
                    A.and_(al, r10b);
                    A.jmp(Done);
                }
                A.bind(Strings);
                if (!StringL)
                {
                    Tag(rax, VmValue::StringTag);
                    A.je(LeftString);
                    if (!StringR)
                    {
                        Tag(r10, VmValue::StringTag);
                        A.jne(Miss());
                    }
                    if (!Bytecode::PlainValue(F.Nodes[N.Inputs[0]].Fact.Tag))
                    {
                        A.cmp(rax, LiteralWord(VmValue::RaisedTag));
                        A.jae(Miss());
                    }
                    A.jmp(Mixed);
                }
                A.bind(LeftString);
                A.cmp(rax, r10);
                A.je(Same);
                if (!StringR)
                {
                    if (!Bytecode::PlainValue(F.Nodes[N.Inputs[1]].Fact.Tag))
                    {
                        A.cmp(r10, LiteralWord(VmValue::RaisedTag));
                        A.jae(Miss());
                    }
                    Tag(r10, VmValue::StringTag);
                    A.jne(Mixed);
                }
                Arg(0, rax);
                Arg(1, r10);
                A.and_(rax, LiteralWord(VmValue::Payload));
                A.and_(r10, LiteralWord(VmValue::Payload));
                A.mov(r11, qword_ptr(rax, Layout::StringLength));
                A.cmp(r11, qword_ptr(r10, Layout::StringLength));
                A.jne(Mixed);
                Call(Abi->EqualStringBytes, 2);
                A.jmp(Done);
                A.bind(Same);
                A.mov(eax, 1);
                A.jmp(Done);
                A.bind(Mixed);
                A.xor_(eax, eax);
                A.bind(Done);
            }
            A.movzx(eax, al);
            if (I.Code == Op::NotEqual || I.Code == Op::BranchNotEqual)
                A.xor_(eax, 1);
            if (N.Type == Repr::Bool)
            {
                if (I.Flags & Instruction::Invert)
                    A.xor_(eax, 1);
                for (auto [Slot, Index] : {std::pair{unsigned(I.A), 0u}, std::pair{unsigned(I.BC.B), 1u}})
                {
                    auto It = Outputs.find({V, Slot});
                    if (It == Outputs.end())
                        continue;
                    Read(r10, Input(Index));
                    A.cmp(r10, LiteralWord(VmValue::ScriptTag));
                    A.cmovae(r10, LiteralWord(VmValue::NullTag));
                    A.mov(Word(OutputsBase + 8 * It->second), r10);
                }
            }
            else
            {
                A.mov(r10, VmValue::BoolTag);
                A.or_(rax, r10);
            }
            break;
        }
        Step(V);
        return;
    case K::CallDynamic:
        Direct(V);
        return;
    case K::NewArray:
    case K::NewInstance:
        ActivationArg();
        ImmArg(1, N.Function);
        ImmArg(2, N.Pc);
        if (I.Code == Op::NewInstance)
            Call(Abi->TryNewInstance, 3);
        else
        {
            if (!F.Owner->IsClosedType(I.Bx))
            {
                ReadEnvironment(N);
                Arg(3, rax);
            }
            else
                ImmArg(3, 0);
            if (N.Inputs.empty())
                ImmArg(4, VmValue::NullTag);
            else
            {
                Left();
                Arg(4, rax);
            }
            ImmArg(5, uint32_t(N.Elements));
            Call(Abi->TryNewTyped, 6);
        }
        A.cmp(rax, -1);
        A.je(Miss());
        break;
    default:
        throw std::logic_error("unexpected x64 SSA instruction");
    }
    Result();
}

// x64 JIT 编译产物的 RAII 封装：持有可执行代码入口与 Windows SEH 展开表注册状态
struct X64Function final : NativeFunction
{
    explicit X64Function(JitRuntime& Runtime) : Runtime(Runtime)
    {
    }

    ~X64Function() override
    {
#ifdef _WIN32
        if (Registered)
            RtlDeleteFunctionTable(Rows.data());
#endif
        if (Entry)
            Runtime.release(Entry);
    }
#ifdef _WIN32
    std::vector<RUNTIME_FUNCTION> Rows;
    bool Registered = false;
#endif
    JitRuntime& Runtime;
};

// x64 JIT 后端实现：采集运行时 IC 快照、构建优化 SSA IR，并按需同时发射常规入口与 DirectEntry
class X64Backend final : public Backend
{
public:
    std::unique_ptr<NativeFunction> Compile(const FunctionRuntime& Function, const bool* Pending,
                                            size_t Budget) override
    {
        const auto& Owner = Function.Function->GetOwner();
        auto Profile = PredictIrSites(*Owner);
        std::vector<const FunctionRuntime*> Functions(Owner->Constants.size());
        unsigned Id = NoId;
        for (unsigned J = 0; J < Functions.size(); ++J)
        {
            // Imported slots hold another module's runtime. Only local bodies
            // have bytecode, verification and cache PCs in this IR namespace.
            if (Owner->Constants[J].Type != Constant::Kind::Function)
                continue;
            if (Owner->Constants[J].Function.get() == Function.Body)
            {
                Id = J;
                Functions[J] = &Function;
            }
            else if (Function.Constants && Function.Constants[J].IsNativeObject())
                Functions[J] = Function.Constants[J].NativeBox()->Script;
            if (Functions[J])
                Functions[J]->BindSsaSites();
        }
        if (Id == NoId)
            return {};
        for (unsigned J = 0; J < Functions.size(); ++J)
            if (auto* Fn = Functions[J])
            {
                using FieldKey = std::tuple<uint64_t, const ObjectShape*, uint32_t, uint8_t, const TypeDescriptor*>;
                std::map<FieldKey, uint64_t> Fields;
                for (unsigned Pc = 0; Pc < Fn->ShapeCache.size(); ++Pc)
                {
                    auto& Cache = Fn->ShapeCache[Pc];
                    if (Fn->Code[Pc].Code == Op::GetField)
                        Profile[{J, Pc}] = {IrSite::Kind::Field,
                                            (uint64_t(J) << 32) | (uint64_t(Fn->Code[Pc].BC.C) << 1)};
                    auto It = Profile.find({J, Pc});
                    if (!Cache.Shape || It == Profile.end() || It->second.Tag != IrSite::Kind::Field)
                        continue;
                    // Equal identities share a checked slot only for the same
                    // field name and access contract in this immutable snapshot.
                    FieldKey Key{It->second.Identity, Cache.Shape, Cache.Index, Cache.AcceptedTypes,
                                 Cache.AcceptedInstance};
                    auto Identity = (uint64_t{1} << 63) | (uint64_t(J) << 32) | Fields.size();
                    It->second.Identity = Fields.try_emplace(Key, Identity).first->second;
                }
                for (unsigned Pc = 0; Pc < Fn->MethodCache.size(); ++Pc)
                {
                    const auto& Entries = Fn->MethodCache[Pc].Entries;
                    if (!Entries.front().Receiver)
                        continue;
                    auto CallPc = Pc;
                    if (Fn->Code[Pc].Code == Op::ResolveMethod && Pc + 1 < Fn->Body->Code.size() &&
                        Fn->Code[Pc + 1].Code == Op::CallMethod && Fn->Code[Pc + 1].BC.B == Fn->Code[Pc].A)
                        ++CallPc;
                    else if (Fn->Code[Pc].Code != Op::CallVirtual)
                        continue;
                    auto Key = std::pair{J, CallPc};
                    // The virtual fast path already dispatches through the live
                    // method cache. A single warmup target must not freeze an
                    // ambiguous call site for the lifetime of the compiled code.
                    if (Fn->Code[Pc].Code == Op::CallVirtual && !Profile.contains(Key))
                        continue;
                    Profile.erase(Key);
                    if (Entries[1].Receiver)
                        continue;
                    auto Target = Entries[0].Target;
                    if (!Target.IsNativeObject())
                        continue;
                    auto It = std::ranges::find(Functions, Target.NativeBox()->Script);
                    if (It != Functions.end() && *It)
                        Profile[Key] = {IrSite::Kind::Callable, (uint64_t(J) << 32) | Pc,
                                        unsigned(It - Functions.begin())};
                }
            }
        auto IR = BuildIr(Owner, Id, Owner->Verification(*Function.Body), Profile, true);
        OptimizeIr(IR, Profile);
        CodeHolder Code;
        if (Code.init(Runtime.environment()) != Error::kOk)
            return {};
        EmitErrors Errors;
        Code.set_error_handler(&Errors);
        Emitter Generate(Code, IR, Functions, Pending);
        Generate.SelfDirect = Generate.A.new_label();
        Generate.Run();
        auto Result = std::make_unique<X64Function>(Runtime);
#ifdef _WIN32
        Result->Rows.push_back(Generate.UnwindRow);
#endif
        Label Direct;
        if (HasDirectEntry(*Owner, Id))
        {
            auto Graph = BuildIr(Owner, Id, Owner->Verification(*Function.Body), Profile);
            OptimizeIr(Graph, Profile);
            Emitter Fast(Code, Graph, Functions, Pending, true);
            Fast.A.set_offset(Code.code_size());
            Fast.Entry = Fast.SelfDirect = Generate.SelfDirect;
            Fast.Run();
            Result->MayCollect = Fast.MayCollect;
            Result->Replayable = !Function.Body->CaptureCount && ReplayableCallback(Graph);
            Direct = Fast.Entry;
#ifdef _WIN32
            Result->Rows.push_back(Fast.UnwindRow);
#endif
        }
        if (Code.code_size() > Budget)
            return {};
        if (Runtime.add(&Result->Entry, &Code) != Error::kOk)
            return {};
        if (Direct.is_valid())
            Result->DirectEntry = reinterpret_cast<const uint8_t*>(Result->Entry) + Code.label_offset_from_base(Direct);

#ifdef _WIN32
        Result->Registered =
            RtlAddFunctionTable(Result->Rows.data(), DWORD(Result->Rows.size()), DWORD64(Result->Entry)) != FALSE;
        if (!Result->Registered)
            return {};
#endif
        Result->Bytes = Code.code_size();
        return Result;
    }

private:
    static constexpr JitAllocator::CreateParams Allocation{JitAllocatorOptions::kUseDualMapping};
    JitRuntime Runtime{&Allocation};
};
} // namespace

std::unique_ptr<Backend> CreateX64Backend()
{
    return std::make_unique<X64Backend>();
}
} // namespace Feather::Jit
