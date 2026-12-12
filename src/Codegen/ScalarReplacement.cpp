#include "IrInternal.h"
#include "../TypeParameters.hpp"
#include <algorithm>
#include <bit>

namespace Feather::Codegen {
namespace {
using K = IrOp;
using T = Bytecode::Kind;
using Location = std::pair<BlockId, size_t>;

bool Allocation(const IrNode& N) { return N.Op == K::NewInstance || N.Op == K::NewArray; }

// Include implicit users of the identity: materialization of any inline frame,
// exceptional continuations, edge arguments (including loop-carried copies),
// and interior field pointers. Never infer an identity from a class contract.
struct ObjectUses {
    std::vector<ValueId> Origin;
    std::vector<std::vector<ValueId>> Users;
    std::vector<std::vector<Edge*>> Metadata;
    std::vector<Location> Position;
    DominatorTree Dom;
    bool Available(const FunctionIR& IR, ValueId V, Location At) const {
        const auto [Block, Pos] = Position[V];
        if (Block != At.first) return Dom.Dominates(Block, At.first);
        return IR.Nodes[V].Op == K::Phi || Pos < At.second;
    }

    explicit ObjectUses(FunctionIR& IR) : Origin(IR.Nodes.size(), NoId), Users(IR.Nodes.size()),
        Metadata(IR.Nodes.size()), Position(IR.Nodes.size()), Dom(Dominators(IR)) {
        std::vector<bool> Known(IR.Nodes.size());
        std::vector<ValueId> Path;
        for (ValueId V = 0; V < IR.Nodes.size(); ++V) {
            auto A = V;
            while (!Known[A]) {
                Known[A] = true;
                const auto& N = IR.Nodes[A];
                if (Allocation(N)) Origin[A] = A;
                if (N.Op != K::GuardNonNull && N.Op != K::InlineArgument &&
                    N.Op != K::CheckValue && N.Op != K::CheckReturn) break;
                Path.push_back(A);
                A = N.Inputs.front();
            }
            for (auto Alias : Path) Origin[Alias] = Origin[A];
            Path.clear();
        }
        std::vector<std::vector<ValueId>> StateObjects(IR.States.size());
        auto Add = [&](std::vector<ValueId>& Objects, ValueId V) {
            if (V != NoId && Origin[V] != NoId) Objects.push_back(Origin[V]);
        };
        for (StateId S = 0; S < IR.States.size(); ++S) {
            auto& Objects = StateObjects[S];
            for (auto& Slot : IR.States[S].Slots) Add(Objects, Slot.Value);
            for (auto A : IR.States[S].Arguments) Add(Objects, A);
        }
        // Node users arrive in ID order, followed by the terminator sentinel.
        auto Record = [&](ValueId Object, ValueId User) {
            auto& List = Users[Object];
            if (List.empty() || List.back() != User) List.push_back(User);
        };
        auto Observe = [&](StateId S, ValueId User) {
            for (; S != NoId; S = IR.States[S].Caller)
                for (auto Object : StateObjects[S]) Record(Object, User);
        };
        auto Use = [&](ValueId V, ValueId User) {
            if (V != NoId && Origin[V] != NoId) Record(Origin[V], User);
        };
        for (ValueId V = 0; V < IR.Nodes.size(); ++V) {
            const auto& N = IR.Nodes[V];
            for (auto A : N.Inputs) Use(A, V);
            Observe(N.State, V);
            Observe(N.Committed, V);
        }
        for (BlockId Id = 0; Id < IR.Blocks.size(); ++Id) {
            auto& B = IR.Blocks[Id];
            for (auto P : B.Params) Position[P] = {Id, 0};
            for (size_t I = 0; I < B.Code.size(); ++I) Position[B.Code[I]] = {Id, I};
            Use(B.End.Input, NoId);
            Observe(B.End.State, NoId);
            for (auto& E : B.End.Edges) {
                for (auto A : E.Args) Use(A, NoId);
                // After the last loop transform, normal edges only transfer SSA arguments.
                // Both backends branch directly. An exception edge still publishes its snapshot.
                for (auto S = E.State; S != NoId; S = IR.States[S].Caller)
                    for (auto Object : StateObjects[S]) Metadata[Object].push_back(&E);
            }
            for (const auto& E : B.Exceptions) Observe(E.State, NoId);
        }
    }
};

// Restrict eligibility to layouts whose construction cannot require an import,
// type substitution, compound initializer, or a runtime default check.
bool SimpleConstruction(const FunctionIR& IR, const IrNode& N) {
    if (N.Fact.Tag != T::NonNullClass || !N.Inputs.empty()) return false;
    const auto& M = *IR.Owner;
    const auto& C = M.Classes[N.Fact.Id];
    if (C.Interface || C.NativeModule || !C.ImportAlias.empty() || C.PartialImport) return false;
    if (BodyOf(IR, N.Function).Code[N.Pc].Code == Op::NewTypedInstance &&
        (!M.IsClosedType(TypeId(N.Key)) || !IsLocalContract(M, TypeId(N.Key)))) return false;
    for (const auto& Super : C.Supertypes) {
        auto It = std::ranges::find(M.Classes, Super, &ClassLayout::Name);
        if (It == M.Classes.end() || !It->ImportAlias.empty() || It->NativeModule) return false;
    }
    for (const auto& Field : C.Fields) {
        const auto& Type = M.Types[Field.Contract];
        if (Field.Initializer == FieldDefault::EmptyArray) return false;
        if (!M.IsClosedType(Field.Contract) || !IsLocalContract(M, Field.Contract)) return false;
        if (Type.Kind == TypeKind::Primitive && Field.Initializer == FieldDefault::Implicit &&
            (PrimitiveStorage(Type.Name) != StorageKind::Boxed || Type.Name == "string")) continue;
        // CreateInstance validates the default before the constructor executes. Even a
        // write-only slot cannot hide a failing type check (e.g. an implicit null Array).
        const auto& Base = Type.Kind == TypeKind::Apply ? M.Types[Type.Children.front()] : Type;
        if (Type.Kind == TypeKind::Apply && Field.Default.GetType() != ValueType::Null) return false;
        if (!M.Accepts(Type.Kind == TypeKind::Apply ? Base.Name : M.TypeName(Field.Contract), Field.Default)) return false;
    }
    return true;
}

IrNode InitialValue(const ClassField& Field, const IrNode& Read) {
    const auto& D = Field.Default;
    const bool Implicit = D.GetType() == ValueType::Null;
    IrNode N{K::Constant, Read.Type, Read.Function, Read.Pc};
    switch (Read.Type) {
    case Repr::F64:
        N.Fact = {T::Number};
        N.Key = std::bit_cast<uint64_t>(Implicit ? 0.0 : D.AsNumber());
        break;
    case Repr::Bool:
        N.Fact = {T::Bool};
        N.Key = !Implicit && D.AsBool();
        break;
    case Repr::I64:
        N.Fact = {T::Byte};
        N.Key = Implicit ? 0 : D.AsByte();
        break;
    default:
        N.Op = K::Null;
        N.Fact = {T::Null};
        break;
    }
    return N;
}

// On demand, read backwards to the nearest store. At block entry reserve a
// parameter before visiting predecessors, so a loop backedge can use it.
// SimplifyPhis folds invariant fields and single-predecessor copies afterwards.
struct FieldValues {
    FunctionIR& IR;
    ValueId Object;
    Location Allocation;
    size_t OriginalNodes = IR.Nodes.size();
    using Slot = std::pair<BlockId, unsigned>;
    std::map<Slot, std::map<size_t, ValueId>> Stores;
    std::map<Slot, ValueId> Entries;
    std::map<unsigned, ValueId> Defaults;
    struct Merge { Slot Where; ValueId Phi, Read; };
    std::vector<Merge> Pending;
    std::vector<std::pair<Edge*, ValueId>> Arguments;

