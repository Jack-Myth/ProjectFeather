// 将经过字节码验证（VerifiedFunction）的函数降级为初始 SSA FunctionIR，
// 并结合静态/动态 IrProfile 生成守卫快速路径、OSR 恢复入口、异常处理边及调用约定查询辅助函数。
#include "../ForeignAbi.hpp"
#include "../TypeParameters.hpp"
#include "IrInternal.h"
#include "BoxedType.hpp"
#include "../Bytecode/Instruction.h"
#include "../Value/StringMembers.h"
#include <algorithm>
#include <bit>

namespace Feather::Codegen
{
namespace
{
using namespace Bytecode;
using K = IrOp;

Fact At(const RegisterState& S, unsigned R)
{
    auto I = S.upper_bound(R);
    return I == S.begin() ? Fact{} : std::prev(I)->second.TypeOnly();
}

Fact At(const RegisterSnapshot& S, unsigned R)
{
    auto I = std::ranges::upper_bound(S, R, {}, &RegisterSnapshot::value_type::first);
    return I == S.begin() ? Fact{} : std::prev(I)->second.TypeOnly();
}

// 字节码到 SSA IR 的核心构建器，按基本块线性翻译指令并维护寄存器 SSA 映射与 FrameState 快照。
struct Builder
{
    FunctionIR IR;
    const FunctionPrototype& F;
    const VerifiedFunction& Verified;
    const IrProfile& Profile;
    bool DeoptFree = false;
    std::vector<BlockId> Blocks, Landings;
    std::vector<ValueId> Regs;
    BlockId Block = 0;
    unsigned Pc = 0;
    StateId Before = NoId;
    const RegisterSnapshot* Facts = nullptr;
    const RegisterSnapshot* After = nullptr;
    ValueId Null, Absent;
    const IrSite* Site = nullptr;
    std::optional<unsigned> Handler;
    std::map<std::string_view, unsigned> Names;
    std::set<std::pair<ValueId, unsigned>> InitialFields;

    const Instruction& I() const
    {
        return F.Code[Pc];
    }

    // 创建并向当前块发射一条 IR 节点，自动填充副作用、内存分区、BeforeOp 快照与异常着陆边。
    ValueId Emit(K Op, Repr Type, std::vector<ValueId> Inputs = {}, uint64_t Key = 0, Fact Result = {Kind::Dynamic},
                 bool Guarded = false)
    {
        auto Id = static_cast<ValueId>(IR.Nodes.size());
        IrNode N{Op, Type, IR.Function, Pc, std::move(Inputs), Key, Result};
        N.Guarded = Guarded;
        if (Guarded)
            N.Binding = Site->Identity;
        N.Effects = RequiredEffects(N, I());
        if (Handler && DeoptFree && (N.Effects & MayDeopt))
            N.Effects |= MayThrow;
        N.Memory = AddressOf(Op);
        if ((N.Effects & (MayThrow | MayGC | MayDeopt | MayCall)) && !(Op == K::CallScalar && !(N.Effects & MayDeopt)))
            N.State = Snapshot();
        IR.Nodes.push_back(std::move(N));
        IR.Blocks[Block].Code.push_back(Id);
        if (Handler && (IR.Nodes[Id].Effects & MayThrow))
            Unwind(Id);
        return Id;
    }

    StateId Save(Phase Stage, unsigned Resume, const auto& Types)
    {
        FrameState S{IR.Function, Resume, Stage};
        auto Next = Types.begin();
        Kind Tag = Kind::Uninit;
        for (unsigned R = 0; R < Regs.size(); ++R)
        {
            bool Home = Verified.AddressTaken.contains(R);
            if (!Home && (Regs[R] == Absent || !Verified.Live(Resume, R)))
                continue;
            S.Slots.push_back({R, Home ? NoId : Regs[R], Home});
            while (Next != Types.end() && Next->first <= R)
                Tag = (Next++)->second.Tag;
            if (Tag == Kind::Ref)
                S.Byrefs.push_back(R);
        }
        auto Id = static_cast<StateId>(IR.States.size());
        IR.States.push_back(std::move(S));
        return Id;
    }

    StateId Snapshot()
    {
        if (Before == NoId)
            Before = Save(Phase::BeforeOp, Pc, *Facts);
        return Before;
    }

    void Unwind(ValueId SiteId)
    {
        auto H = *Handler;
        if (Landings[H] == NoId)
        {
            Landings[H] = static_cast<BlockId>(IR.Blocks.size());
            IR.Blocks.emplace_back();
        }
        // VM 的 catch 协议会消费失败的调用窗口、清空其后的临时槽，并在着陆时将异常值装入 CatchLocal。
        auto S = IR.States[Snapshot()];
        S.Stage = Phase::Unwind;
        const auto& Region = F.Handlers[H];
        S.CatchPc = Region.CatchPc;
        S.CatchRegister = Region.CatchLocal;
        unsigned Live = F.LocalCount + Region.LiveTemporaries;
        const auto& D = Describe(I().Code);
        if (D.A == Role::Window || D.B == Role::Window)
            Live = std::min<unsigned>(Live, D.A == Role::Window ? I().A : I().BC.B);
        std::erase_if(S.Slots, [&](auto& Slot) { return Slot.Register >= Live || Slot.Register == Region.CatchLocal; });
        std::erase_if(S.Byrefs, [&](auto R) { return R >= Live || R == Region.CatchLocal; });
        auto Id = static_cast<StateId>(IR.States.size());
        IR.States.push_back(std::move(S));
        IR.Blocks[Block].Exceptions.push_back({SiteId, Landings[H], Id});
    }

    ValueId Read(unsigned R)
    {
        return Verified.AddressTaken.contains(R) ? Emit(K::HomeLoad, Repr::Boxed, {}, R, At(*Facts, R)) : Regs.at(R);
    }

    void Write(unsigned R, ValueId V)
    {
        Regs[R] = V;
        if (Verified.AddressTaken.contains(R))
            Emit(K::HomeStore, Repr::Void, {V}, R);
    }

    ValueId Box(ValueId V)
    {
        auto T = IR.Nodes[V].Type;
        if (T == Repr::Boxed)
            return V;
        auto Id = Emit(K::Box, Repr::Boxed, {V}, static_cast<unsigned>(T), IR.Nodes[V].Fact);
        IR.Nodes[Id].CanonicalNaN = T == Repr::F64;
        return Id;
    }

    ValueId Number(ValueId V, Fact Proof)
    {
        if (Proof.Tag == Kind::Byte)
        {
            auto Byte = Emit(K::Unbox, Repr::I64, {V}, 0, {Kind::Byte});
            return Emit(K::ByteToF64, Repr::F64, {Byte}, 0, {Kind::Number});
        }
        if (Proof.Tag != Kind::Number)
            V = Emit(K::GuardNumber, Repr::Boxed, {V}, 0, {Kind::Number});
        return Emit(K::Unbox, Repr::F64, {V}, 0, {Kind::Number});
    }

    ValueId StorageInput(ValueId V, StorageKind Layout)
    {
        auto R = StorageRepr(Layout);
        auto Tag = IR.Nodes[V].Fact.Tag;
        if ((R == Repr::F64 && Tag == Kind::Number) || (R == Repr::Bool && Tag == Kind::Bool) ||
            (R == Repr::I64 && Tag == Kind::Byte))
            return Emit(K::Unbox, R, {V}, 0, IR.Nodes[V].Fact);
        return V;
    }

