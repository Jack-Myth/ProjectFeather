#include "../Backend.hpp"
#include "CallingConvention.hpp"
#include "../../Codegen/Analysis.hpp"
#include <asmjit/core/jit_runtime.h>
#include <bit>

#include "../../Codegen/ObjectLayout.hpp"

namespace Feather::Jit {
namespace {
using namespace asmjit;
using namespace asmjit::x86;
using X64::Registers;
using Layout = NativeObjectLayout;

class EmitErrors final : public ErrorHandler {
public:
    bool Failed = false;
    void handle_error(Error, const char*, BaseEmitter*) override { Failed = true; }
};

class Emitter {
public:
    Emitter(CodeHolder& Code, const FunctionRuntime& Function, const bool* CollectionPending)
        : A(&Code), Function(Function), Info(*Function.Body), CollectionPending(CollectionPending) {
        for (size_t I = 0; I < Info.Sites.size(); ++I) {
            Entries.push_back(A.new_label());
            Exits.push_back(A.new_label());
        }
    }

    void Emit() {
        // This entry is published only for the actual rooted VM-local target.
        // The private window already contains exactly SimpleArity arguments.
        if (Function.SimpleArity != SIZE_MAX &&
#ifdef FEATHER_TYPE_CONTRACTS
            Function.Body->ParameterTypes.empty() && Function.Body->ReturnType.empty() &&
#endif
            Codegen::ReplayableLeaf(*Function.Body, *Function.Function->GetOwner())) {
            Leaf = A.new_label();
            A.bind(Leaf);
            if (!Function.Initialized) {
                A.mov(rax, VmValue::NullTag);
                for (unsigned N = Function.Body->ParameterCount; N < Function.RegisterCount; ++N)
                    A.mov(Slot(N), rax);
            }
        }
        auto Region = Info.NumericRegions.begin();
        for (Pc = 0; Pc < Entries.size(); ++Pc) {
            A.bind(Entries[Pc]);
#ifdef FEATHER_TYPE_CONTRACTS
            // The VM validates parameters on every visit to PC zero.
            if (Pc == 0 && !Function.Body->ParameterTypes.empty()) A.jmp(Cold());
#endif
            if (Region != Info.NumericRegions.end() && Region->Begin == Pc) {
                EmitNumericRegion(*Region++);
                continue;
            }
            if (Info.Sites[Pc].LoopHeader) Poll();
            EmitInstruction(Function.Code[Pc]);
        }
        for (Pc = 0; Pc < Exits.size(); ++Pc) {
            A.bind(Exits[Pc]);
            A.mov(eax, Pc);
            A.ret();
        }
    }
    Label Leaf;
    std::vector<Label> Entries;

private:
    Assembler A;
    const FunctionRuntime& Function;
    Codegen::Analysis Info;
    const bool* CollectionPending;
    std::vector<Label> Exits;
    uint32_t Pc = 0;