    ValueId Before(Location At, ValueId Read) {
        const auto N = IR.Nodes[Read];
        const auto [B, Pos] = At;
        const auto Field = unsigned(N.Key);
        auto& Writes = Stores[{B, Field}];
        auto It = Writes.lower_bound(Pos);
        ValueId V;
        if (It != Writes.begin()) {
            V = std::prev(It)->second;
        } else if (B == Allocation.first && Pos > Allocation.second) {
            const auto& F = IR.Owner->Classes[IR.Nodes[Object].Fact.Id].Fields.at(Field);
            // Boxed literals (including the implicit empty string) need their real
            // runtime value. A dominating store bypasses this case entirely.
            if (N.Type == Repr::Boxed && (F.Default.GetType() != ValueType::Null ||
                IR.Owner->Types[F.Contract].Name == "string")) return NoId;
            auto [D, New] = Defaults.try_emplace(Field, ValueId(IR.Nodes.size()));
            if (New) IR.Nodes.push_back(InitialValue(F, N));
            V = D->second;
        } else {
            if (IR.Blocks[B].Pred.empty() || IR.Blocks[B].CatchPc != NoId || B == Allocation.first) return NoId;
            auto [P, New] = Entries.try_emplace({B, Field}, ValueId(IR.Nodes.size()));
            V = P->second;
            if (New) {
                IR.Nodes.push_back({K::Phi, N.Type, N.Function, N.Pc, {}, 0, N.Fact});
                Pending.push_back({{B, Field}, V, Read});
            }
        }
        const auto& Value = IR.Nodes[V];
        if (Value.Type != N.Type || !Implies(*IR.Owner, Value, N.Fact)) return NoId;
        // A throwing boxed load also checks for raised values. Every real
        // incoming definition must prove that check redundant.
        if (N.Type == Repr::Boxed && (N.Effects & MayThrow) && V < OriginalNodes) {
            switch (Value.Fact.Tag) {
            case T::Null: case T::Bool: case T::Byte: case T::Number: case T::String:
            case T::Class: case T::NonNullClass: break;
            default: return NoId;
            }
        }
        return V;
    }