    ValueId Literal(unsigned Index)
    {
        const auto& C = IR.Owner->Constants[Index];
        if (C.Type == Constant::Kind::Number)
            return Box(Emit(K::Constant, Repr::F64, {}, std::bit_cast<uint64_t>(C.Numeric), {Kind::Number}));
        if (C.Type == Constant::Kind::Byte)
            return Box(Emit(K::Constant, Repr::I64, {}, C.ByteValue, {Kind::Byte}));
        return Emit(K::Constant, Repr::Boxed, {}, Index, At(*After, I().A));
    }

    ValueId Numeric(Op Operation, ValueId L, ValueId R)
    {
        if (Operation >= Op::BitAnd && Operation <= Op::ShiftRight)
        {
            auto Left = Emit(K::ToIntegerBits, Repr::I64, {L});
            auto Right = Emit(K::ToIntegerBits, Repr::I64, {R});
            auto Result = Emit(K::I64Bin, Repr::I64, {Left, Right}, unsigned(Operation));
            return Emit(K::I64ToF64, Repr::F64, {Result}, 0, {Kind::Number});
        }
        bool Cmp = IsNumericCompare(Operation);
        return Emit(Cmp ? K::F64Cmp : K::F64Bin, Cmp ? Repr::Bool : Repr::F64, {L, R}, static_cast<unsigned>(Operation),
                    {Cmp ? Kind::Bool : Kind::Number});
    }

    ValueId Generic(std::vector<ValueId> Args, Repr Type = Repr::Boxed)
    {
        return Emit(K::RuntimeOp, Type, std::move(Args), static_cast<unsigned>(I().Code), At(*After, I().A));
    }

    // 翻译各类函数/方法调用：必要时发射 GuardCallable，清空被消费调用窗口并记录调用前/提交后状态。
    void Call()
    {
        const auto& Inst = I();
        auto O = Inst.Code;
        auto W = std::ranges::lower_bound(Verified.Calls, Pc, {}, &CallWindow::Pc);
        std::vector<ValueId> Args;
        if (O == Op::CallGlobal)
            Args.push_back(Emit(K::LoadGlobal, Repr::Boxed, {}, Inst.BC.B));
        for (unsigned R = W->Base; R < W->End; ++R)
            Args.push_back(Read(R));
        bool Direct = O == Op::CallDirect;
        bool Guarded = !(DeoptFree && (Inst.Flags & Instruction::Tail)) && Site && Site->Tag == IrSite::Kind::Callable &&
                       (O == Op::CallVirtual || O == Op::CallMethod || O == Op::Call);
        if (Guarded)
        {
            auto Check = Emit(K::GuardCallable, Repr::Void, Args, Site->Identity);
            IR.Nodes[Check].Target = Site->Target;
        }
        auto Id = Emit(Direct || Guarded      ? K::CallDirect
                       : O == Op::CallVirtual ? K::CallVirtual
                                              : K::CallDynamic,
                       Repr::Boxed, std::move(Args), Inst.BC.B, At(*After, Inst.A), Guarded);
        IR.Nodes[Id].Target = Direct ? Inst.BC.B : Guarded ? Site->Target : NoId;
        // 目标守卫支配所有正常返回路径（含慢路径入口）；绝不仅凭声明的基类方法推断返回值类型。
        if (Guarded && !(Inst.Flags & Instruction::Discard))
        {
            const auto& Target = BodyOf(IR, Site->Target);
            if (Target.ProvenResult)
            {
                auto Type = IR.Owner->Types[*Target.DeclaredType].Children.back();
                if (IsLocalContract(*IR.Owner, Type))
                    IR.Nodes[Id].Fact = Contract(*IR.Owner, Type);
            }
        }
        auto& S = IR.States[IR.Nodes[Id].State];
        S.ReturnDest = Inst.A;
        S.Discard = Inst.Flags & Instruction::Discard;
        std::fill(Regs.begin() + W->Base, Regs.end(), Absent);
        if (!S.Discard)
            Write(Inst.A, Id);
        IR.Nodes[Id].Committed = Save(Phase::AfterCommit, Pc + 1, *After);
        if (!(Inst.Flags & Instruction::Discard) && Verified.AddressTaken.contains(Inst.A))
        {
            // 即使 HomeStore 尚未把结果写回取地址目标，逻辑上的函数返回已经提交。
            auto& Slots = IR.States[IR.Nodes[Id].Committed].Slots;
            *std::ranges::find(Slots, Inst.A, &FrameSlot::Register) = {Inst.A, Id, false};
        }
    }

