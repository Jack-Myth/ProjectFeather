#include "../ForeignAbi.hpp"
#include "../TypeParameters.hpp"
#include "IrInternal.h"
#include "BoxedType.hpp"
#include "../Bytecode/Instruction.h"
#include "../Value/StringMembers.h"
#include <algorithm>
#include <bit>

namespace Feather::Codegen {
namespace {
using namespace Bytecode;
using K = IrOp;

Fact At(const RegisterState& S, unsigned R) {
    auto I = S.upper_bound(R);
    return I == S.begin() ? Fact{} : std::prev(I)->second.TypeOnly();
}

Fact At(const RegisterSnapshot& S, unsigned R) {
    auto I = std::ranges::upper_bound(S, R, {}, &RegisterSnapshot::value_type::first);
    return I == S.begin() ? Fact{} : std::prev(I)->second.TypeOnly();
}

struct Builder {
    FunctionIR IR;
    const FunctionPrototype& F;
    const VerifiedFunction& Verified;
    const IrProfile& Profile;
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
    std::set<std::pair<ValueId,unsigned>> InitialFields;
    const Instruction& I() const { return F.Code[Pc]; }

    ValueId Emit(K Op, Repr Type, std::vector<ValueId> Inputs = {}, uint64_t Key = 0, Fact Result = {Kind::Dynamic},
                 bool Guarded = false) {
        auto Id = static_cast<ValueId>(IR.Nodes.size());
        IrNode N{Op, Type, IR.Function, Pc, std::move(Inputs), Key, Result};
        N.Guarded = Guarded;
        if (Guarded) N.Binding = Site->Identity;
        N.Effects = RequiredEffects(N, I());
        N.Memory = AddressOf(Op);
        if (N.Effects & (MayThrow | MayGC | MayDeopt | MayCall)) N.State = Snapshot();
        IR.Nodes.push_back(std::move(N));
        IR.Blocks[Block].Code.push_back(Id);
        if (Handler && (IR.Nodes[Id].Effects & MayThrow)) Unwind(Id);
        return Id;
    }