    bool Finish() {
        for (size_t I = 0; I < Pending.size(); ++I) {
            const auto [Where, Phi, Read] = Pending[I];
            const auto B = Where.first;
            // A conditional may have two edges to the same block.
            std::set<BlockId> Preds(IR.Blocks[B].Pred.begin(), IR.Blocks[B].Pred.end());
            for (auto P : Preds) {
                auto V = Before({P, IR.Blocks[P].Code.size()}, Read);
                if (V == NoId) return false;
                for (auto& E : IR.Blocks[P].End.Edges)
                    if (E.To == B) Arguments.emplace_back(&E, V);
            }
        }
        return true;
    }

    void Apply() const {
        for (auto& M : Pending) IR.Blocks[M.Where.first].Params.push_back(M.Phi);
        for (auto [Edge, V] : Arguments) Edge->Args.push_back(V);
        auto& Code = IR.Blocks[Allocation.first].Code;
        for (auto [Field, V] : Defaults) Code.insert(Code.begin() + Allocation.second + 1, V);
    }
};

bool PlainEntry(const FunctionIR& IR, const IrNode& N) {
    const auto& I = BodyOf(IR, N.Function).Code[N.Pc];
    return !N.Guarded && (I.Code == Op::CallDirect || I.Code == Op::CallVirtual) &&
        ((I.Flags & Instruction::ArgumentsProven) || !BodyOf(IR, N.Target).NeedsParameterCheck());
}

// GuardAllocation checks the owner-thread GC flag and maximum required frame
// depth at the original replay point. A later poll/entry/commit can only be
// subsumed if *every* intervening path preserves that flag. Calls and real
// allocations kill the proof. A poll reached with a clear flag does nothing.
bool GuardsCovered(const FunctionIR& IR, ValueId Object, std::vector<Location> Work) {
    std::set<BlockId> VisitedEntries;
    std::vector<bool> Seen(IR.Nodes.size());
    while (!Work.empty()) {
        auto [B, Pos] = Work.back();
        Work.pop_back();
        const auto& Block = IR.Blocks[B];
        bool Covered = false;
        while (Pos) {
            auto V = Block.Code[--Pos];
            if (V == Object || Seen[V]) {
                Covered = true;
                break;
            }
            const auto& N = IR.Nodes[V];
            if ((N.Effects & (MayGC | MayCall)) && N.Op != K::SafepointPoll &&
                !(N.Op == K::InlineEnter && PlainEntry(IR, N))) return false;
            Seen[V] = true;
        }
        if (Covered || !VisitedEntries.insert(B).second) continue;
        if (Block.Pred.empty() || Block.CatchPc != NoId) return false;
        for (auto P : Block.Pred) Work.emplace_back(P, IR.Blocks[P].Code.size());
    }
    return true;
}

void ElideAllocation(FunctionIR& IR, ValueId Object, unsigned Depth,
                     const std::vector<std::pair<ValueId, ValueId>>& Copies) {
    auto& Alloc = IR.Nodes[Object];
    Alloc.Op = K::GuardAllocation;
    Alloc.Type = Repr::Void;
    Alloc.Key = Depth;
    Alloc.Effects = MayDeopt;
    ForwardValues(IR, Copies);
    PackIr(IR, true);
}

// Simulate the contents of a private array in program order. Reject any
// observable identity, recovery point or access without a proven index.
bool ReplaceArray(FunctionIR& IR, const ObjectUses& Uses, ValueId Object) {
    const auto& Alloc = IR.Nodes[Object];
    auto Type = TypeId(Alloc.Key);
    if (!Alloc.Inputs.empty() || !IR.Owner->IsClosedType(Type) || !IsLocalContract(*IR.Owner, Type) ||
        !Uses.Metadata[Object].empty()) return false;
    auto Users = Uses.Users[Object];
    auto Block = Uses.Position[Object].first;
    for (auto V : Users)
        if (Uses.Position[V].first != Block) return false;
    std::ranges::sort(Users, {}, [&](ValueId V) { return Uses.Position[V].second; });
    std::vector<ValueId> Elements;
    std::map<ValueId, size_t> Lengths;
    std::vector<std::pair<ValueId, ValueId>> Copies;
    for (auto V : Users) {
        const auto& N = IR.Nodes[V];
        if (N.Op == K::GuardBounds) {
            auto Length = Lengths.find(N.Inputs[1]);
            const auto& Index = IR.Nodes[N.Inputs[0]];
            if (Length == Lengths.end() || Index.Op != K::Constant || Index.Key >= Length->second) return false;
            continue;
        }
        if (N.Inputs.empty() || N.Inputs.front() != Object) return false;
        switch (N.Op) {
        case K::GuardAppendCapacity: case K::LoadArrayData: break;
        case K::LoadArrayLen: Lengths.emplace(V, Elements.size()); break;
        case K::ArrayAppend: case K::StoreArrayElem: case K::LoadArrayElem: {
            if (N.Op != K::LoadArrayElem) {
                const auto& I = BodyOf(IR, N.Function).Code[N.Pc];
                if (!(I.Flags & Instruction::Proven) || IR.Nodes[N.Inputs.back()].Type == Repr::Boxed) return false;
            }
            if (N.Op == K::ArrayAppend) {
                Elements.push_back(N.Inputs.back());
                break;
            }
            const auto& Index = IR.Nodes[N.Inputs[2]];
            if (Index.Op != K::Constant || Index.Key >= Elements.size()) return false;
            auto& Value = Elements[Index.Key];
            if (N.Op == K::StoreArrayElem) Value = N.Inputs.back();
            else if (IR.Nodes[Value].Type == N.Type) Copies.emplace_back(V, Value);
            else return false;
            break;
        }
        default: return false;
        }
    }
    for (auto V : Users) IR.Nodes[V].Effects = 0;
    for (auto [V, Size] : Lengths) {
        auto& N = IR.Nodes[V];
        N = {K::Constant, Repr::I64, N.Function, N.Pc, {}, Size};
    }
    ElideAllocation(IR, Object, 0, Copies);
    return true;
}

bool Replace(FunctionIR& IR, const ObjectUses& Uses, ValueId Object) {
    const auto& Users = Uses.Users[Object];
    const auto At = Uses.Position[Object];
    if ((!Users.empty() && Users.back() == NoId) || !IR.Blocks[At.first].Exceptions.empty()) return false;
    if (IR.Nodes[Object].Op == K::NewArray) return ReplaceArray(IR, Uses, Object);
    if (!SimpleConstruction(IR, IR.Nodes[Object])) return false;

    FieldValues Fields{IR, Object, At};
    std::vector<ValueId> Reads, Detach, Drop;
    std::vector<Location> Checks;
    std::vector<std::pair<ValueId, ValueId>> Copies;
    std::vector<std::pair<ValueId, ValueId>> Guards;
    unsigned Depth = 0;
    for (auto V : Users) {
        const auto& N = IR.Nodes[V];
        const auto [B, Pos] = Uses.Position[V];
        const auto& I = BodyOf(IR, N.Function).Code[N.Pc];
        const auto IsObject = [&](ValueId A) { return Uses.Origin[A] == Object; };
        const bool Receiver = !N.Inputs.empty() && IsObject(N.Inputs.front());
        if (std::ranges::any_of(IR.Blocks[B].Exceptions, [&](auto& E) { return E.Site == V; })) return false;
        if (N.Committed != NoId && N.Op != K::InlineLeave) return false;
        if (Receiver && (N.Op == K::GuardNonNull || N.Op == K::CheckValue ||
                         N.Op == K::InlineArgument)) {
            // All downstream users of these identities are indexed.
        } else if (Receiver && (N.Op == K::LoadSlot || N.Op == K::StoreSlot)) {
            const auto Storage = IR.Owner->FieldStorage(I.BC.C).Kind;
            if (Storage == StorageKind::Runtime) return false;
            if (N.Op == K::LoadSlot) {
                if (N.Type != StorageRepr(Storage)) return false;
                Reads.push_back(V);
            } else {
                auto A = N.Inputs.back();
                if (!(I.Flags & Instruction::Proven) || IsObject(A) || IR.Nodes[A].Type != StorageRepr(Storage))
                    return false;
                Fields.Stores[{B, unsigned(N.Key)}][Pos] = A;
            }
        } else if (Receiver && N.Op == K::WriteBarrier && !IsObject(N.Inputs[1])) {
            // Only the private destination disappears.
        } else if (N.Op == K::GuardNonNull && !Receiver) {
            // Its failure must replay *before* the allocation. Only test an
            // immutable SSA operand already available there. Inline arguments
            // and successful return checks preserve the operand bit-for-bit.
            auto A = N.Inputs.front();
            while (!Uses.Available(IR, A, At)) {
                if (IR.Nodes[A].Op != K::InlineArgument && IR.Nodes[A].Op != K::CheckReturn) return false;
                A = IR.Nodes[A].Inputs.front();
            }
            if (std::ranges::any_of(IR.Blocks, [](auto& Block) { return !Block.Exceptions.empty(); })) return false;
            Guards.emplace_back(V, A);
            continue;
        } else if (N.Op == K::CheckReturn) {
            auto A = N.Inputs.front();
            const auto& F = BodyOf(IR, N.Function);
            if (!(Receiver && F.ProvenResult) && !ProvenReturn(IR, N.Function, A) &&
                !(IR.Nodes[A].Op == K::Null && (F.ReturnType.empty() || F.ReturnType == "dynamic" ||
                                                F.ReturnType == "void"))) return false;
            Copies.emplace_back(V, A);
        } else if (N.Op == K::InlineEnter && PlainEntry(IR, N)) {
            Depth = std::max(Depth, CallDepth(IR, N.State));
            Checks.emplace_back(B, Pos);
        } else if (N.Op == K::InlineLeave || N.Op == K::SafepointPoll || N.Op == K::GuardAllocation) {
            if (N.Op == K::GuardAllocation) Depth = std::max(Depth, unsigned(N.Key));
            Checks.emplace_back(B, Pos);
        } else if (!(N.Effects & (MayGC | MayCall | MayThrow | MayDeopt)) &&
                   std::ranges::none_of(N.Inputs, IsObject)) {
            Detach.push_back(V);
            continue;
        } else return false;
        Drop.push_back(V);
    }
    if (!Checks.empty() && !GuardsCovered(IR, Object, std::move(Checks))) return false;

    // Stage new SSA definitions until every read (including every backedge)
    // has a valid reaching value. Failure leaves the original graph intact.
    const auto Size = IR.Nodes.size();
    for (auto R : Reads) {
        auto A = Fields.Before(Uses.Position[R], R);
        if (A == NoId) { IR.Nodes.resize(Size); return false; }
        Copies.emplace_back(R, A);
    }
    if (!Fields.Finish()) { IR.Nodes.resize(Size); return false; }
    Fields.Apply();
    for (auto [V, A] : Guards) {
        auto& N = IR.Nodes[V];
        N.Speculative = true;
        N.Effects = MayDeopt;
        N.State = IR.Nodes[Object].State;
        N.Function = IR.Nodes[Object].Function;
        N.Pc = IR.Nodes[Object].Pc;
        if (A == N.Inputs.front()) {
            std::erase(IR.Blocks[Uses.Position[V].first].Code, V);
        } else {
            // Preserve the original typed receiver and its field-base identity.
            // Its later null check cannot miss after this identical bit test.
            auto Test = N;
            Test.Inputs = {A};
            V = ValueId(IR.Nodes.size());
            IR.Nodes.push_back(std::move(Test));
        }
        auto& Code = IR.Blocks[At.first].Code;
        Code.insert(std::ranges::find(Code, Object), V);
    }
    for (auto E : Uses.Metadata[Object]) E->State = NoId;
    for (auto V : Detach) IR.Nodes[V].State = NoId;
    for (auto V : Drop) {
        IR.Nodes[V].Effects = 0;
        IR.Nodes[V].Committed = NoId;
    }
    ElideAllocation(IR, Object, Depth, Copies);
    return true;
}
} // namespace

unsigned ReplaceLocalObjects(FunctionIR& IR) {
    unsigned Count = 0;
    for (;;) {
        if (std::ranges::none_of(IR.Nodes, Allocation)) break;
        ObjectUses Uses(IR);
        // Later objects often disappear first. Rebuild the use index after a
        // successful rewrite: an earlier object's only observer may be gone.
        bool Changed = false;
        for (auto V = ValueId(IR.Nodes.size()); V-- > 0;)
            if (Allocation(IR.Nodes[V]) && Replace(IR, Uses, V)) {
                ++Count;
                Changed = true;
                break;
            }
        if (!Changed) break;
    }
    return Count;
}
} // namespace Feather::Codegen