    void Lower()
    {
        const auto Inst = I();
        const auto O = Inst.Code;
        const unsigned A = Inst.A, B = Inst.BC.B, C = Inst.BC.C;
        const auto Out = At(*After, A);
        auto Num = [&](unsigned R)
        {
            return Number(Read(R), At(*Facts, R));
        };
        auto NumConst = [&](unsigned Index)
        {
            auto V = Literal(Index);
            return Number(V, IR.Nodes[V].Fact);
        };
        auto ProvenNumeric = [](Kind K) { return K == Kind::Number || K == Kind::Byte; };
        auto ProvenNumericReg = [&](unsigned Reg)
        {
            if (ProvenNumeric(At(*Facts, Reg).Tag))
                return true;
            auto Val = Regs[Reg];
            return Val != Absent && ProvenNumeric(IR.Nodes[Val].Fact.Tag);
        };
        if (O == Op::Add &&
            ((At(*Facts, B).Tag == Kind::String && At(*Facts, C).Tag == Kind::String) ||
             (!DeoptFree && (At(*Facts, B).Tag == Kind::String || At(*Facts, C).Tag == Kind::String))))
        {
            auto String = [&](unsigned Reg)
            {
                return Emit(K::GuardString, Repr::Boxed, {Read(Reg)}, 0, {Kind::String});
            };
            Write(A, Emit(K::TryConcat, Repr::Boxed, {String(B), String(C)}, 0, Out));
            return;
        }
        if (DeoptFree && O == Op::Add && (At(*Facts, B).Tag == Kind::String || At(*Facts, C).Tag == Kind::String))
        {
            Write(A, Generic({Read(B), Read(C)}));
            return;
        }
        if (IsNumericBinary(O) || (IsNumericCompare(O) && Site && Site->Tag == IrSite::Kind::Number) ||
            O == Op::NumBin || O == Op::NumCmp || O == Op::AddConst || O == Op::SubConst || O == Op::MulConst)
        {
            const bool GuaranteedNumeric =
                (O == Op::NumBin || O == Op::NumCmp) ||
                (ProvenNumericReg(B) && (Describe(O).C == Role::Numeric || ProvenNumericReg(C)));
            if (DeoptFree && !GuaranteedNumeric)
            {
                Write(A, Generic({Read(B), Describe(O).C == Role::Numeric ? Literal(C) : Read(C)}));
                return;
            }
            // 动态数值特化遇到 byte、string 或重载操作数时在指令前去优化，交由解释器执行一次。
            auto L = Num(B);
            auto R = Describe(O).C == Role::Numeric ? NumConst(C) : Num(C);
            auto Operation = O == Op::NumBin || O == Op::NumCmp ? static_cast<Op>(Inst.Flags)
                             : O == Op::AddConst                ? Op::Add
                             : O == Op::SubConst                ? Op::Sub
                             : O == Op::MulConst                ? Op::Mul
                                                                : O;
            Write(A, Box(Numeric(Operation, L, R)));
            return;
        }
        switch (O)
        {
        case Op::ConcatStrings:
        {
            std::vector<ValueId> Parts;
            for (unsigned J = 0; J < C; ++J)
                Parts.push_back(Read(B + J));
            Write(A, Emit(K::ConcatStrings, Repr::Boxed, std::move(Parts), 0, Out));
            break;
        }
        case Op::IsType:
        {
            std::vector<ValueId> Inputs{Read(A)};
            if (!IR.Owner->IsClosedType(static_cast<TypeId>(Inst.Bx)) && F.ParameterCount)
                Inputs.push_back(Read(0));
            Write(A, Box(Emit(K::IsType, Repr::Bool, std::move(Inputs), Inst.Bx, {Kind::Bool})));
            break;
        }
        case Op::Move:
        {
            auto V = Read(B);
            if ((At(*Facts, B).Tag == Kind::Dynamic || At(*Facts, B).Tag == Kind::Uninit) &&
                !Bytecode::PlainValue(IR.Nodes[V].Fact.Tag))
                V = Emit(K::CheckValue, Repr::Boxed, {V}, 0, Out);
            Write(A, V);
            break;
        }
        case Op::GetGlobal:
            Write(A, Emit(K::LoadGlobal, Repr::Boxed, {}, Inst.Bx, Out));
            break;
        case Op::LoadConst:
            Write(A, Literal(Inst.Bx));
            break;
        case Op::LoadBool:
            Write(A, Box(Emit(K::Constant, Repr::Bool, {}, B, {Kind::Bool})));
            break;
        case Op::LoadNull:
            Write(A, Null);
            break;
        case Op::NumNeg:
            Write(A, Box(Emit(K::F64Neg, Repr::F64, {Num(B)}, 0, {Kind::Number})));
            break;
        case Op::Negate:
            if (DeoptFree && !ProvenNumericReg(B))
                Write(A, Generic({Read(B)}));
            else
                Write(A, Box(Emit(K::F64Neg, Repr::F64, {Num(B)}, 0, {Kind::Number})));
            break;
        case Op::ByteToNum:
            Write(A, Box(Num(B)));
            break;
        case Op::CheckType:
        case Op::Cast:
        {
            std::vector<ValueId> Inputs{Read(A)};
            // 除非物理帧携带显式的工厂/闭包类型环境，否则方法的 0 号槽（receiver）提供泛型类型替换。
            if (!IR.Owner->IsClosedType(static_cast<TypeId>(Inst.Bx)) && F.ParameterCount)
                Inputs.push_back(Read(0));
            Write(A, Emit(K::GuardType, Repr::Boxed, std::move(Inputs), Inst.Bx, Out));
            break;
        }
        case Op::CheckNonNull:
            Write(A, Emit(K::GuardNonNull, Repr::Boxed, {Read(A)}, 0, Out));
            break;
        case Op::LoadSlot:
        case Op::StoreSlot:
        case Op::GetField:
        case Op::SetField:
        {
            bool Fixed = O == Op::LoadSlot || O == Op::StoreSlot;
            bool Load = O == Op::LoadSlot || O == Op::GetField;
            bool Fast = !Fixed && Site && Site->Tag == IrSite::Kind::Field;
            auto Self = Read(B);
            if (Fixed && (Inst.Flags & Instruction::CheckReceiver))
            {
                auto Proof = At(*Facts, B);
                Proof.Tag = Kind::NonNullClass;
                Self = Emit(K::GuardNonNull, Repr::Boxed, {Self}, 0, Proof);
                Write(B, Self);
            }
            // 对新建开放对象的首次字段写入会触发 Shape 转换，覆写守卫只能匹配转换后的布局。
            if (O == Op::SetField && IR.Nodes[Self].Op == K::RuntimeOp &&
                IR.Nodes[Self].Key == unsigned(Op::NewObject) && InitialFields.emplace(Self, C).second)
            {
                auto Stored = Generic({Read(A), Self});
                if (!(Inst.Flags & Instruction::Discard))
                    Write(A, Stored);
                break;
            }
            if (Fast)
                Self = Emit(K::GuardShape, Repr::Boxed, {Self}, Site->Identity);
            auto Key = Fixed ? IR.Owner->FieldSlot(C) : Names.at(IR.Owner->Constants[C].Text);
            std::vector<ValueId> Access{Self};
            auto Layout = Fixed ? IR.Owner->FieldStorage(C).Kind : StorageKind::Boxed;
            if (Load)
            {
                Write(A, Box(Emit(Fixed ? K::LoadSlot : K::LoadDynField, StorageRepr(Layout), std::move(Access), Key,
                                  Out, Fast)));
            }
            else
            {
                auto V = Read(A);
                bool PreBarrier = Fixed && !(Inst.Flags & Instruction::Proven);
                if (PreBarrier || Fast)
                    Emit(K::CheckStore, Repr::Void, {Self, V}, Key, {}, Fast);
                if (PreBarrier && StorageRepr(Layout) == Repr::Boxed)
                    Emit(K::WriteBarrier, Repr::Void, {Self, V});
                Access.push_back(StorageInput(V, Layout));
                auto Store = Emit(Fixed ? K::StoreSlot : K::StoreDynField, Fixed ? Repr::Void : Repr::Boxed,
                                  std::move(Access), Key, {}, Fast);
                if ((Fixed || Fast) && !PreBarrier && StorageRepr(Layout) == Repr::Boxed)
                    Emit(K::WriteBarrier, Repr::Void, {Self, V});
                if (!Fixed && !(Inst.Flags & Instruction::Discard))
                    Write(A, Store);
            }
            break;
        }
        case Op::NewArray:
        case Op::NewInstance:
        case Op::NewTypedInstance:
        {
            std::vector<ValueId> Inputs;
            if (O != Op::NewInstance && !IR.Owner->IsClosedType(static_cast<TypeId>(Inst.Bx)) && F.ParameterCount)
                Inputs.push_back(Read(0));
            Write(A,
                  Emit(O == Op::NewArray ? K::NewArray : K::NewInstance, Repr::Boxed, std::move(Inputs), Inst.Bx, Out));
            break;
        }
        case Op::ArrayAppend:
        {
            auto Self = Read(A), Value = Read(B);
            auto Layout = ArrayStorageFor(*IR.Owner, At(*Facts, A));
            if (Layout == ArrayLayout::Runtime || !(Inst.Flags & Instruction::Proven))
                Emit(K::CheckStore, Repr::Void, {Self, Value});
            Value = StorageInput(Value, Layout);
            auto Index = Emit(K::GuardAppendCapacity, Repr::I64, {Self});
            if (StorageRepr(Layout) == Repr::Boxed)
                Emit(K::WriteBarrier, Repr::Void, {Self, Value});
            auto Append = Emit(K::ArrayAppend, Repr::Void, {Self, Index, Value});
            IR.Nodes[Append].Elements = Layout;
            break;
        }
        case Op::IsBuiltinBuffer:
            Write(A, Generic({Read(B)}));
            break;
        case Op::CheckStringReceiver:
            Write(A, Emit(K::GuardString, Repr::Boxed, {Read(A)}, 0, {Kind::String}));
            break;
        case Op::LoadImport:
            Write(A, Emit(K::LoadImport, Repr::Boxed, {}, Inst.Bx, Out));
            break;
        case Op::ResolveNative:
        {
            auto Target = Emit(K::LoadExport, Repr::Boxed, {Read(B)});
            Write(A, Null);
            Write(A + 1, Target);
            break;
        }
        case Op::CallScalar:
        {
            std::vector<ValueId> Args;
            auto First = Read(A), Second = Read(A + 1);
            bool BoundImport = false;
            if (IR.Nodes[First].Op == K::Null && IR.Nodes[Second].Op == K::LoadExport)
            {
                const auto& ExportNode = IR.Nodes[Second];
                if (!ExportNode.Inputs.empty() && IR.Nodes[ExportNode.Inputs[0]].Op == K::LoadGlobal)
                {
                    const auto& GlobalNode = IR.Nodes[ExportNode.Inputs[0]];
                    const auto& Alias = IR.Owner->Constants[GlobalNode.Key].Text;
                    auto It = IR.Owner->Bindings.find(Alias);
                    if (It != IR.Owner->Bindings.end() && It->second.Kind == BindingKind::Import)
                    {
                        auto ResolveId = Emit(K::ResolveScalar, Repr::Ptr, {}, ExportNode.Pc);
                        IR.Nodes[ResolveId].Binding = GlobalNode.Key;
                        Args.push_back(ResolveId);
                        BoundImport = true;
                    }
                }
            }
            if (!BoundImport)
            {
                Args.push_back(First);
                Args.push_back(Second);
            }
            for (unsigned J = 0; J < C; ++J)
            {
                unsigned Reg = A + 2 + J;
                if (!NativeScalarAbi::IsBool(B, J + 1))
                {
                    Args.push_back(Num(Reg));
                }
                else
                {
                    auto V = Read(Reg);
                    if (IR.Nodes[V].Fact.Tag != Kind::Bool)
                        V = Emit(K::GuardBool, Repr::Boxed, {V}, 0, {Kind::Bool});
                    Args.push_back(Emit(K::Unbox, Repr::Bool, {V}, 0, {Kind::Bool}));
                }
            }
            bool Bool = NativeScalarAbi::IsBool(B, 0);
            auto Result = Emit(K::CallScalar, Bool ? Repr::Bool : Repr::F64, std::move(Args), B,
                               {Bool ? Kind::Bool : Kind::Number});
            std::fill(Regs.begin() + A, Regs.end(), Absent);
            if (!(Inst.Flags & Instruction::Discard))
                Write(A, Box(Result));
            break;
        }
        case Op::CallForeign:
        {
            std::vector<ValueId> Args;
            for (unsigned J = 0; J < C; ++J)
                Args.push_back(Read(A + 1 + J));
            const auto Types = Foreign::ParseSignature(IR.Owner->Constants[B].Text);
            Fact ResultFact{Kind::Dynamic};
            if (Types.Direct(Inst.Flags))
            {
                Args.push_back(Emit(K::ResolveForeign, Repr::Ptr, {}, B));
                // 标量 C 返回值直接内联装箱；指针、intptr 与 uint8 返回值需经宿主处理（可能产生 Feather 错误值）。
                auto T = Types.Result;
                if (Foreign::Floating(T) ||
                    (Foreign::Integral(T) && T != Foreign::Kind::Word && T != Foreign::Kind::U8))
                    ResultFact = {Kind::Number};
            }
            auto Result = Emit(K::CallForeign, Repr::Boxed, std::move(Args), B, ResultFact);
            Write(A, Result);
            if (Inst.Flags)
            {
                for (unsigned J = 0; J < C; ++J)
                    if (Types.Params[J].ByRef)
                        Write(A + 1 + J, Emit(K::Projection, Repr::Boxed, {Result}, A + 1 + J));
            }
            break;
        }
        case Op::CallArrayMethod:
        case Op::CallBufferMethod:
        case Op::CallStringMethod:
        {
            std::vector<ValueId> Args;
            for (unsigned J = 0; J <= Inst.Flags; ++J)
                Args.push_back(Read(B + J));
            auto* M = O == Op::CallStringMethod ? &StringMembers::Methods[C] : nullptr;
            if (M && (M->IsQuery() || M->Action == StringMembers::Op::Substring))
                Write(A,
                      Emit(M->IsQuery() ? K::StringQuery : K::StringSubstring, Repr::Boxed, std::move(Args), C, Out));
            else
                Write(A, Generic(std::move(Args)));
            break;
        }
        case Op::StringByteAt:
        case Op::ByteBufferGet:
        case Op::ByteBufferSet:
        case Op::StringLength:
        case Op::ByteBufferLength:
        {
            bool String = O == Op::StringLength || O == Op::StringByteAt;
            auto Self = String ? Read(B) : Emit(K::GuardBuffer, Repr::Boxed, {Read(B)});
            auto Len = Emit(String ? K::StringLength : K::BufferLength, Repr::I64, {Self});
            if (O == Op::StringLength || O == Op::ByteBufferLength)
            {
                Write(A, Box(Emit(K::I64ToF64, Repr::F64, {Len}, 0, {Kind::Number})));
                break;
            }
            auto Index = Emit(K::F64ToI64Checked, Repr::I64, {Num(C)});
            Emit(K::GuardBounds, Repr::Void, {Index, Len});
            if (O != Op::ByteBufferSet)
                Write(A, Box(Emit(String ? K::LoadStringByte : K::LoadBufferByte, Repr::I64, {Self, Index}, 0,
                                  {Kind::Byte})));
            else
            {
                auto Byte = Emit(K::F64ToI64Checked, Repr::I64, {Num(A)});
                auto Limit = Emit(K::Constant, Repr::I64, {}, 256);
                Emit(K::GuardBounds, Repr::Void, {Byte, Limit});
                Emit(K::StoreBufferByte, Repr::Void, {Self, Index, Byte});
            }
            break;
        }
        case Op::ArrayLength:
        {
            auto Len = Emit(K::LoadArrayLen, Repr::I64, {Read(B)});
            Write(A, Box(Emit(K::I64ToF64, Repr::F64, {Len}, 0, {Kind::Number})));
            break;
        }
        case Op::GetIndexOffset:
        case Op::GetIndex:
        case Op::SetIndex:
            if (O != Op::GetIndexOffset && At(*Facts, C).Tag == Kind::String)
            {
                auto Self = Read(B);
                auto Slot = Emit(K::LookupStringSlot, Repr::Ptr, {Self, Read(C)});
                if (O == Op::SetIndex)
                {
                    auto Value = Read(A);
                    Emit(K::StoreDictionaryValue, Repr::Void, {Slot, Value});
                    Emit(K::WriteBarrier, Repr::Void, {Self, Value});
                    if (!(Inst.Flags & Instruction::Discard))
                        Write(A, Value);
                }
                else
                {
                    Write(A, Emit(K::LoadDictionaryValue, Repr::Boxed, {Slot}, 0, Out));
                }
                break;
            }
            if (const auto ReceiverFact = At(*Facts, B);
                !Site || Site->Tag != IrSite::Kind::Array || ReceiverFact.Tag == Kind::Class ||
                ReceiverFact.Tag == Kind::NonNullClass ||
                ((ReceiverFact.Tag == Kind::Contract || ReceiverFact.Tag == Kind::NonNullContract) &&
                 IR.Owner->Types[ReceiverFact.Id].Kind == TypeKind::DeclRef &&
                 IsOpenObjectContract(*IR.Owner, IR.Owner->Types[ReceiverFact.Id].Name)))
            {
                auto Self = Read(B), Index = Read(C);
                if (O != Op::SetIndex)
                    Write(A, Generic({Self, Index}));
                else
                {
                    auto Result = Generic({Read(A), Self, Index});
                    if (!(Inst.Flags & Instruction::Discard))
                        Write(A, Result);
                }
                break;
            }
            [[fallthrough]];
        case Op::ArrayGet:
        case Op::ArraySet:
        {
            auto Self = Read(B);
            if (O == Op::GetIndex || O == Op::GetIndexOffset || O == Op::SetIndex)
                Self = Emit(K::GuardShape, Repr::Boxed, {Self}, Site->Identity);
            auto NumberIndex = Num(C);
            if (O == Op::GetIndexOffset)
            {
                double Offset = std::bit_cast<int8_t>(Inst.Flags);
                auto Delta = Emit(K::Constant, Repr::F64, {}, std::bit_cast<uint64_t>(Offset), {Kind::Number});
                NumberIndex = Numeric(Op::Add, NumberIndex, Delta);
            }
            auto Index = Emit(K::F64ToI64Checked, Repr::I64, {NumberIndex});
            auto Len = Emit(K::LoadArrayLen, Repr::I64, {Self});
            Emit(K::GuardBounds, Repr::Void, {Index, Len});
            auto Data = Emit(K::LoadArrayData, Repr::Ptr, {Self});
            auto Layout = (O == Op::ArrayGet || O == Op::ArraySet) ? ArrayStorageFor(*IR.Owner, At(*Facts, B))
                                                                   : ArrayLayout::Runtime;
            if (O != Op::ArraySet && O != Op::SetIndex)
            {
                auto Value = Emit(K::LoadArrayElem, StorageRepr(Layout), {Self, Data, Index}, 0, Out);
                IR.Nodes[Value].Elements = Layout;
                Write(A, Box(Value));
            }
            else
            {
                auto V = Read(A);
                if (Layout == ArrayLayout::Runtime || O != Op::ArraySet || !(Inst.Flags & Instruction::Proven))
                    Emit(K::CheckStore, Repr::Void, {Self, V});
                if (StorageRepr(Layout) == Repr::Boxed)
                    Emit(K::WriteBarrier, Repr::Void, {Self, V});
                auto Store = Emit(K::StoreArrayElem, Repr::Void, {Self, Data, Index, StorageInput(V, Layout)});
                IR.Nodes[Store].Elements = Layout;
                if (O == Op::SetIndex && !(Inst.Flags & Instruction::Discard))
                    Write(A, V);
            }
            break;
        }
        case Op::Call:
        case Op::CallMethod:
        case Op::CallGlobal:
        case Op::CallVirtual:
        case Op::CallDirect:
            Call();
            break;
        case Op::Return:
        case Op::ReturnNull:
        case Op::Throw:
        {
            auto V = O == Op::ReturnNull ? Null : Read(A);
            auto State = Snapshot();
            IR.Blocks[Block].End = {O == Op::Throw ? Exit::Throw : Exit::Return, V, State};
            if (Handler)
                Unwind(NoId);
            break;
        }
        case Op::Jump:
            break;
        case Op::MinAssign:
        {
            auto UnboxNumber = [&](unsigned R)
            {
                auto V = Read(R);
                if (At(*Facts, R).Tag != Kind::Number)
                    V = Emit(K::GuardNumber, Repr::Boxed, {V}, 0, {Kind::Number});
                return Emit(K::Unbox, Repr::F64, {V}, 0, {Kind::Number});
            };
            auto Best = UnboxNumber(A);
            auto Candidate = UnboxNumber(B);
            Write(A, Box(Emit(K::F64MinAssign, Repr::F64, {Best, Candidate}, 0, {Kind::Number})));
            break;
        }
        case Op::IncrementBranchLessConst:
        {
            auto One = Emit(K::Constant, Repr::F64, {}, std::bit_cast<uint64_t>(1.0), {Kind::Number});
            auto Next = Numeric(Op::Add, Num(A), One);
            Write(A, Box(Next));
            IR.Blocks[Block].End.Input = Numeric(Op::Less, Next, NumConst(B));
            break;
        }
        default:
        {
            const auto& D = Describe(O);
            std::vector<ValueId> Args;
            if (D.A == Role::Register || O == Op::MinAssign || O == Op::IsType || O == Op::Cast || O == Op::SetIndex ||
                O == Op::MakeCallback)
                Args.push_back(Read(A));
            if (D.B == Role::Register)
                Args.push_back(Read(B));
            if (D.C == Role::Register)
                Args.push_back(Read(C));
            if (O == Op::BindFactory && !IR.Owner->IsClosedType(static_cast<TypeId>(Inst.Bx)) && F.ParameterCount)
                Args.push_back(Read(0));
            if (O == Op::MakeClosure)
                for (unsigned R = 0; R < IR.Owner->Constants[B].Function->CaptureCount; ++R)
                    Args.push_back(Read(C + R));
            if (D.Control == Flow::Branch)
            {
                ValueId Test;
                if ((O == Op::JumpIfFalse || O == Op::JumpIfTrue) && IR.Nodes[Args.front()].Fact.Tag == Kind::Bool)
                {
                    Test = Emit(K::Unbox, Repr::Bool, {Args.front()}, 0, {Kind::Bool});
                }
                else if ((O == Op::BranchEqual || O == Op::BranchNotEqual) &&
                         IR.Nodes[Args[0]].Fact.Tag == Kind::Number && IR.Nodes[Args[1]].Fact.Tag == Kind::Number)
                {
                    auto L = Number(Args[0], {Kind::Number});
                    Test = Numeric(O == Op::BranchEqual ? Op::Equal : Op::NotEqual, L, Number(Args[1], {Kind::Number}));
                }
                else if ((O == Op::BranchLess || O == Op::BranchLessConst) &&
                         ((Site && Site->Tag == IrSite::Kind::Number) ||
                          (At(*Facts, A).Tag == Kind::Number &&
                           (O == Op::BranchLessConst || At(*Facts, B).Tag == Kind::Number))))
                {
                    auto L = Num(A);
                    Test = Numeric(Inst.Flags & Instruction::Inclusive ? Op::LessEqual : Op::Less, L,
                                   O == Op::BranchLessConst ? NumConst(B) : Num(B));
                    // 数值比较直接产出原生布尔谓词，反条件由出边顺序交换处理。
                }
                else
                {
                    Test = Generic(std::move(Args), Repr::Bool); // 运行时辅助函数已包含反转标志，直接返回是否跳转。
                }
                IR.Blocks[Block].End.Input = Test;
            }
            else
            {
                auto Result = Generic(std::move(Args));
                if ((D.A == Role::Destination && !(O == Op::SetIndex && (Inst.Flags & Instruction::Discard))) ||
                    D.A == Role::PairDestination || O == Op::BindFactory)
                    Write(A, Result);
                if (D.A == Role::PairDestination)
                    Write(A + 1, Emit(K::Projection, Repr::Boxed, {Result}, A + 1, At(*After, A + 1)));
            }
        }
        }
    }