    const Codegen::NumericRegion* Active = nullptr;
    Label RegionTarget;
    std::vector<std::pair<uint32_t, Label>> Bailouts;
    Label Cold() {
        if (!Active) return Exits[Pc];
        if (Bailouts.empty() || Bailouts.back().first != Pc)
            Bailouts.emplace_back(Pc, A.new_label());
        return Bailouts.back().second;
    }
    const Label& Target() const { return Active ? RegionTarget : Entries[Info.Sites[Pc].Target]; }
    static Mem Slot(unsigned N) { return qword_ptr(Registers, static_cast<int>(N * sizeof(VmValue))); }
    void Poll() {
        A.mov(r11, reinterpret_cast<uintptr_t>(CollectionPending));
        A.cmp(byte_ptr(r11), 0);
        A.jne(Cold());
    }
    Vec Resident(unsigned N) const {
        if (Active) for (unsigned K = 0; K < Active->Residents.size(); ++K)
            if (Active->Residents[K].Slot == N) return xmm(3 + K);
        return {};
    }
    void Canonicalize(Vec X) {
        auto Done = A.new_label();
        A.ucomisd(X, X);
        A.jnp(Done);
        A.mov(rax, VmValue::FromNumber(std::numeric_limits<double>::quiet_NaN()).Bits);
        A.movq(X, rax);
        A.bind(Done);
    }
    void WriteDouble(unsigned N, Vec X) {
        auto Dest = Resident(N);
        // A guarded live-in can hold raw IEEE NaNs until its next spill.
        // A write-only temporary might still contain an unrelated boxed value
        // on an early exit, so keep that location boxed at every write.
        if (Active && (!Dest.is_valid() || !Active->Residents[Dest.id() - 3].LiveIn)) Canonicalize(X);
        if (Dest.is_valid()) A.movapd(Dest, X);
        else A.movq(Slot(N), X);
    }
    void Spill() {
        for (const auto& R : Active->Residents) {
            if (!R.Written) continue;
            auto X = Resident(R.Slot);
            if (R.LiveIn) Canonicalize(X);
            A.movq(Slot(R.Slot), X);
        }
    }
    void EmitNumericRegion(const Codegen::NumericRegion& Region) {
        // All live-ins pass the NaN-box tag guard before any write. Every
        // definition through the back-edge is numeric, so the guard dominates
        // every iteration. A PC entry in the middle uses its scalar cold step.
        A.mov(r10, VmValue::NullTag);
        for (auto N : Region.Inputs) {
            A.cmp(Slot(N), r10);
            A.jae(Cold());
        }
        Active = &Region;
        for (auto& R : Region.Residents) A.movq(Resident(R.Slot), Slot(R.Slot));
        const auto Body = A.new_label(), Taken = A.new_label();
        auto TargetPc = Info.Sites[Region.End - 1].Target;
        RegionTarget = TargetPc == Region.Begin ? Body : Taken;
        A.bind(Body);
        Bailouts.clear();
        for (Pc = Region.Begin; Pc < Region.End; ++Pc) {
            if (Pc != Region.Begin) Entries[Pc] = Exits[Pc];
            if (Info.Sites[Pc].LoopHeader) Poll();
            EmitInstruction(Function.Code[Pc]);
        }
        Spill();
        A.jmp(Entries[Region.End]);
        if (TargetPc != UINT32_MAX && TargetPc != Region.Begin) {
            A.bind(Taken);
            Spill();
            A.jmp(Entries[TargetPc]);
        }
        for (auto [FaultPc, Exit] : Bailouts) {
            A.bind(Exit);
            Spill();
            A.jmp(Exits[FaultPc]);
        }
        Active = nullptr;
        Pc = Region.End - 1;
    }
    void Number(unsigned N, Vec X) {
        if (Active) {
            auto Source = Resident(N);
            if (Source.is_valid()) A.movapd(X, Source);
            else A.movq(X, Slot(N));
            return;
        }
        A.mov(rax, Slot(N));
        A.mov(r10, VmValue::NullTag);
        A.cmp(rax, r10);
        A.jae(Cold());
        A.movq(X, rax);
    }
    void Double(double N, Vec X) {
        A.mov(rax, std::bit_cast<uint64_t>(N));
        A.movq(X, rax);
    }
    void Checked(Gp Value) {
        A.mov(r10, VmValue::RaisedTag);
        A.cmp(Value, r10);
        A.jae(Cold());
    }
    void StoreNumber(unsigned N) {
        if (!Active) {
            // Replay with the original operands for NaN canonicalization.
            A.ucomisd(xmm0, xmm0);
            A.jp(Cold());
        }
        WriteDouble(N, xmm0);
    }
    void Receiver(unsigned N) {
        A.mov(r8, Slot(N));
        A.mov(rax, r8);
        A.shr(rax, 48);
        A.cmp(eax, VmValue::ScriptTag >> 48);
        A.jne(Cold());
        A.mov(r10, VmValue::Payload);
        A.and_(r8, r10);
    }
    void AccessSlot(Mem Address, unsigned N, bool Set) {
        A.mov(rax, Set ? Slot(N) : Address);
        Checked(rax);
        A.mov(Set ? Address : Slot(N), rax);
    }

    void Field(const Instruction& I) {
        auto& Cache = Function.ShapeCache;
        if (Cache.empty()) Cache.resize(Entries.size());
        auto& Site = Cache[Pc];
        Receiver(I.BC.B);
        A.mov(r11, reinterpret_cast<uintptr_t>(&Site));
        A.mov(r9, qword_ptr(r11, offsetof(FunctionRuntime::ShapeSite, Shape)));
        A.test(r9, r9);
        A.jz(Cold());
        A.cmp(r9, qword_ptr(r8, Layout::Shape));
        A.jne(Cold());
        A.cmp(qword_ptr(r8, Layout::Capacity), Layout::InlineCount);
        A.jne(Cold());
        A.mov(r9d, dword_ptr(r11, offsetof(FunctionRuntime::ShapeSite, Index)));
        if (I.Code == Op::SetField) {
            auto Accepted = A.new_label();
            const auto Mask = byte_ptr(r11, offsetof(FunctionRuntime::ShapeSite, AcceptedTypes));
            A.cmp(Mask, UINT8_MAX);
            A.je(Accepted);
            Number(I.A, xmm0);
            A.test(Mask, TypeBit(ValueType::Number));
            A.jz(Cold());
            A.bind(Accepted);
        }
        AccessSlot(qword_ptr(r8, r9, 3, Layout::Inline), I.A, I.Code == Op::SetField);
    }