    StateId Save(Phase Stage, unsigned Resume, const auto& Types) {
        FrameState S{IR.Function, Resume, Stage};
        auto Next = Types.begin();
        Kind Tag = Kind::Uninit;
        for (unsigned R = 0; R < Regs.size(); ++R) {
            bool Home = Verified.AddressTaken.contains(R);
            if (!Home && (Regs[R] == Absent || !Verified.Live(Resume, R))) continue;
            S.Slots.push_back({R, Home ? NoId : Regs[R], Home});
            while (Next != Types.end() && Next->first <= R) Tag = (Next++)->second.Tag;
            if (Tag == Kind::Ref) S.Byrefs.push_back(R);
        }
        auto Id = static_cast<StateId>(IR.States.size());
        IR.States.push_back(std::move(S));
        return Id;
    }
    StateId Snapshot() {
        if (Before == NoId) Before = Save(Phase::BeforeOp, Pc, *Facts);
        return Before;
    }
    void Unwind(ValueId SiteId) {
        auto H = *Handler;
        if (Landings[H] == NoId) {
            Landings[H] = static_cast<BlockId>(IR.Blocks.size());
            IR.Blocks.emplace_back();
        }
        // The VM catch protocol consumes the failed call window, clears the
        // suffix and installs the raised value in CatchLocal on landing.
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
    ValueId Read(unsigned R) {
        return Verified.AddressTaken.contains(R) ? Emit(K::HomeLoad, Repr::Boxed, {}, R, At(*Facts, R)) : Regs.at(R);
    }
    void Write(unsigned R, ValueId V) {
        Regs[R] = V;
        if (Verified.AddressTaken.contains(R)) Emit(K::HomeStore, Repr::Void, {V}, R);
    }
    ValueId Box(ValueId V) {
        auto T = IR.Nodes[V].Type;
        if (T == Repr::Boxed) return V;
        auto Id = Emit(K::Box, Repr::Boxed, {V}, static_cast<unsigned>(T), IR.Nodes[V].Fact);
        IR.Nodes[Id].CanonicalNaN = T == Repr::F64;
        return Id;
    }
    ValueId Number(ValueId V, Fact Proof) {
        if (Proof.Tag == Kind::Byte) {
            auto Byte = Emit(K::Unbox, Repr::I64, {V}, 0, {Kind::Byte});
            return Emit(K::ByteToF64, Repr::F64, {Byte}, 0, {Kind::Number});
        }
        if (Proof.Tag != Kind::Number) V = Emit(K::GuardNumber, Repr::Boxed, {V}, 0, {Kind::Number});
        return Emit(K::Unbox, Repr::F64, {V}, 0, {Kind::Number});
    }
    ValueId StorageInput(ValueId V, StorageKind Layout) {
        auto R = StorageRepr(Layout);
        auto Tag = IR.Nodes[V].Fact.Tag;
        if ((R == Repr::F64 && Tag == Kind::Number) || (R == Repr::Bool && Tag == Kind::Bool) ||
            (R == Repr::I64 && Tag == Kind::Byte))
            return Emit(K::Unbox, R, {V}, 0, IR.Nodes[V].Fact);
        return V;
    }
    ValueId Literal(unsigned Index) {
        const auto& C = IR.Owner->Constants[Index];
        if (C.Type == Constant::Kind::Number)
            return Box(Emit(K::Constant, Repr::F64, {}, std::bit_cast<uint64_t>(C.Numeric), {Kind::Number}));
        if (C.Type == Constant::Kind::Byte) return Box(Emit(K::Constant, Repr::I64, {}, C.ByteValue, {Kind::Byte}));
        return Emit(K::Constant, Repr::Boxed, {}, Index, At(*After, I().A));
    }
    ValueId Numeric(Op Operation, ValueId L, ValueId R) {
        if (Operation >= Op::BitAnd && Operation <= Op::ShiftRight) {
            auto Left = Emit(K::ToIntegerBits, Repr::I64, {L});
            auto Right = Emit(K::ToIntegerBits, Repr::I64, {R});
            auto Result = Emit(K::I64Bin, Repr::I64, {Left, Right}, unsigned(Operation));
            return Emit(K::I64ToF64, Repr::F64, {Result}, 0, {Kind::Number});
        }
        bool Cmp = IsNumericCompare(Operation);
        return Emit(Cmp ? K::F64Cmp : K::F64Bin, Cmp ? Repr::Bool : Repr::F64, {L, R}, static_cast<unsigned>(Operation),
                    {Cmp ? Kind::Bool : Kind::Number});
    }
    ValueId Generic(std::vector<ValueId> Args, Repr Type = Repr::Boxed) {
        return Emit(K::RuntimeOp, Type, std::move(Args), static_cast<unsigned>(I().Code), At(*After, I().A));
    }
    void Call() {
        const auto& Inst = I();
        auto O = Inst.Code;
        auto W = std::ranges::lower_bound(Verified.Calls, Pc, {}, &CallWindow::Pc);
        std::vector<ValueId> Args;
        if (O == Op::CallGlobal) Args.push_back(Emit(K::LoadGlobal, Repr::Boxed, {}, Inst.BC.B));
        for (unsigned R = W->Base; R < W->End; ++R)
            Args.push_back(Read(R));
        bool Direct = O == Op::CallDirect;
        bool Guarded = Site && Site->Tag == IrSite::Kind::Callable &&
                       (O == Op::CallVirtual || O == Op::CallMethod || O == Op::Call);
        if (Guarded) {
            auto Check = Emit(K::GuardCallable, Repr::Void, Args, Site->Identity);
            IR.Nodes[Check].Target = Site->Target;
        }
        auto Id = Emit(Direct || Guarded      ? K::CallDirect
                       : O == Op::CallVirtual ? K::CallVirtual
                                              : K::CallDynamic,
                       Repr::Boxed, std::move(Args), Inst.BC.B, At(*After, Inst.A), Guarded);
        IR.Nodes[Id].Target = Direct ? Inst.BC.B : Guarded ? Site->Target : NoId;
        // A target guard dominates every normal return, including the slow
        // entry. Never infer a result merely from the declared base method.
        if (Guarded && !(Inst.Flags & Instruction::Discard)) {
            const auto& Target = BodyOf(IR, Site->Target);
            if (Target.ProvenResult) {
                auto Type = IR.Owner->Types[*Target.DeclaredType].Children.back();
                if (IsLocalContract(*IR.Owner, Type)) IR.Nodes[Id].Fact = Contract(*IR.Owner, Type);
            }
        }
        auto& S = IR.States[IR.Nodes[Id].State];
        S.ReturnDest = Inst.A;
        S.Discard = Inst.Flags & Instruction::Discard;
        std::fill(Regs.begin() + W->Base, Regs.end(), Absent);
        if (!S.Discard) Write(Inst.A, Id);
        IR.Nodes[Id].Committed = Save(Phase::AfterCommit, Pc + 1, *After);
        if (!(Inst.Flags & Instruction::Discard) && Verified.AddressTaken.contains(Inst.A)) {
            // The logical return has committed even before HomeStore publishes
            // that result into the address-taken destination.
            auto& Slots = IR.States[IR.Nodes[Id].Committed].Slots;
            *std::ranges::find(Slots, Inst.A, &FrameSlot::Register) = {Inst.A, Id, false};
        }
    }
    void Lower() {
        const auto Inst = I();
        const auto O = Inst.Code;
        const unsigned A = Inst.A, B = Inst.BC.B, C = Inst.BC.C;
        const auto Out = At(*After, A);
        auto Num = [&](unsigned R) { return Number(Read(R), At(*Facts, R)); };
        auto NumConst = [&](unsigned Index) {
            auto V = Literal(Index);
            return Number(V, IR.Nodes[V].Fact);
        };
        if (O == Op::Add && (At(*Facts,B).Tag == Kind::String || At(*Facts,C).Tag == Kind::String)) {
            auto String = [&](unsigned Reg) {
                return Emit(K::GuardString, Repr::Boxed, {Read(Reg)}, 0, {Kind::String});
            };
            Write(A, Emit(K::TryConcat, Repr::Boxed, {String(B), String(C)}, 0, Out));
            return;
        }
        if (IsNumericBinary(O) || (IsNumericCompare(O) && Site && Site->Tag == IrSite::Kind::Number) ||
            O == Op::NumBin || O == Op::NumCmp || O == Op::AddConst || O == Op::SubConst || O == Op::MulConst) {
            // Dynamic numeric specialization exits before the operation on a byte,
            // string or overloaded operand. The interpreter executes that operation once.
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
        switch (O) {
        case Op::ConcatStrings: {
            std::vector<ValueId> Parts;
            for (unsigned J = 0; J < C; ++J) Parts.push_back(Read(B + J));
            Write(A, Emit(K::ConcatStrings, Repr::Boxed, std::move(Parts), 0, Out));
            break;
        }
        case Op::IsType: {
            const auto& Type = IR.Owner->Types[Inst.Bx];
            if ((Type.Kind == TypeKind::Primitive && Type.Name != "void" && PrimitiveRange(Type.Name).Limit) ||
                ArrayContractMask(*IR.Owner, Type))
                Write(A, Box(Emit(K::IsType, Repr::Bool, {Read(A)}, Inst.Bx, {Kind::Bool})));
            else Write(A, Generic({Read(A)}));
            break;
        }
        case Op::Move: {
            auto V = Read(B);
            if (At(*Facts, B).Tag == Kind::Dynamic || At(*Facts, B).Tag == Kind::Uninit)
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
        case Op::Negate:
            Write(A, Box(Emit(K::F64Neg, Repr::F64, {Num(B)}, 0, {Kind::Number})));
            break;
        case Op::ByteToNum:
            Write(A, Box(Num(B)));
            break;
        case Op::CheckType:
        case Op::Cast: {
            std::vector<ValueId> Inputs{Read(A)};
            // A method's current slot zero supplies its substitution unless the
            // physical frame carries an explicit factory/closure environment.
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
        case Op::SetField: {
            bool Fixed = O == Op::LoadSlot || O == Op::StoreSlot;
            bool Load = O == Op::LoadSlot || O == Op::GetField;
            bool Fast = !Fixed && Site && Site->Tag == IrSite::Kind::Field;
            auto Self = Read(B);
            if (Fixed && (Inst.Flags & Instruction::CheckReceiver)) {
                auto Proof = At(*Facts, B);
                Proof.Tag = Kind::NonNullClass;
                Self = Emit(K::GuardNonNull, Repr::Boxed, {Self}, 0, Proof);
                Write(B, Self);
            }
            // A first write on a fresh open object creates a shape. A slot
            // overwrite guard can only match the post-transition layout.
            if (O == Op::SetField && IR.Nodes[Self].Op == K::RuntimeOp &&
                IR.Nodes[Self].Key == unsigned(Op::NewObject) && InitialFields.emplace(Self,C).second) {
                auto Stored = Generic({Read(A), Self});
                if (!(Inst.Flags & Instruction::Discard)) Write(A, Stored);
                break;
            }
            if (Fast) Self = Emit(K::GuardShape, Repr::Boxed, {Self}, Site->Identity);
            auto Key = Fixed ? IR.Owner->FieldSlot(C) : Names.at(IR.Owner->Constants[C].Text);
            std::vector<ValueId> Access{Self};
            auto Layout = Fixed ? IR.Owner->FieldStorage(C).Kind : StorageKind::Boxed;
            if (Load) {
                Write(A, Box(Emit(Fixed ? K::LoadSlot : K::LoadDynField, StorageRepr(Layout), std::move(Access), Key, Out, Fast)));
            } else {
                auto V = Read(A);
                bool PreBarrier = Fixed && !(Inst.Flags & Instruction::Proven);
                if (PreBarrier || Fast) Emit(K::CheckStore, Repr::Void, {Self, V}, Key, {}, Fast);
                if (PreBarrier && StorageRepr(Layout) == Repr::Boxed) Emit(K::WriteBarrier, Repr::Void, {Self, V});
                Access.push_back(StorageInput(V, Layout));
                auto Store = Emit(Fixed ? K::StoreSlot : K::StoreDynField, Fixed ? Repr::Void : Repr::Boxed, std::move(Access), Key, {}, Fast);
                if ((Fixed || Fast) && !PreBarrier && StorageRepr(Layout) == Repr::Boxed) Emit(K::WriteBarrier, Repr::Void, {Self, V});
                if (!Fixed && !(Inst.Flags & Instruction::Discard)) Write(A, Store);
            }
            break;
        }
        case Op::NewArray:
        case Op::NewInstance:
        case Op::NewTypedInstance: {
            std::vector<ValueId> Inputs;
            if (O != Op::NewInstance && !IR.Owner->IsClosedType(static_cast<TypeId>(Inst.Bx)) && F.ParameterCount)
                Inputs.push_back(Read(0));
            Write(A, Emit(O == Op::NewArray ? K::NewArray : K::NewInstance, Repr::Boxed, std::move(Inputs), Inst.Bx, Out));
            break;
        }
        case Op::ArrayAppend: {
            auto Self = Read(A), Value = Read(B);
            auto Layout = ArrayStorageFor(*IR.Owner, At(*Facts, A));
            if (Layout == ArrayLayout::Runtime || !(Inst.Flags & Instruction::Proven)) Emit(K::CheckStore, Repr::Void, {Self, Value});
            Value = StorageInput(Value, Layout);
            auto Index = Emit(K::GuardAppendCapacity, Repr::I64, {Self});
            if (StorageRepr(Layout) == Repr::Boxed) Emit(K::WriteBarrier, Repr::Void, {Self, Value});
            auto Append = Emit(K::ArrayAppend, Repr::Void, {Self, Index, Value});
            IR.Nodes[Append].Elements = Layout;
            break;
        }
        case Op::IsBuiltinBuffer:
            // The host implementation uses its ordinary member lookup on a cold exit.
            Emit(K::GuardBuffer, Repr::Boxed, {Read(B)});
            Write(A, Box(Emit(K::Constant, Repr::Bool, {}, 1, {Kind::Bool})));
            break;
        case Op::CheckStringReceiver:
            Write(A, Emit(K::GuardString, Repr::Boxed, {Read(A)}, 0, {Kind::String}));
            break;
        case Op::LoadImport:
            Write(A, Emit(K::LoadImport, Repr::Boxed, {}, Inst.Bx, Out));
            break;
        case Op::ResolveNative: {
            auto Target = Emit(K::LoadExport, Repr::Boxed, {Read(B)});
            Write(A, Null);
            Write(A + 1, Target);
            break;
        }
        case Op::CallScalar: {
            std::vector<ValueId> Args{Read(A), Read(A + 1)};
            for (unsigned J = 0; J < C; ++J) {
                unsigned Reg = A + 2 + J;
                if (!NativeScalarAbi::IsBool(B, J + 1)) {
                    Args.push_back(Num(Reg));
                } else {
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
            if (!(Inst.Flags & Instruction::Discard)) Write(A, Box(Result));
            break;
        }
        case Op::CallForeign: {
            std::vector<ValueId> Args;
            for (unsigned J = 0; J < C; ++J) Args.push_back(Read(A + 1 + J));
            const auto Types = Foreign::ParseSignature(IR.Owner->Constants[B].Text);
            Fact ResultFact{Kind::Dynamic};
            if (Types.Direct(Inst.Flags)) {
                Args.push_back(Emit(K::ResolveForeign, Repr::Ptr, {}, B));
                // These C results are boxed inline. Pointer, intptr and uint8
                // returns use the host and can produce a Feather error value.
                auto T = Types.Result;
                if (Foreign::Floating(T) || (Foreign::Integral(T) && T != Foreign::Kind::Word && T != Foreign::Kind::U8))
                    ResultFact = {Kind::Number};
            }
            auto Result = Emit(K::CallForeign, Repr::Boxed, std::move(Args), B, ResultFact);
            Write(A, Result);
            if (Inst.Flags) {
                for (unsigned J = 0; J < C; ++J)
                    if (Types.Params[J].ByRef)
                        Write(A + 1 + J, Emit(K::Projection, Repr::Boxed, {Result}, A + 1 + J));
            }
            break;
        }
        case Op::CallArrayMethod: case Op::CallBufferMethod: case Op::CallStringMethod: {
            std::vector<ValueId> Args;
            for (unsigned J = 0; J <= Inst.Flags; ++J) Args.push_back(Read(B + J));
            auto* M = O == Op::CallStringMethod ? &StringMembers::Methods[C] : nullptr;
            if (M && (M->IsQuery() || M->Action == StringMembers::Op::Substring))
                Write(A, Emit(M->IsQuery() ? K::StringQuery : K::StringSubstring, Repr::Boxed, std::move(Args), C, Out));
            else
                Write(A, Generic(std::move(Args)));
            break;
        }
        case Op::StringByteAt: case Op::ByteBufferGet: case Op::ByteBufferSet:
        case Op::StringLength: case Op::ByteBufferLength: {
            bool String = O == Op::StringLength || O == Op::StringByteAt;
            auto Self = String ? Read(B) : Emit(K::GuardBuffer, Repr::Boxed, {Read(B)});
            auto Len = Emit(String ? K::StringLength : K::BufferLength, Repr::I64, {Self});
            if (O == Op::StringLength || O == Op::ByteBufferLength) {
                Write(A, Box(Emit(K::I64ToF64, Repr::F64, {Len}, 0, {Kind::Number})));
                break;
            }
            auto Index = Emit(K::F64ToI64Checked, Repr::I64, {Num(C)});
            Emit(K::GuardBounds, Repr::Void, {Index, Len});
            if (O != Op::ByteBufferSet)
                Write(A, Box(Emit(String ? K::LoadStringByte : K::LoadBufferByte, Repr::I64, {Self, Index}, 0, {Kind::Byte})));
            else {
                auto Byte = Emit(K::F64ToI64Checked, Repr::I64, {Num(A)});
                auto Limit = Emit(K::Constant, Repr::I64, {}, 256);
                Emit(K::GuardBounds, Repr::Void, {Byte, Limit});
                Emit(K::StoreBufferByte, Repr::Void, {Self, Index, Byte});
            }
            break;
        }
        case Op::ArrayLength: {
            auto Len = Emit(K::LoadArrayLen, Repr::I64, {Read(B)});
            Write(A, Box(Emit(K::I64ToF64, Repr::F64, {Len}, 0, {Kind::Number})));
            break;
        }
        case Op::GetIndexOffset:
        case Op::GetIndex:
        case Op::SetIndex:
            if (O != Op::GetIndexOffset && At(*Facts, C).Tag == Kind::String) {
                auto Self = Read(B);
                auto Slot = Emit(K::LookupStringSlot, Repr::Ptr, {Self, Read(C)});
                if (O == Op::SetIndex) {
                    auto Value = Read(A);
                    Emit(K::StoreDictionaryValue, Repr::Void, {Slot, Value});
                    Emit(K::WriteBarrier, Repr::Void, {Self, Value});
                    if (!(Inst.Flags & Instruction::Discard)) Write(A, Value);
                } else {
                    Write(A, Emit(K::LoadDictionaryValue, Repr::Boxed, {Slot}, 0, Out));
                }
                break;
            }
            if (!Site || Site->Tag != IrSite::Kind::Array) {
                auto Self = Read(B), Index = Read(C);
                if (O != Op::SetIndex)
                    Write(A, Generic({Self, Index}));
                else {
                    auto Result = Generic({Read(A), Self, Index});
                    if (!(Inst.Flags & Instruction::Discard)) Write(A, Result);
                }
                break;
            }
            [[fallthrough]];
        case Op::ArrayGet:
        case Op::ArraySet: {
            auto Self = Read(B);
            if (O == Op::GetIndex || O == Op::GetIndexOffset || O == Op::SetIndex) Self = Emit(K::GuardShape, Repr::Boxed, {Self}, Site->Identity);
            auto NumberIndex = Num(C);
            if (O == Op::GetIndexOffset) {
                double Offset = std::bit_cast<int8_t>(Inst.Flags);
                auto Delta = Emit(K::Constant,Repr::F64,{},std::bit_cast<uint64_t>(Offset),{Kind::Number});
                NumberIndex = Numeric(Op::Add,NumberIndex,Delta);
            }
            auto Index = Emit(K::F64ToI64Checked, Repr::I64, {NumberIndex});
            auto Len = Emit(K::LoadArrayLen, Repr::I64, {Self});
            Emit(K::GuardBounds, Repr::Void, {Index, Len});
            auto Data = Emit(K::LoadArrayData, Repr::Ptr, {Self});
            auto Layout = (O == Op::ArrayGet || O == Op::ArraySet) ? ArrayStorageFor(*IR.Owner, At(*Facts, B)) : ArrayLayout::Runtime;
            if (O != Op::ArraySet && O != Op::SetIndex) {
                auto Value = Emit(K::LoadArrayElem, StorageRepr(Layout),
                                  {Self, Data, Index}, 0, Out);
                IR.Nodes[Value].Elements = Layout;
                Write(A, Box(Value));
            } else {
                auto V = Read(A);
                if (Layout == ArrayLayout::Runtime || O != Op::ArraySet || !(Inst.Flags & Instruction::Proven)) Emit(K::CheckStore, Repr::Void, {Self, V});
                if (StorageRepr(Layout) == Repr::Boxed) Emit(K::WriteBarrier, Repr::Void, {Self, V});
                auto Store = Emit(K::StoreArrayElem, Repr::Void, {Self, Data, Index, StorageInput(V, Layout)});
                IR.Nodes[Store].Elements = Layout;
                if (O == Op::SetIndex && !(Inst.Flags & Instruction::Discard)) Write(A, V);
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
        case Op::Throw: {
            auto V = O == Op::ReturnNull ? Null : Read(A);
            auto State = Snapshot();
            IR.Blocks[Block].End = {O == Op::Throw ? Exit::Throw : Exit::Return, V, State};
            if (Handler) Unwind(NoId);
            break;
        }
        case Op::Jump:
            break;
        case Op::MinAssign: {
            auto UnboxNumber = [&](unsigned R) {
                auto V = Read(R);
                if (At(*Facts,R).Tag != Kind::Number)
                    V = Emit(K::GuardNumber,Repr::Boxed,{V},0,{Kind::Number});
                return Emit(K::Unbox,Repr::F64,{V},0,{Kind::Number});
            };
            auto Best = UnboxNumber(A);
            auto Candidate = UnboxNumber(B);
            Write(A,Box(Emit(K::F64MinAssign,Repr::F64,{Best,Candidate},0,{Kind::Number})));
            break;
        }
        case Op::IncrementBranchLessConst: {
            auto One = Emit(K::Constant, Repr::F64, {}, std::bit_cast<uint64_t>(1.0), {Kind::Number});
            auto Next = Numeric(Op::Add, Num(A), One);
            Write(A, Box(Next));
            IR.Blocks[Block].End.Input = Numeric(Op::Less, Next, NumConst(B));
            break;
        }
        default: {
            const auto& D = Describe(O);
            std::vector<ValueId> Args;
            if (D.A == Role::Register || O == Op::MinAssign || O == Op::IsType || O == Op::Cast || O == Op::SetIndex)
                Args.push_back(Read(A));
            if (D.B == Role::Register) Args.push_back(Read(B));
            if (D.C == Role::Register) Args.push_back(Read(C));
            if (O == Op::BindFactory && !IR.Owner->IsClosedType(static_cast<TypeId>(Inst.Bx)) && F.ParameterCount)
                Args.push_back(Read(0));
            if (O == Op::MakeClosure)
                for (unsigned R = 0; R < IR.Owner->Constants[B].Function->CaptureCount; ++R)
                    Args.push_back(Read(C + R));
            if (D.Control == Flow::Branch) {
                ValueId Test;
                if ((O == Op::JumpIfFalse || O == Op::JumpIfTrue) && IR.Nodes[Args.front()].Fact.Tag == Kind::Bool) {
                    Test = Emit(K::Unbox, Repr::Bool, {Args.front()}, 0, {Kind::Bool});
                } else if ((O == Op::BranchEqual || O == Op::BranchNotEqual) &&
                           IR.Nodes[Args[0]].Fact.Tag == Kind::Number && IR.Nodes[Args[1]].Fact.Tag == Kind::Number) {
                    auto L = Number(Args[0], {Kind::Number});
                    Test = Numeric(O == Op::BranchEqual ? Op::Equal : Op::NotEqual, L, Number(Args[1], {Kind::Number}));
                } else if ((O == Op::BranchLess || O == Op::BranchLessConst) &&
                    ((Site && Site->Tag == IrSite::Kind::Number) || (At(*Facts, A).Tag == Kind::Number &&
                    (O == Op::BranchLessConst || At(*Facts, B).Tag == Kind::Number)))) {
                    auto L = Num(A);
                    Test = Numeric(Inst.Flags & Instruction::Inclusive ? Op::LessEqual : Op::Less, L, O == Op::BranchLessConst ? NumConst(B) : Num(B));
                    // Numeric comparison yields the native predicate; edge order handles invert.
                } else {
                    Test = Generic(std::move(Args), Repr::Bool); // helper yields taken, including flags
                }
                IR.Blocks[Block].End.Input = Test;
            } else {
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

    // Block parameters are the live-in slots, ordered by register number.
    // Normal edges, OSR entries and exception landings use the same order.
    Edge Incoming(unsigned B, StateId State = NoId) const {
        Edge E{Blocks[B], {}, State};
        for (auto Id : IR.Blocks[E.To].Params) E.Args.push_back(Regs[IR.Nodes[Id].Key]);
        return E;
    }

    FunctionIR Run(bool ResumeBlocks) {
        for (unsigned C = 0; C < IR.Owner->Constants.size(); ++C) {
            auto& Item = IR.Owner->Constants[C];
            if (Item.Type == Constant::Kind::String) Names.try_emplace(Item.Text, C);
        }
        IR.Blocks.emplace_back(); // Entry prologue also handles a backedge to bytecode PC zero.
        Blocks.resize(Verified.Blocks.size(), NoId);
        Landings.resize(F.Handlers.size(), NoId);
        for (unsigned B = 0; B < Blocks.size(); ++B)
            if (Verified.Blocks[B].Entry) {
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
        for (unsigned B = 0; B < Blocks.size(); ++B) {
            if (Blocks[B] == NoId) continue;
            const auto& V = Verified.Blocks[B];
            auto& Params = IR.Blocks[Blocks[B]].Params;
            for (unsigned R = 0; R < Regs.size(); ++R) {
                if (!Verified.Live(V.Begin, R)) continue;
                Params.push_back(static_cast<ValueId>(IR.Nodes.size()));
                IR.Nodes.push_back({K::Phi, Repr::Boxed, IR.Function, V.Begin, {}, R, At(*V.Entry, R)});
            }
        }
        for (unsigned R = F.LocalCount; R < Verified.EntryClearEnd; ++R) Regs[R] = Null;
        IR.Blocks[0].End = {Exit::Jump, NoId, NoId, {Incoming(0)}};
        // A VM resume can enter a verified loop or handler without executing its
        // preheader. Model that predecessor before value numbering and LICM.
        if (ResumeBlocks) {
            for (unsigned B = 1; B < Blocks.size(); ++B) {
                auto& V = Verified.Blocks[B];
                if (!V.Entry || !Verified.NativeEntries[V.Begin]) continue;
                Pc = V.Begin;
                auto Test = Emit(K::EntryAt, Repr::Bool, {}, Pc, {Kind::Bool});
                auto Next = static_cast<BlockId>(IR.Blocks.size());
                IR.Blocks.emplace_back();
                IR.Blocks.emplace_back();
                IR.Blocks[Block].End = {Exit::CondBranch, Test, NoId, {{Next,{}},{Next+1,{}}}};
                Block = Next+1;
                auto Initial = Regs;
                for (auto Id : IR.Blocks[Blocks[B]].Params) {
                    auto R = unsigned(IR.Nodes[Id].Key);
                    Regs[R] = Emit(K::EntrySlot, Repr::Boxed, {}, R, IR.Nodes[Id].Fact);
                }
                auto Resume = Save(Phase::AfterCommit,Pc,*V.Entry);
                IR.Blocks[Block].End = {Exit::Jump,NoId,NoId,{Incoming(B,Resume)}};
                Regs.swap(Initial);
                Block = Next;
                IR.Blocks[Next].End = {Exit::Jump,NoId,NoId,{Incoming(0)}};
            }
        }
        for (unsigned B = 0; B < Blocks.size(); ++B) {
            if (Blocks[B] == NoId) continue;
            auto& V = Verified.Blocks[B];
            Block = Blocks[B];
            Pc = V.Begin;
            auto States = BlockStates(*IR.Owner, F, V);
            std::ranges::fill(Regs, Absent);
            for (auto Id : IR.Blocks[Block].Params) Regs[IR.Nodes[Id].Key] = Id;
            for (Pc = V.Begin; Pc < V.End; ++Pc) {
                Before = NoId;
                Facts = &States[Pc - V.Begin];
                After = Facts + 1;
                Handler = V.Handler;
                auto It = Profile.find({IR.Function, Pc});
                Site = It == Profile.end() ? nullptr : &It->second;
                if (Pc == V.Begin && Verified.NativeEntries[Pc] == VerifiedFunction::LoopEntry) Emit(K::SafepointPoll, Repr::Void);
                Lower();
            }
            Handler.reset();
            auto& End = IR.Blocks[Block].End;
            if (!V.Successors.empty()) {
                End.Kind = V.Successors.size() == 2 ? Exit::CondBranch : Exit::Jump;
                for (auto Next : V.Successors) {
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
            if (Landings[H] != NoId) {
                Block = Landings[H];
                Pc = F.Handlers[H].CatchPc;
                IR.Blocks[Block].CatchFunction = IR.Function;
                IR.Blocks[Block].CatchPc = Pc;
                auto B =
                    std::ranges::lower_bound(Verified.Blocks, Pc, {}, &VerifiedBlock::Begin) - Verified.Blocks.begin();
                for (auto Id : IR.Blocks[Blocks[B]].Params) {
                    auto R = unsigned(IR.Nodes[Id].Key);
                    Regs[R] = Emit(K::CatchSlot, Repr::Boxed, {}, R, IR.Nodes[Id].Fact);
                }
                IR.Blocks[Block].End = {Exit::Jump, NoId, NoId, {Incoming(unsigned(B))}};
            }
        auto Count = IR.Blocks.size();
        PruneBlocks(IR);
        if (IR.Blocks.size() != Count) PackIr(IR, false);
        ComputeRoots(IR);
        VerifyIr(IR);
        return std::move(IR);
    }
};
} // namespace
bool ProvenReturn(const FunctionIR& F, unsigned Function, ValueId V) {
    const auto& Body = BodyOf(F, Function);
    const auto& Type = Body.ReturnType;
    const auto& N = F.Nodes[V];
    if ((Type.empty() || Type == "dynamic") && Bytecode::PlainValue(N.Fact.Tag)) return true;
    if (Type == "void" && N.Fact.Tag == Bytecode::Kind::Null) return true;
    // The verifier checks every normal return. Only consume its proof when
    // the executable contract agrees and the value cannot be a raised error.
    if (Body.ProvenResult) {
        auto Id = F.Owner->Types[*Body.DeclaredType].Children.back();
        const auto& Result = F.Owner->Types[Id];
        if (Result.Kind == TypeKind::FunctionSignature)
            return N.Fact == Bytecode::Fact{Bytecode::Kind::Contract, Id} &&
                   IsLocalContract(*F.Owner, Id) && F.Owner->TypeName(Id) == Type;
        if (Bytecode::PlainValue(N.Fact.Tag) && Result.Name == Type &&
            (Result.Kind == TypeKind::Primitive || Result.Kind == TypeKind::DeclRef))
            return true;
    }
    // The verifier supplies parameter facts. InlineArgument is dominated by the
    // callee's entry contract, and Box constructs a valid tagged scalar.
    if (N.Op != IrOp::Parameter && N.Op != IrOp::InlineArgument && N.Op != IrOp::Box && N.Op != IrOp::GuardNumber)
        return false;
    switch (N.Fact.Tag) {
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
bool ReplayableCallback(const FunctionIR& F) {
    // A callback without a physical VM frame can retry scalar arithmetic and
    // guards. Calls, stores and activation-dependent helpers need a VM frame.
    return std::ranges::all_of(F.Nodes, [](const IrNode& N) {
        switch (N.Op) {
        case IrOp::Parameter: case IrOp::Phi: case IrOp::Constant: case IrOp::Null: case IrOp::Absent:
        case IrOp::F64Bin: case IrOp::F64Cmp: case IrOp::F64Neg: case IrOp::F64MinAssign:
        case IrOp::I64Bin: case IrOp::I64Cmp: case IrOp::ToIntegerBits: case IrOp::ByteToF64:
        case IrOp::F64ToI64Checked: case IrOp::I64ToF64: case IrOp::Box: case IrOp::Unbox:
        case IrOp::GuardNumber: case IrOp::CheckValue: case IrOp::CheckReturn: case IrOp::CounterStart:
        case IrOp::SafepointPoll: return true;
        default: return false;
        }
    });
}
// Direct entries start with a clear VM-local flag. A returning direct call also
// guarantees it is clear. Cold exits transfer control without returning a value.
bool MayCollectOnDirectPath(const FunctionIR& F) {
    return std::ranges::any_of(F.Nodes, [](const IrNode& N) {
        if (!(N.Effects & MayGC)) return false;
        return N.Op != IrOp::InlineEnter && N.Op != IrOp::SafepointPoll && N.Op != IrOp::CallDirect;
    });
}
// Publishing to the VM rebuilds callers before their inlined children.
// A direct exit, in contrast, pushes frames from the innermost out.
std::vector<const FrameState*> FrameChain(const FunctionIR& F, StateId Id) {
    std::vector<const FrameState*> Frames;
    for (auto S = Id; S != NoId; S = F.States[S].Caller) Frames.push_back(&F.States.at(S));
    std::ranges::reverse(Frames);
    return Frames;
}
bool HasInlineTailCaller(const FunctionIR& F, StateId S) {
    for (auto Parent = F.States[S].Caller; Parent != NoId; Parent = F.States[Parent].Caller) {
        const auto& Frame = F.States[Parent];
        if (InstructionOf(F, Frame).Flags & Instruction::Tail) return true;
    }
    return false;
}
unsigned CallDepth(const FunctionIR& F, StateId S) {
    unsigned Depth = 0;
    for (; S != NoId; S = F.States[S].Caller)
        ++Depth;
    return Depth;
}
bool HasDirectEntry(const Module& Owner, unsigned Id) {
    if (Id >= Owner.Constants.size() || Owner.Constants[Id].Type != Constant::Kind::Function) return false;
    const auto& Body = *Owner.Constants[Id].Function;
    return Body.Handlers.empty() && Body.RestType.empty() &&
           std::ranges::none_of(Body.ParameterTypes, [](const auto& T) {
               return T.starts_with("ffi byref ");
           }) &&
           Owner.Verification(Body).AddressTaken.empty();
}
std::span<const ValueId> CallArguments(const FunctionIR& F, const IrNode& N) {
    const auto& I = InstructionOf(F, N);
    const auto O = I.Code;
    // The callable identity guard excludes the [null, field] method convention.
    return std::span(N.Inputs).subspan(O == Op::Call || O == Op::CallMethod || O == Op::CallGlobal);
}
static bool CallReceiverProven(const FunctionIR& F, const IrNode& N) {
    const auto& I = InstructionOf(F, N);
    if (N.Guarded && I.Code == Op::CallVirtual) return true;
    if (!N.Guarded || I.Code != Op::CallMethod || N.Inputs.size() < 2) return false;
    const auto& Self = F.Nodes[N.Inputs[1]];
    const auto& Method = F.Nodes[N.Inputs[0]];
    auto& Params = F.Owner->Constants[N.Target].Function->ParameterTypes;
    return !Params.empty() && Self.Op == IrOp::Projection && Self.Inputs[0] == N.Inputs[0] &&
           Method.Op == IrOp::RuntimeOp && Method.Key == unsigned(Op::ResolveMethod) &&
           std::ranges::all_of(F.Owner->Classes, [&](auto& C) {
               return C.Name == Params[0] ||
                      std::ranges::find(C.Supertypes, Params[0]) != C.Supertypes.end() ||
                      std::ranges::none_of(C.Methods, [&](auto& M) { return M.second == N.Target; });
           });
}
static bool ArgumentFits(const Module& M, const IrNode& Arg, TypeId Id) {
    auto Expected = Bytecode::Contract(M, Id);
    if (!Bytecode::PlainValue(Expected.Tag) && M.Types[Id].Kind != TypeKind::FunctionSignature) return false;
    return Implies(M, Arg, Expected);
}
// The bytecode flag covers a whole window. A resolved target or an inline
// caller can supply stronger facts for individual arguments, independently.
bool CallArgumentProven(const FunctionIR& F, const IrNode& N, unsigned Index) {
    if (!Index && (N.Op == IrOp::CallVirtual || CallReceiverProven(F, N))) return true;
    const auto& M = *F.Owner;
    auto Id = ParameterContract(M, BodyOf(F, N.Target), Index);
    return Id && IsLocalContract(M, *Id) && ArgumentFits(M, F.Nodes[CallArguments(F, N)[Index]], *Id);
}
unsigned ProvenCallSignature(const FunctionIR& F, const IrNode& N) {
    if (N.Op != IrOp::CallDynamic && N.Op != IrOp::CallVirtual) return NoId;
    auto& I = InstructionOf(F, N);
    if (N.Op == IrOp::CallVirtual || IsBoundImport(F, N))
        return I.Flags & Instruction::ArgumentsProven ? BoundArguments : NoId;
    if (I.Code != Op::Call) return NoId;
    const auto& M = *F.Owner;
    auto Callable = F.Nodes[N.Inputs.front()].Fact;
    if (Callable.Tag != Bytecode::Kind::Contract) return NoId;
    auto Id = static_cast<TypeId>(Callable.Id);
    const auto& T = M.Types[Id];
    if (T.Kind != TypeKind::FunctionSignature || T.Children.size() != N.Inputs.size() || !IsLocalContract(M, Id))
        return NoId;
    for (unsigned I = 1; I < N.Inputs.size(); ++I)
        if (!ArgumentFits(M, F.Nodes[N.Inputs[I]], T.Children[I - 1])) return NoId;
    return Id;
}
bool CanReuseTailFrame(const FunctionIR& F, const IrNode& N) {
#ifdef FEATHER_TYPE_CONTRACTS
    return false;
#else
    const auto& I = InstructionOf(F, N);
    if (I.Code != Op::CallDirect || !(I.Flags & Instruction::Tail) || N.Target != F.Function ||
        F.States[N.State].Caller != NoId || !HasDirectEntry(*F.Owner, N.Target)) return false;
    const auto& Body = BodyOf(F, N.Target);
    // The backend must also check the live frame's reuse flag and simple arity.
    return Body.ParameterCount == N.Inputs.size() && !NeedsArgumentChecks(F, N) &&
           std::ranges::none_of(Body.Defaults, [](const auto& D) { return D.has_value(); });
#endif
}
bool CanCallDirect(const FunctionIR& F, const IrNode& N) {
    if (N.Op != IrOp::CallDirect || !HasDirectEntry(*F.Owner, N.Target)) return false;
    auto& I = InstructionOf(F, N);
    auto& Target = *F.Owner->Constants[N.Target].Function;
    const bool FunctionCall = I.Code == Op::CallDirect || I.Code == Op::Call || I.Code == Op::CallGlobal;
    if (Target.CaptureCount && (N.Guarded || I.Code != Op::Call)) return false;
    if ((I.Flags & Instruction::Tail) && (!FunctionCall || N.Target == N.Function)) return false;
    return (FunctionCall || N.Guarded) &&
           Target.ParameterCount == CallArguments(F, N).size();
}
IrProfile PredictIrSites(const Module& Owner) {
    IrProfile Profile;
    std::map<std::string, unsigned, std::less<>> Methods;
    for (const auto& Class : Owner.Classes) {
        // Partial imports retain the virtual declarations even when no
        // statically typed call in this module needs a link slot.
        if (Class.PartialImport && !Class.Interface)
            for (const auto& Method : Class.DeclaredMethods) Methods[Method.Name] = NoId;
        for (const auto& [Name, Target] : Class.Methods) {
            const auto Candidate = Owner.Constants[Target].Type == Constant::Kind::ImportedMethod ? NoId : Target;
            auto [It, Inserted] = Methods.emplace(Name, Candidate);
            if (!Inserted && It->second != Candidate) It->second = NoId;
        }
    }
    for (unsigned F = 0; F < Owner.Constants.size(); ++F) {
        const auto& Body = Owner.Constants[F].Function;
        if (!Body) continue;
        std::map<unsigned,unsigned> MethodNames;
        for (unsigned Pc = 0; Pc < Body->Code.size(); ++Pc) {
            const auto& I = Body->Code[Pc];
            const auto Site = std::pair{F,Pc};
            const uint64_t Identity = (uint64_t(F) << 32) | Pc;
            if (I.Code == Op::SetField)
                Profile[Site] = {IrSite::Kind::Field,(uint64_t(F) << 32) | (uint64_t(I.BC.C) << 1) | unsigned(I.Code == Op::SetField)};
            if (I.Code == Op::GetIndex || I.Code == Op::GetIndexOffset || I.Code == Op::SetIndex)
                Profile[Site] = {IrSite::Kind::Array,UINT64_MAX};
            if (I.Code == Op::Less || I.Code == Op::LessEqual || I.Code == Op::BranchLess || I.Code == Op::BranchLessConst)
                Profile[Site] = {IrSite::Kind::Number,Identity};
            if (I.Code == Op::CallVirtual) {
                auto It = Methods.find(Owner.MethodRefs[I.BC.B].Name);
                if (It != Methods.end() && It->second != NoId)
                    Profile[Site] = {IrSite::Kind::Callable,Identity,It->second};
            }
            if (I.Code == Op::ResolveMethod) MethodNames[I.A] = I.BC.C;
            if (I.Code == Op::CallMethod && MethodNames.contains(I.BC.B)) {
                // This is a prediction even when the window is reused on another path.
                auto It = Methods.find(Owner.Constants[MethodNames.at(I.BC.B)].Text);
                if (It != Methods.end() && It->second != NoId)
                    Profile[Site] = {IrSite::Kind::Callable,Identity,It->second};
            }
        }
    }
    return Profile;
}
FunctionIR BuildIr(std::shared_ptr<const Module> Owner, unsigned F, const Bytecode::VerifiedFunction& V,
                   const IrProfile& Profile, bool ResumeBlocks) {
    if (!Owner || !Owner->Constants.at(F).Function) throw std::invalid_argument("invalid SSA module or function");
    const auto& Body = *Owner->Constants[F].Function;
    if (&Owner->Verification(Body) != &V)
        throw std::invalid_argument("SSA verification belongs to a different snapshot");
    return Builder{{std::move(Owner), F}, Body, V, Profile}.Run(ResumeBlocks);
}
} // namespace Feather::Codegen