    // 基本块参数为按寄存器号升序排列的活跃入口槽；普通边、OSR 入口与异常着陆均采用同一顺序。
    Edge Incoming(unsigned B, StateId State = NoId) const
    {
        Edge E{Blocks[B], {}, State};
        for (auto Id : IR.Blocks[E.To].Params)
            E.Args.push_back(Regs[IR.Nodes[Id].Key]);
        return E;
    }

    FunctionIR Run(bool ResumeBlocks)
    {
        for (unsigned C = 0; C < IR.Owner->Constants.size(); ++C)
        {
            auto& Item = IR.Owner->Constants[C];
            if (Item.Type == Constant::Kind::String)
                Names.try_emplace(Item.Text, C);
        }
        IR.Blocks.emplace_back(); // 入口序言块，同时隔离开字节码 PC 0 的回边。
        Blocks.resize(Verified.Blocks.size(), NoId);
        Landings.resize(F.Handlers.size(), NoId);
        for (unsigned B = 0; B < Blocks.size(); ++B)
            if (Verified.Blocks[B].Entry)
            {
                Blocks[B] = static_cast<BlockId>(IR.Blocks.size());
                IR.Blocks.emplace_back();
            }
        Null = Emit(K::Null, Repr::Boxed, {}, 0, {Kind::Null});
        Absent = Emit(K::Absent, Repr::Boxed);
        Regs.resize(F.MaxRegisters, Absent);
        for (unsigned R = 0; R < F.LocalCount; ++R)
            Regs[R] = R < F.ParameterCount + F.CaptureCount
                          ? Emit(K::Parameter, Repr::Boxed, {}, R, At(*Verified.Blocks[0].Entry, R))
                          : Null;
        for (unsigned B = 0; B < Blocks.size(); ++B)
        {
            if (Blocks[B] == NoId)
                continue;
            const auto& V = Verified.Blocks[B];
            auto& Params = IR.Blocks[Blocks[B]].Params;
            for (unsigned R = 0; R < Regs.size(); ++R)
            {
                if (!Verified.Live(V.Begin, R))
                    continue;
                Params.push_back(static_cast<ValueId>(IR.Nodes.size()));
                IR.Nodes.push_back({K::Phi, Repr::Boxed, IR.Function, V.Begin, {}, R, At(*V.Entry, R)});
            }
        }
        for (unsigned R = F.LocalCount; R < Verified.EntryClearEnd; ++R)
            Regs[R] = Null;
        IR.Blocks[0].End = {Exit::Jump, NoId, NoId, {Incoming(0)}};
        // VM 恢复执行（OSR）可能绕过前置块直接进入循环头或处理器；在值编号与 LICM 之前显式建模该前驱边。
        if (ResumeBlocks)
        {
            for (unsigned B = 1; B < Blocks.size(); ++B)
            {
                auto& V = Verified.Blocks[B];
                if (!V.Entry || !Verified.NativeEntries[V.Begin])
                    continue;
                Pc = V.Begin;
                auto Test = Emit(K::EntryAt, Repr::Bool, {}, Pc, {Kind::Bool});
                auto Next = static_cast<BlockId>(IR.Blocks.size());
                IR.Blocks.emplace_back();
                IR.Blocks.emplace_back();
                IR.Blocks[Block].End = {Exit::CondBranch, Test, NoId, {{Next, {}}, {Next + 1, {}}}};
                Block = Next + 1;
                auto Initial = Regs;
                for (auto Id : IR.Blocks[Blocks[B]].Params)
                {
                    auto R = unsigned(IR.Nodes[Id].Key);
                    Regs[R] = Emit(K::EntrySlot, Repr::Boxed, {}, R, IR.Nodes[Id].Fact);
                }
                auto Resume = Save(Phase::AfterCommit, Pc, *V.Entry);
                IR.Blocks[Block].End = {Exit::Jump, NoId, NoId, {Incoming(B, Resume)}};
                Regs.swap(Initial);
                Block = Next;
                IR.Blocks[Next].End = {Exit::Jump, NoId, NoId, {Incoming(0)}};
            }
        }
        for (unsigned B = 0; B < Blocks.size(); ++B)
        {
            if (Blocks[B] == NoId)
                continue;
            auto& V = Verified.Blocks[B];
            Block = Blocks[B];
            Pc = V.Begin;
            auto States = BlockStates(*IR.Owner, F, V);
            std::ranges::fill(Regs, Absent);
            for (auto Id : IR.Blocks[Block].Params)
                Regs[IR.Nodes[Id].Key] = Id;
            for (Pc = V.Begin; Pc < V.End; ++Pc)
            {
                Before = NoId;
                Facts = &States[Pc - V.Begin];
                After = Facts + 1;
                Handler = V.Handler;
                auto It = Profile.find({IR.Function, Pc});
                Site = It == Profile.end() ? nullptr : &It->second;
                if (Pc == V.Begin && Verified.NativeEntries[Pc] == VerifiedFunction::LoopEntry)
                    Emit(K::SafepointPoll, Repr::Void);
                Lower();
            }
            Handler.reset();
            auto& End = IR.Blocks[Block].End;
            if (!V.Successors.empty())
            {
                End.Kind = V.Successors.size() == 2 ? Exit::CondBranch : Exit::Jump;
                for (auto Next : V.Successors)
                {
                    auto Resume = Verified.Blocks[Next].Begin;
                    End.Edges.push_back(Incoming(Next, Save(Phase::AfterCommit, Resume, States.back())));
                }
                const auto& Last = F.Code[V.End - 1];
                if (End.Kind == Exit::CondBranch && IR.Nodes[End.Input].Op != K::RuntimeOp &&
                    (Last.Code == Op::JumpIfFalse || (Last.Flags & Instruction::Invert)))
                    std::swap(End.Edges[0], End.Edges[1]);
            }
        }
        for (unsigned H = 0; H < Landings.size(); ++H)
            if (Landings[H] != NoId)
            {
                Block = Landings[H];
                Pc = F.Handlers[H].CatchPc;
                IR.Blocks[Block].CatchFunction = IR.Function;
                IR.Blocks[Block].CatchPc = Pc;
                auto B =
                    std::ranges::lower_bound(Verified.Blocks, Pc, {}, &VerifiedBlock::Begin) - Verified.Blocks.begin();
                for (auto Id : IR.Blocks[Blocks[B]].Params)
                {
                    auto R = unsigned(IR.Nodes[Id].Key);
                    Regs[R] = Emit(K::CatchSlot, Repr::Boxed, {}, R, IR.Nodes[Id].Fact);
                }
                IR.Blocks[Block].End = {Exit::Jump, NoId, NoId, {Incoming(unsigned(B))}};
            }
        auto Count = IR.Blocks.size();
        PruneBlocks(IR);
        if (IR.Blocks.size() != Count)
            PackIr(IR, false);
        ComputeRoots(IR);
        VerifyIr(IR);
        return std::move(IR);
    }
};
} // namespace

// 判断值 V 是否已静态证明满足 Function 的返回类型契约，从而省略运行时 CheckReturn。
bool ProvenReturn(const FunctionIR& F, unsigned Function, ValueId V)
{
    const auto& Body = BodyOf(F, Function);
    const auto& Type = Body.ReturnType;
    const auto& N = F.Nodes[V];
    if ((Type.empty() || Type == "dynamic") && Bytecode::PlainValue(N.Fact.Tag))
        return true;
    if (Type == "void" && N.Fact.Tag == Bytecode::Kind::Null)
        return true;
    // 验证器已检查所有正常返回；仅当可执行契约一致且值不可能是已抛出错误时才采纳该证明。
    if (Body.ProvenResult)
    {
        auto Id = F.Owner->Types[*Body.DeclaredType].Children.back();
        const auto& Result = F.Owner->Types[Id];
        if (Result.Kind == TypeKind::FunctionSignature)
            return ((N.Fact.Tag == Bytecode::Kind::Contract || N.Fact.Tag == Bytecode::Kind::NonNullContract) &&
                        N.Fact.Id == Id ||
                    N.Fact.Tag == Bytecode::Kind::Null) &&
                   IsLocalContract(*F.Owner, Id) && F.Owner->TypeName(Id) == Type;
        if (Bytecode::PlainValue(N.Fact.Tag) && Result.Name == Type &&
            (Result.Kind == TypeKind::Primitive || Result.Kind == TypeKind::DeclRef))
            return true;
    }
    // 参数事实由验证器提供；InlineArgument 受被调入口契约支配；Box 构造合法的带标签标量。
    if (N.Op != IrOp::Parameter && N.Op != IrOp::InlineArgument && N.Op != IrOp::Box && N.Op != IrOp::GuardNumber)
        return false;
    switch (N.Fact.Tag)
    {
    case Bytecode::Kind::Number:
        return Type == "number";
    case Bytecode::Kind::Byte:
        return Type == "byte";
    case Bytecode::Kind::Bool:
        return Type == "bool";
    default:
        return false;
    }
}

// 判断回调函数是否仅包含可安全重放的纯标量运算与守卫，无需创建物理 VM 栈帧即可直调。
bool ReplayableCallback(const FunctionIR& F)
{
    // 无物理 VM 帧的回调可重试标量算术与守卫；调用、内存写入与依赖激活帧的辅助操作仍需 VM 帧。
    return std::ranges::all_of(F.Nodes,
                               [](const IrNode& N)
                               {
                                   switch (N.Op)
                                   {
                                   case IrOp::Parameter:
                                   case IrOp::Phi:
                                   case IrOp::Constant:
                                   case IrOp::Null:
                                   case IrOp::Absent:
                                   case IrOp::F64Bin:
                                   case IrOp::F64Cmp:
                                   case IrOp::F64Neg:
                                   case IrOp::F64MinAssign:
                                   case IrOp::I64Bin:
                                   case IrOp::I64Cmp:
                                   case IrOp::ToIntegerBits:
                                   case IrOp::ByteToF64:
                                   case IrOp::F64ToI64Checked:
                                   case IrOp::I64ToF64:
                                   case IrOp::Box:
                                   case IrOp::Unbox:
                                   case IrOp::GuardNumber:
                                   case IrOp::CheckValue:
                                   case IrOp::CheckReturn:
                                   case IrOp::CounterStart:
                                   case IrOp::SafepointPoll:
                                       return true;
                                   default:
                                       return false;
                                   }
                               });
}

// 直调入口开始时 VM 本地 GC 标志必然清零，正常返回的直调也保持其清零；冷退出则直接转移控制权。
bool MayCollectOnDirectPath(const FunctionIR& F)
{
    return std::ranges::any_of(F.Nodes,
                               [](const IrNode& N)
                               {
                                   if (!(N.Effects & MayGC))
                                       return false;
                                   return N.Op != IrOp::InlineEnter && N.Op != IrOp::SafepointPoll &&
                                          N.Op != IrOp::CallDirect;
                               });
}

// 向 VM 发布状态时需按“由外到内”顺序重建调用者与内联子帧（直调冷退出则相反，由内向外压栈）。
std::vector<const FrameState*> FrameChain(const FunctionIR& F, StateId Id)
{
    std::vector<const FrameState*> Frames;
    for (auto S = Id; S != NoId; S = F.States[S].Caller)
        Frames.push_back(&F.States.at(S));
    std::ranges::reverse(Frames);
    return Frames;
}

bool HasInlineTailCaller(const FunctionIR& F, StateId S)
{
    for (auto Parent = F.States[S].Caller; Parent != NoId; Parent = F.States[Parent].Caller)
    {
        const auto& Frame = F.States[Parent];
        if (InstructionOf(F, Frame).Flags & Instruction::Tail)
            return true;
    }
    return false;
}

unsigned CallDepth(const FunctionIR& F, StateId S)
{
    unsigned Depth = 0;
    for (; S != NoId; S = F.States[S].Caller)
        ++Depth;
    return Depth;
}

static bool UsesFrameReflection(const Module& Owner, const FunctionPrototype& Body)
{
    for (const auto& I : Body.Code)
    {
        if (I.Code == Op::ResolveNative || I.Code == Op::GetField || I.Code == Op::ResolveMethod)
        {
            const auto& Name = Owner.Constants[I.BC.C].Text;
            if (Name == "GetArgumentCount" || Name == "GetArgument")
                return true;
        }
    }
    return false;
}

bool HasDirectEntry(const Module& Owner, unsigned Id)
{
    if (Id >= Owner.Constants.size() || Owner.Constants[Id].Type != Constant::Kind::Function)
        return false;
    const auto& Body = *Owner.Constants[Id].Function;
    return Body.Handlers.empty() && Body.RestType.empty() &&
           std::ranges::none_of(Body.ParameterTypes, [](const auto& T) { return T.starts_with("ffi byref "); }) &&
           Owner.Verification(Body).AddressTaken.empty() && !UsesFrameReflection(Owner, Body);
}

std::span<const ValueId> CallArguments(const FunctionIR& F, const IrNode& N)
{
    const auto& I = InstructionOf(F, N);
    const auto O = I.Code;
    // The callable identity guard excludes the [null, field] method convention.
    return std::span(N.Inputs).subspan(O == Op::Call || O == Op::CallMethod || O == Op::CallGlobal);
}

static bool CallReceiverProven(const FunctionIR& F, const IrNode& N)
{
    const auto& I = InstructionOf(F, N);
    if (N.Guarded && I.Code == Op::CallVirtual)
        return true;
    if (!N.Guarded || I.Code != Op::CallMethod || N.Inputs.size() < 2)
        return false;
    const auto& Self = F.Nodes[N.Inputs[1]];
    const auto& Method = F.Nodes[N.Inputs[0]];
    auto& Params = F.Owner->Constants[N.Target].Function->ParameterTypes;
    return !Params.empty() && Self.Op == IrOp::Projection && Self.Inputs[0] == N.Inputs[0] &&
           Method.Op == IrOp::RuntimeOp && Method.Key == unsigned(Op::ResolveMethod) &&
           std::ranges::all_of(
               F.Owner->Classes,
               [&](auto& C)
               {
                   return C.Name == Params[0] || std::ranges::find(C.Supertypes, Params[0]) != C.Supertypes.end() ||
                          std::ranges::none_of(C.Methods, [&](auto& M) { return M.second == N.Target; });
               });
}

static bool ArgumentFits(const Module& M, const IrNode& Arg, TypeId Id)
{
    auto Expected = Bytecode::Contract(M, Id);
    if (!Bytecode::PlainValue(Expected.Tag) && M.Types[Id].Kind != TypeKind::FunctionSignature)
        return false;
    return Implies(M, Arg, Expected);
}

// 字节码的 ArgumentsProven 覆盖整个调用窗口；而解析后的目标或内联调用者可为单个实参提供更强事实。
bool CallArgumentProven(const FunctionIR& F, const IrNode& N, unsigned Index)
{
    if (!Index && (N.Op == IrOp::CallVirtual || CallReceiverProven(F, N)))
        return true;
    const auto& M = *F.Owner;
    auto Id = ParameterContract(M, BodyOf(F, N.Target), Index);
    return Id && IsLocalContract(M, *Id) && ArgumentFits(M, F.Nodes[CallArguments(F, N)[Index]], *Id);
}

unsigned ProvenCallSignature(const FunctionIR& F, const IrNode& N)
{
    if (N.Op != IrOp::CallDynamic && N.Op != IrOp::CallVirtual)
        return NoId;
    auto& I = InstructionOf(F, N);
    if (N.Op == IrOp::CallVirtual || IsBoundImport(F, N))
        return I.Flags & Instruction::ArgumentsProven ? BoundArguments : NoId;
    if (I.Code != Op::Call)
        return NoId;
    const auto& M = *F.Owner;
    auto Callable = F.Nodes[N.Inputs.front()].Fact;
    if (Callable.Tag != Bytecode::Kind::Contract && Callable.Tag != Bytecode::Kind::NonNullContract)
        return NoId;
    auto Id = static_cast<TypeId>(Callable.Id);
    const auto& T = M.Types[Id];
    if (T.Kind != TypeKind::FunctionSignature || T.Children.size() != N.Inputs.size() || !IsLocalContract(M, Id))
        return NoId;
    for (unsigned I = 1; I < N.Inputs.size(); ++I)
        if (!ArgumentFits(M, F.Nodes[N.Inputs[I]], T.Children[I - 1]))
            return NoId;
    return Id;
}

bool CanReuseTailFrame(const FunctionIR& F, const IrNode& N)
{
#ifdef FEATHER_TYPE_CONTRACTS
    return false;
#else
    const auto& I = InstructionOf(F, N);
    if (I.Code != Op::CallDirect || !(I.Flags & Instruction::Tail) || N.Target != F.Function ||
        F.States[N.State].Caller != NoId || !HasDirectEntry(*F.Owner, N.Target))
        return false;
    const auto& Body = BodyOf(F, N.Target);
    // 后端在运行时仍需校验活跃帧的 TailReusable 标志与 SimpleArity。
    return Body.ParameterCount == N.Inputs.size() && !NeedsArgumentChecks(F, N) &&
           std::ranges::none_of(Body.Defaults, [](const auto& D) { return D.has_value(); });
#endif
}

bool CanCallDirect(const FunctionIR& F, const IrNode& N)
{
    if (N.Op != IrOp::CallDirect || !HasDirectEntry(*F.Owner, N.Target))
        return false;
    auto& I = InstructionOf(F, N);
    auto& Target = *F.Owner->Constants[N.Target].Function;
    const bool FunctionCall = I.Code == Op::CallDirect || I.Code == Op::Call || I.Code == Op::CallGlobal;
    if (Target.CaptureCount && (N.Guarded || I.Code != Op::Call))
        return false;
    if ((I.Flags & Instruction::Tail) && (!FunctionCall || N.Target == N.Function))
        return false;
    return (FunctionCall || N.Guarded) && Target.ParameterCount == CallArguments(F, N).size();
}

std::vector<unsigned> PredictMethodTargets(const Module& Owner, uint16_t OwnerClass, std::string_view Name,
                                           size_t Limit)
{
    if (OwnerClass >= Owner.Classes.size() || Limit == 0)
        return {};
    const auto& Base = Owner.Classes[OwnerClass];
    std::vector<unsigned> Targets;
    for (size_t Id = 0; Id < Owner.Classes.size(); ++Id)
    {
        const auto& C = Owner.Classes[Id];
        if (Id != OwnerClass && std::ranges::find(C.Supertypes, Base.Name) == C.Supertypes.end())
            continue;
        if (C.Interface)
            continue;
        if (C.PartialImport)
            return {};
        auto It = C.Methods.find(std::string(Name));
        if (It == C.Methods.end())
            continue;
        unsigned Target = It->second;
        if (Target >= Owner.Constants.size() || Owner.Constants[Target].Type != Constant::Kind::Function)
            return {};
        if (std::ranges::find(Targets, Target) == Targets.end())
        {
            if (Targets.size() >= Limit)
                return {};
            Targets.push_back(Target);
        }
    }
    return Targets;
}

// 扫描冻结模块中的类方法与字节码指令，生成可移植的静态 IrProfile 站点预测。
IrProfile PredictIrSites(const Module& Owner)
{
    IrProfile Profile;
    std::map<std::string, unsigned, std::less<>> Methods;
    for (const auto& Class : Owner.Classes)
    {
        // 部分导入的类仍保留虚方法声明，即使本模块中没有静态类型调用需要链接槽。
        if (Class.PartialImport && !Class.Interface)
            for (const auto& Method : Class.DeclaredMethods)
                Methods[Method.Name] = NoId;
        for (const auto& [Name, Target] : Class.Methods)
        {
            const auto Candidate = Owner.Constants[Target].Type == Constant::Kind::ImportedMethod ? NoId : Target;
            auto [It, Inserted] = Methods.emplace(Name, Candidate);
            if (!Inserted && It->second != Candidate)
                It->second = NoId;
        }
    }
    for (unsigned F = 0; F < Owner.Constants.size(); ++F)
    {
        const auto& Body = Owner.Constants[F].Function;
        if (!Body)
            continue;
        std::map<unsigned, unsigned> MethodNames;
        for (unsigned Pc = 0; Pc < Body->Code.size(); ++Pc)
        {
            const auto& I = Body->Code[Pc];
            const auto Site = std::pair{F, Pc};
            const uint64_t Identity = (uint64_t(F) << 32) | Pc;
            if (I.Code == Op::SetField)
                Profile[Site] = {IrSite::Kind::Field,
                                 (uint64_t(F) << 32) | (uint64_t(I.BC.C) << 1) | unsigned(I.Code == Op::SetField)};
            if (I.Code == Op::GetIndex || I.Code == Op::GetIndexOffset || I.Code == Op::SetIndex)
                Profile[Site] = {IrSite::Kind::Array, UINT64_MAX};
            if (I.Code == Op::Less || I.Code == Op::LessEqual || I.Code == Op::BranchLess ||
                I.Code == Op::BranchLessConst)
                Profile[Site] = {IrSite::Kind::Number, Identity};
            if (I.Code == Op::CallVirtual)
            {
                const auto& Ref = Owner.MethodRefs[I.BC.B];
                auto Targets = PredictMethodTargets(Owner, Ref.Owner, Ref.Name, 1);
                if (Targets.size() == 1)
                    Profile[Site] = {IrSite::Kind::Callable, Identity, Targets[0]};
            }
            if (I.Code == Op::ResolveMethod)
                MethodNames[I.A] = I.BC.C;
            if (I.Code == Op::CallMethod && MethodNames.contains(I.BC.B))
            {
                // 即使该调用窗口在另一条路径上被复用，此处仍仅作为带运行时守卫的预测。
                auto It = Methods.find(Owner.Constants[MethodNames.at(I.BC.B)].Text);
                if (It != Methods.end() && It->second != NoId)
                    Profile[Site] = {IrSite::Kind::Callable, Identity, It->second};
            }
        }
    }
    return Profile;
}

FunctionIR BuildIr(std::shared_ptr<const Module> Owner, unsigned F, const Bytecode::VerifiedFunction& V,
                   const IrProfile& Profile, bool ResumeBlocks, bool DeoptFree)
{
    if (!Owner || !Owner->Constants.at(F).Function)
        throw std::invalid_argument("invalid SSA module or function");
    const auto& Body = *Owner->Constants[F].Function;
    if (&Owner->Verification(Body) != &V)
        throw std::invalid_argument("SSA verification belongs to a different snapshot");
    Builder B{{std::move(Owner), F}, Body, V, Profile, DeoptFree};
    B.IR.DeoptFree = DeoptFree;
    return B.Run(ResumeBlocks);
}
} // namespace Feather::Codegen