    void Index(const Instruction& I) {
        Receiver(I.BC.B);
        A.cmp(byte_ptr(r8, Layout::Indexed), 0);
        A.je(Cold());
        Number(I.BC.C, xmm0);
        if (I.Code == Op::GetIndexOffset && I.Flags) {
            Double(std::bit_cast<int8_t>(I.Flags), xmm1);
            A.addsd(xmm0, xmm1);
        }
        A.xorpd(xmm1, xmm1);
        A.ucomisd(xmm0, xmm1);
        A.jb(Cold()); // Negative or unordered.
        A.cvtsi2sd(xmm1, qword_ptr(r8, Layout::Count));
        A.ucomisd(xmm1, xmm0);
        A.jbe(Cold());
        A.cvttsd2si(r9, xmm0);
        A.cvtsi2sd(xmm1, r9);
        A.ucomisd(xmm0, xmm1);
        A.jp(Cold());
        A.jne(Cold());
        A.mov(r8, qword_ptr(r8, Layout::Data));
        AccessSlot(qword_ptr(r8, r9, 3), I.A, I.Code == Op::SetIndex);
    }

    void ResolveMethod(const Instruction& I) {
        auto& Cache = Function.MethodCache;
        if (Cache.empty()) Cache.resize(Entries.size());
        Receiver(I.BC.B);
        A.mov(r9, qword_ptr(r8, Layout::Shape));
        auto HasShape = A.new_label();
        A.test(r9, r9);
        A.jnz(HasShape);
        A.cmp(byte_ptr(r8, Layout::Indexed), 0);
        A.je(Cold());
        A.mov(r9, reinterpret_cast<uintptr_t>(&FunctionRuntime::Method::ArrayReceiver));
        A.bind(HasShape);
        // First entry is the most recently inserted receiver. The VM probes
        // the remaining polymorphic entries on a miss.
        A.mov(r11, reinterpret_cast<uintptr_t>(&Cache[Pc].Entries.front()));
        A.cmp(r9, qword_ptr(r11, offsetof(FunctionRuntime::MethodEntry, Receiver)));
        A.jne(Cold());
        if (I.A + 1u != I.BC.B) {
            A.mov(rax, Slot(I.BC.B));
            A.mov(Slot(I.A + 1), rax);
        }
        A.mov(rax, qword_ptr(r11, offsetof(FunctionRuntime::MethodEntry, Target)));
        A.mov(Slot(I.A), rax);
    }

    void CheckType(const Instruction& I) {
        auto& Cache = Function.ShapeCache;
        if (Cache.empty()) Cache.resize(Entries.size());
        auto Mask = PrimitiveTypeMask(Function.Constants[I.Bx].AsString());
        if (Mask == UINT8_MAX) {
            A.mov(rax, Slot(I.A));
            Checked(rax);
        } else if (Mask == TypeBit(ValueType::Number)) Number(I.A, xmm0);
        else if (Mask == 0) {
            Receiver(I.A);
            A.mov(r11, reinterpret_cast<uintptr_t>(&Cache[Pc].Shape));
            A.mov(rax, qword_ptr(r11));
            A.test(rax, rax);
            A.jz(Cold());
            A.cmp(rax, qword_ptr(r8, Layout::Shape));
            A.jne(Cold());
        } else A.jmp(Cold());
    }

    void GlobalCell() {
        auto& Cache = Function.GlobalCache;
        if (Cache.empty()) Cache.resize(Entries.size());
        A.mov(r11, reinterpret_cast<uintptr_t>(&Cache[Pc]));
        A.mov(r9, qword_ptr(r11));
        A.test(r9, r9);
        A.jz(Cold());
    }
    void Global(const Instruction& I) {
        GlobalCell();
        if (I.Code == Op::SetGlobal) {
            // Native namespaces may have to (re)bind imported classes/enums.
            A.mov(r10, VmValue::NativeTag);
            A.cmp(Slot(I.A), r10);
            A.jae(Cold());
        }
        AccessSlot(qword_ptr(r9), I.A, I.Code == Op::SetGlobal);
    }

    // RAX is the boxed callable, R9 is the effective arity.
    void GuardLeafTarget() {
        // A full VM stack must take its normal tail-transfer or overflow path.
        A.cmp(qword_ptr(X64::State, offsetof(Activation, FrameDepth)), FrameStack::Limit);
        A.jae(Cold());
        // Reading through the current callable guards identity even after rebinding.
        A.mov(r10, rax);
        A.shr(r10, 48);
        A.cmp(r10d, VmValue::NativeTag >> 48);
        A.jne(Cold());
        A.mov(r10, VmValue::Payload);
        A.and_(rax, r10);
        A.mov(rax, qword_ptr(rax, offsetof(VmNativeBox, Script)));
        A.test(rax, rax);
        A.jz(Cold());
        A.cmp(r9, qword_ptr(rax, offsetof(FunctionRuntime, SimpleArity)));
        A.jne(Cold());
        A.mov(r11, qword_ptr(rax, offsetof(FunctionRuntime, LeafEntry)));
        A.test(r11, r11);
        A.jz(Cold());
    }

    void LeafCall(const Instruction& I, bool Resolved = false) {
        const bool Method = I.Code == Op::CallMethod, Global = I.Code == Op::CallGlobal;
        const unsigned Base = Global ? I.A : I.BC.B;
        if (I.BC.C > Codegen::LeafRegisterLimit || (!Function.Initialized && Function.RegisterCount - Base > 64)) {
            if (Resolved) A.bind(Entries[Pc]);
            A.jmp(Cold());
            return;
        }
        auto GuardTarget = A.new_label();
        if (Resolved) {
            A.xor_(r8d, r8d);
            A.mov(r9d, I.BC.C + 1);
            A.jmp(GuardTarget);
            // An independent resume may carry a callable field from a cold lookup.
            A.bind(Entries[Pc]);
        }
        if (Global) {
            GlobalCell();
            A.mov(rax, qword_ptr(r9));
        } else A.mov(rax, Slot(Base));
        A.mov(r9d, I.BC.C + unsigned(Method));

        // Keep explicit arguments at fixed offsets. A method prepends self,
        // whereas a callable field starts its private window one word later.
        constexpr int Window = X64::ShadowSpace;
        if (Method) {
            A.mov(r10, VmValue::NullTag);
            A.cmp(rax, r10);
            A.cmove(rax, Slot(Base + 1));
            A.sete(r8b);
            A.movzx(r8d, r8b);
            A.sub(r9d, r8d);
        }
        A.bind(GuardTarget);
        GuardLeafTarget();

        constexpr int Saved = Window + (Codegen::LeafRegisterLimit + 1) * sizeof(VmValue);
        constexpr int FrameSize = Saved + 16; // entry RSP is 8 mod 16
        static_assert(FrameSize % 16 == 8);
        A.sub(rsp, FrameSize);
        A.mov(qword_ptr(rsp, Saved), Registers);
        A.mov(qword_ptr(rsp, Saved + 8), X64::State);
        if (Method) {
            A.mov(rax, Slot(Base + 1));
            A.mov(qword_ptr(rsp, Window), rax);
        }
        const unsigned First = Base + unsigned(!Global) + unsigned(Method);
        for (unsigned N = 0; N < I.BC.C; ++N) {
            A.mov(rax, Slot(First + N));
            A.mov(qword_ptr(rsp, Window + 8 * (N + unsigned(Method))), rax);
        }
        if (Method) A.lea(Registers, ptr(rsp, r8, 3, Window));
        else A.lea(Registers, ptr(rsp, Window));
        // No helper, allocation or poll can observe the private window. A cold
        // callee exit discards it and replays the original call with its roots.
        A.call(r11);
        A.mov(Registers, qword_ptr(rsp, Saved));
        A.mov(X64::State, qword_ptr(rsp, Saved + 8));
        A.add(rsp, FrameSize);
        A.test(eax, eax);
        A.jns(Cold());
        if (!Function.Initialized) {
            A.mov(rax, VmValue::NullTag);
            for (unsigned N = Base; N < Function.RegisterCount; ++N) A.mov(Slot(N), rax);
        }
        if (!(I.Flags & Instruction::Discard)) {
            A.mov(rax, qword_ptr(X64::State, offsetof(Activation, Result)));
            A.mov(Slot(I.A), rax);
        }
    }

    void Compare(const Instruction& I, bool Branch) {
        const bool Equal = I.Code == Op::Equal || I.Code == Op::NotEqual ||
            I.Code == Op::BranchEqual || I.Code == Op::BranchNotEqual;
        Number(Branch ? I.A : I.BC.B, xmm0);
        if (I.Code == Op::BranchLessConst) Double(Function.Constants[I.BC.B].NumericValue(), xmm1);
        else Number(Branch ? I.BC.B : I.BC.C, xmm1);
        A.ucomisd(xmm1, xmm0);
        if (Equal) {
            A.sete(al);
            A.setnp(r9b);
            A.and_(al, r9b);
            if (I.Code == Op::NotEqual || I.Code == Op::BranchNotEqual) A.xor_(al, 1);
        } else if (I.Code == Op::LessEqual) A.setae(al);
        else A.seta(al);
        if (Branch) {
            A.test(al, al);
            if (I.Flags & Instruction::Invert) A.jz(Target());
            else A.jnz(Target());
        } else {
            A.movzx(eax, al);
            A.mov(r10, VmValue::BoolTag);
            A.or_(rax, r10);
            A.mov(Slot(I.A), rax);
        }
    }

    void Arithmetic(const Instruction& I) {
        Number(I.BC.B, xmm0);
        if (Info.Sites[Pc].ConstantOperand) Double(Function.Constants[I.BC.C].NumericValue(), xmm1);
        else Number(I.BC.C, xmm1);
        switch (I.Code) {
        case Op::Add: case Op::AddConst: A.addsd(xmm0, xmm1); break;
        case Op::Sub: case Op::SubConst: A.subsd(xmm0, xmm1); break;
        case Op::Mul: case Op::MulConst: A.mulsd(xmm0, xmm1); break;
        default:
            A.xorpd(xmm2, xmm2);
            A.ucomisd(xmm1, xmm2);
            A.je(Cold());
            A.divsd(xmm0, xmm1);
        }
        StoreNumber(I.A);
    }
    void IncrementBranch(const Instruction& I) {
        Number(I.A, xmm0);
        if (!Active) {
            A.ucomisd(xmm0, xmm0);
            A.jp(Cold());
        }
        Double(1, xmm1);
        Double(Function.Constants[I.BC.B].NumericValue(), xmm2);
        // A self-backedge has no intervening observer or bytecode operation.
        // Keep the induction variable in XMM0 until fallthrough or a GC poll.
        if (Info.Sites[Pc].Target == Pc) {
            auto Loop = A.new_label(), Done = A.new_label();
            A.mov(r11, reinterpret_cast<uintptr_t>(CollectionPending));
            A.bind(Loop);
            A.addsd(xmm0, xmm1);
            A.ucomisd(xmm2, xmm0);
            A.jbe(Done);
            A.cmp(byte_ptr(r11), 0);
            A.je(Loop);
            WriteDouble(I.A, xmm0);
            A.jmp(Cold());
            A.bind(Done);
            WriteDouble(I.A, xmm0);
        } else {
            A.addsd(xmm0, xmm1);
            WriteDouble(I.A, xmm0);
            A.ucomisd(xmm2, xmm0);
            A.ja(Target());
        }
    }

    void EmitInstruction(const Instruction& I) {
        switch (I.Code) {
        case Op::Move:
            if (Active) {
                Number(I.BC.B, xmm0);
                WriteDouble(I.A, xmm0);
                break;
            }
            A.mov(rax, Slot(I.BC.B));
            Checked(rax);
            A.mov(Slot(I.A), rax);
            break;
        case Op::LoadNull: case Op::LoadConst: case Op::LoadBool: {
            auto Value = I.Code == Op::LoadConst ? Function.Constants[I.Bx] :
                I.Code == Op::LoadBool ? VmValue::FromBool(I.BC.B != 0) : VmValue::Null();
            A.mov(rax, Value.Bits);
            A.mov(Slot(I.A), rax);
            break;
        }
        case Op::Clear:
            if (I.BC.B - I.A >= Codegen::LeafRegisterLimit) { A.jmp(Cold()); break; }
            A.mov(rax, VmValue::NullTag);
            for (unsigned N = I.A; N <= I.BC.B; ++N) A.mov(Slot(N), rax);
            break;
        case Op::Add: case Op::Sub: case Op::Mul: case Op::Div:
        case Op::AddConst: case Op::SubConst: case Op::MulConst:
            Arithmetic(I);
            break;
        case Op::Negate:
            Number(I.BC.B, xmm0);
            A.ucomisd(xmm0, xmm0);
            A.jp(Cold());
            A.btc(rax, 63);
            A.mov(Slot(I.A), rax);
            break;
        case Op::Equal: case Op::NotEqual: case Op::Less: case Op::LessEqual:
            Compare(I, false);
            break;
        case Op::BranchLess: case Op::BranchLessConst: case Op::BranchEqual: case Op::BranchNotEqual:
            Compare(I, true);
            break;
        case Op::IncrementBranchLessConst: IncrementBranch(I); break;
        case Op::Jump: A.jmp(Target()); break;
        case Op::JumpIfTrue: case Op::JumpIfFalse:
            A.mov(rax, Slot(I.A));
            A.mov(r10, VmValue::BoolTag);
            A.xor_(rax, r10);
            A.cmp(rax, 1);
            A.ja(Cold());
            if (I.Code == Op::JumpIfTrue) A.je(Target());
            else A.jne(Target());
            break;
        case Op::MinAssign: {
            Number(I.A, xmm0);
            Number(I.BC.B, xmm1);
            auto Skip = A.new_label();
            A.ucomisd(xmm0, xmm1);
            A.jbe(Skip);
            A.movq(Slot(I.A), xmm1);
            A.bind(Skip);
            break;
        }
        case Op::Return: case Op::ReturnNull:
            if (I.Code == Op::Return) {
                A.mov(rax, Slot(I.A));
                Checked(rax);
            } else A.mov(rax, VmValue::NullTag);
            A.mov(qword_ptr(X64::State, offsetof(Activation, Result)), rax);
            A.mov(eax, Pc | NativeReturn);
            A.ret();
            break;
        case Op::ResolveMethod:
            ResolveMethod(I);
            if (Pc + 1 < Entries.size() && !Info.Sites[Pc + 1].Leader &&
                Function.Code[Pc + 1].Code == Op::CallMethod && Function.Code[Pc + 1].BC.B == I.A) {
                // The method IC hit left a non-null callable in RAX. Its pair
                // is already materialized, so a miss resumes at the call PC.
                ++Pc;
                LeafCall(Function.Code[Pc], true);
            }
            break;
        case Op::Call: case Op::CallGlobal: case Op::CallMethod: LeafCall(I); break;
        case Op::CheckType: CheckType(I); break;
        case Op::GetField: case Op::SetField: Field(I); break;
        case Op::GetGlobal: case Op::SetGlobal: Global(I); break;
        case Op::GetIndex: case Op::GetIndexOffset: case Op::SetIndex: Index(I); break;
        default: A.jmp(Cold()); break;
        }
    }
};

struct X64Function final : NativeFunction {
    explicit X64Function(JitRuntime& Runtime) : Runtime(Runtime) {}
    ~X64Function() override { if (Base) Runtime.release(Base); }
    JitRuntime& Runtime;
    uint8_t* Base = nullptr;
};

class X64Backend final : public Backend {
public:
    std::unique_ptr<NativeFunction> Compile(const FunctionRuntime& Function, const bool* CollectionPending, size_t Budget) override {
        CodeHolder Code;
        if (Code.init(Runtime.environment()) != Error::kOk) return {};
        EmitErrors Errors;
        Code.set_error_handler(&Errors);
        Emitter Generate(Code, Function, CollectionPending);
        Generate.Emit();
        if (Errors.Failed || Code.code_size() > Budget) return {};
        auto Result = std::make_unique<X64Function>(Runtime);
        Result->Entries.reserve(Generate.Entries.size());
        if (Runtime.add(&Result->Base, &Code) != Error::kOk) return {};
        if (Generate.Leaf.is_valid())
            Result->Leaf = reinterpret_cast<NativeEntry>(Result->Base + Code.label_offset_from_base(Generate.Leaf));
        Result->Bytes = Code.code_size();
        for (auto Entry : Generate.Entries)
            Result->Entries.push_back(reinterpret_cast<NativeEntry>(Result->Base + Code.label_offset_from_base(Entry)));
        return Result;
    }
private:
    static constexpr JitAllocator::CreateParams Allocation{JitAllocatorOptions::kUseDualMapping};
    JitRuntime Runtime{&Allocation};
};
}

std::unique_ptr<Backend> CreateX64Backend() { return std::make_unique<X64Backend>(); }
}
