#include "IrInternal.h"
#include "../Bytecode/Instruction.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <numeric>

namespace Feather::Codegen {
namespace {
using K = IrOp;
using Values = std::vector<ValueId>;
struct Renames {
    Values Map;
    explicit Renames(size_t Count) : Map(Count) { std::iota(Map.begin(), Map.end(), 0u); }
    ValueId Get(ValueId V) {
        if (V == NoId) return V;
        while (Map[V] != V) {
            Map[V] = Map[Map[V]];
            V = Map[V];
        }
        return V;
    }
    void Apply(FunctionIR& IR) {
        for (auto& N : IR.Nodes)
            for (auto& V : N.Inputs)
                V = Get(V);
        for (auto& B : IR.Blocks) {
            B.End.Input = Get(B.End.Input);
            for (auto& E : B.End.Edges)
                for (auto& V : E.Args)
                    V = Get(V);
        }
        for (auto& S : IR.States) {
            for (auto& Slot : S.Slots)
                Slot.Value = Get(Slot.Value);
            for (auto& V : S.Arguments)
                V = Get(V);
        }
    }
};
void RemoveNodes(FunctionIR& IR, const std::vector<bool>& Drop) {
    for (auto& B : IR.Blocks) {
        std::erase_if(B.Code, [&](auto V) { return Drop[V]; });
        std::erase_if(B.Exceptions, [&](auto& E) { return E.Site != NoId && Drop[E.Site]; });
    }
    PruneBlocks(IR);
}

// Collapse mutually recursive copies as well as phi(x,self). Only components
// with one distinct external definition may forward that definition.
void SimplifyPhis(FunctionIR& IR) {
    Renames R(IR.Nodes.size());
    std::vector<Values> Incoming(IR.Nodes.size());
    for (auto& B : IR.Blocks)
        for (auto& E : B.End.Edges)
            for (size_t J = 0; J < E.Args.size(); ++J) {
                auto P = IR.Blocks[E.To].Params[J], A = E.Args[J], Input = A;
                while (IR.Nodes[Input].Op == K::GuardNonNull || IR.Nodes[Input].Op == K::CheckValue ||
                       IR.Nodes[Input].Op == K::GuardType)
                    Input = IR.Nodes[Input].Inputs.front();
                Incoming[P].push_back(Input == P ? P : A);
            }
    int Next = 0;
    std::vector<int> Index(IR.Nodes.size(), -1), Low(IR.Nodes.size());
    Values Stack;
    std::vector<bool> Active(IR.Nodes.size());
    auto Visit = [&](auto& Self, ValueId V) -> void {
        Index[V] = Low[V] = Next++;
        Stack.push_back(V);
        Active[V] = true;
        for (auto A : Incoming[V])
            if (IR.Nodes[A].Op == K::Phi) {
                if (Index[A] < 0) {
                    Self(Self, A);
                    Low[V] = std::min(Low[V], Low[A]);
                } else if (Active[A])
                    Low[V] = std::min(Low[V], Index[A]);
            }
        if (Low[V] != Index[V]) return;
        Values Group;
        do {
            Group.push_back(Stack.back());
            Stack.pop_back();
            Active[Group.back()] = false;
        } while (Group.back() != V);
        std::set<ValueId> External;
        for (auto P : Group)
            for (auto A : Incoming[P]) {
                auto X = R.Get(A);
                if (std::ranges::find(Group, X) == Group.end()) External.insert(X);
            }
        if (External.size() == 1)
            for (auto P : Group)
                R.Map[P] = *External.begin();
    };
    for (auto& B : IR.Blocks)
        for (auto V : B.Params)
            if (Index[V] < 0) Visit(Visit, V);
    R.Apply(IR);
    for (auto& B : IR.Blocks)
        for (auto& E : B.End.Edges) {
            Values Kept;
            auto& Params = IR.Blocks[E.To].Params;
            for (unsigned J = 0; J < Params.size(); ++J)
                if (R.Get(Params[J]) == Params[J]) Kept.push_back(E.Args[J]);
            E.Args = std::move(Kept);
        }
    for (auto& B : IR.Blocks)
        std::erase_if(B.Params, [&](auto V) { return R.Get(V) != V; });
}

void InlineAt(FunctionIR& IR, BlockId B, unsigned Offset, FunctionIR Child, Values Actual) {
    auto CallId = IR.Blocks[B].Code[Offset];
    auto Call = IR.Nodes[CallId];
    auto Outer = IR.States[Call.State];
    const auto& Inst = BodyOf(IR, Call.Function).Code[Call.Pc];
    auto Base = Bytecode::Describe(Inst.Code).A == Bytecode::Role::Window ? Inst.A : Inst.BC.B;
    std::erase_if(Outer.Slots, [&](auto& S) { return S.Register >= Base; });
    std::erase_if(Outer.Byrefs, [&](auto R) { return R >= Base; });
    auto Parent = static_cast<StateId>(IR.States.size());
    IR.States.push_back(std::move(Outer));

    auto Cont = static_cast<BlockId>(IR.Blocks.size());
    auto First = Cont + 1;
    IrBlock Tail;
    auto& Original = IR.Blocks[B];
    Tail.Code.assign(Original.Code.begin() + Offset + 1, Original.Code.end());
    Tail.End = std::move(Original.End);
    Original.Code.resize(Offset);
    // InlineEnter checks depth/argument contracts and preserves call-entry GC semantics.
    auto Enter = Call;
    Enter.Op = K::InlineEnter;
    Enter.Type = Repr::Void;
    Enter.Committed = NoId;
    Enter.Effects = RequiredEffects(Enter, Inst);
    Enter.Memory = Address::None;
    Original.Code.push_back(static_cast<ValueId>(IR.Nodes.size()));
    IR.Nodes.push_back(std::move(Enter));
    Original.End = {Exit::Jump, NoId, NoId, {{First, {}}}};
    IR.Nodes[CallId] = {K::Phi, Repr::Boxed, Call.Function, Call.Pc};
    Tail.Params.push_back(CallId);
    IrNode Leave{K::InlineLeave, Repr::Void, Call.Function, Call.Pc};
    Leave.Committed = Call.Committed;
    Tail.Code.insert(Tail.Code.begin(), static_cast<ValueId>(IR.Nodes.size()));
    IR.Nodes.push_back(std::move(Leave));
    IR.Blocks.push_back(std::move(Tail));

    auto StateBase = static_cast<StateId>(IR.States.size());
    Values Map(Child.Nodes.size());
    for (ValueId V = 0; V < Map.size(); ++V) {
        auto& N = Child.Nodes[V];
        Map[V] = static_cast<ValueId>(IR.Nodes.size());
        IR.Nodes.push_back(N);
        if (N.Op == K::Parameter) {
            // InlineEnter has checked the callee's contracts. Expose those
            // facts only inside its frame, even if the caller had a dynamic value.
            IR.Nodes.back().Op = K::InlineArgument;
            IR.Nodes.back().Inputs = {Actual.at(N.Key)};
        }
    }
    for (ValueId V = 0; V < Map.size(); ++V)
        if (Child.Nodes[V].Op != K::Parameter) {
            auto& N = IR.Nodes[Map[V]];
            for (auto& A : N.Inputs)
                A = Map[A];
            if (N.State != NoId) N.State += StateBase;
            if (N.Committed != NoId) N.Committed += StateBase;
        }
    for (auto& S : Child.States) {
        for (auto& Slot : S.Slots)
            if (!Slot.Home) Slot.Value = Map[Slot.Value];
        S.Caller = Parent;
        S.Arguments = Actual;
        IR.States.push_back(std::move(S));
    }
    for (auto& C : Child.Blocks) {
        for (auto& V : C.Code)
            V = Map[V];
        for (auto& V : C.Params)
            V = Map[V];
        auto& T = C.End;
        for (auto& E : T.Edges) {
            E.To += First;
            if (E.State != NoId) E.State += StateBase;
            for (auto& A : E.Args)
                A = Map[A];
        }
        if (T.Input != NoId) T.Input = Map[T.Input];
        if (T.State != NoId) T.State += StateBase;
        if (T.Kind == Exit::Return) {
            auto& S = IR.States[T.State];
            IrNode Check{K::CheckReturn, Repr::Boxed, S.Function, S.Pc, {T.Input}};
            Check.State = T.State;
            Check.Effects = MayThrow;
            auto Result = static_cast<ValueId>(IR.Nodes.size());
            IR.Nodes.push_back(std::move(Check));
            C.Code.push_back(Result);
            T = {Exit::Jump, NoId, NoId, {{Cont, {Result}}}};
        }
        IR.Blocks.push_back(std::move(C));
    }
    RebuildLinks(IR);
}
void Inline(FunctionIR& IR, const IrProfile& Profile, IrOptimizationStats& Stats) {
    constexpr size_t MaxNodes = 600, MaxGrowth = 3000;
    size_t Growth = 0;
    for (BlockId B = 0; B < IR.Blocks.size(); ++B) {
        if (!IR.Blocks[B].Exceptions.empty()) continue;
        for (unsigned P = 0; P < IR.Blocks[B].Code.size(); ++P) {
            const auto& N = IR.Nodes[IR.Blocks[B].Code[P]];
            if (N.Op != K::CallDirect || N.Target == NoId) continue;
            const auto& Parent = BodyOf(IR, N.Function);
            auto& Inst = Parent.Code[N.Pc];
            if (Inst.Flags & Instruction::Tail || !Parent.Handlers.empty()) continue;
            auto& F = BodyOf(IR, N.Target);
            auto& Verified = IR.Owner->Verification(F);
            if (!F.Handlers.empty() || !Verified.AddressTaken.empty() || F.CaptureCount || F.Code.size() > MaxNodes ||
                std::ranges::any_of(F.ParameterTypes, [](auto& T) { return T.starts_with("byref "); }))
                continue;
            unsigned Depth = 0;
            unsigned Repetitions = 0;
            for (auto S = N.State; S != NoId; S = IR.States[S].Caller) {
                Repetitions += IR.States[S].Function == N.Target;
                ++Depth;
            }
            // Inline small direct recurrences within the existing depth and growth limits. The
            // ordinary inline state chain records the extra logical frame.
            if (Depth > MaxInlineDepth ||
                (Repetitions && (F.Code.size() > 24 || !CanCallDirect(IR,N) ||
                  std::ranges::any_of(F.Code,[](auto& Op) {
                      return Op.Code == Feather::Op::CallDirect && (Op.Flags & Instruction::Tail);
                  })))) continue;
            Values Args = N.Inputs;
            if (N.Guarded && (Inst.Code == Op::Call || Inst.Code == Op::CallMethod)) {
                // GuardCallable verifies the non-null callable-head convention.
                Args.erase(Args.begin());
            }
            if (Args.size() != F.ParameterCount) continue;
            auto Child = BuildIr(IR.Owner, N.Target, Verified, Profile);
            SimplifyPhis(Child);
            PackIr(Child, false);
            // Enter and leave, all cloned definitions and one contract check
            // per returning path. The existing call ID becomes the return phi.
            size_t Count = 2 + Child.Nodes.size() + std::ranges::count_if(
                Child.Blocks, [](const auto& C) { return C.End.Kind == Exit::Return; });
            if (Count > MaxNodes || Growth + Count > MaxGrowth) continue;
            Growth += Count;
            InlineAt(IR, B, P, std::move(Child), std::move(Args));
            ++Stats.CallsInlined;
            break;
        }
    }
}

bool Field(K O) { return O == K::LoadSlot || O == K::LoadDynField || O == K::StoreSlot || O == K::StoreDynField; }
bool Store(K O) { return O == K::StoreSlot || O == K::StoreDynField || O == K::StoreArrayElem; }
struct Location {
    BlockId Block;
    unsigned Index;
};
struct Scope {
    const FunctionIR& IR;
    DominatorTree Dom;
    std::vector<Location> Loc;
    explicit Scope(const FunctionIR& F) : IR(F), Dom(Dominators(F)), Loc(F.Nodes.size()) {
        for (BlockId B = 0; B < F.Blocks.size(); ++B) {
            for (auto V : F.Blocks[B].Params)
                Loc[V] = {B, 0};
            unsigned P = 0;
            for (auto V : F.Blocks[B].Code)
                Loc[V] = {B, ++P};
        }
    }
    bool Before(ValueId A, ValueId B) const {
        auto X = Loc[A], Y = Loc[B];
        if (X.Block == Y.Block) return X.Index < Y.Index;
        if (!Dom.Dominates(X.Block, Y.Block)) return false;
        // A handler can leave the producer block before the definition.
        for (auto& E : IR.Blocks[X.Block].Exceptions)
            if (E.Site != NoId && Loc[E.Site].Index <= X.Index) return false;
        return true;
    }
    // Walk every path back to the dominating producer, including loop backedges.
    // A landing pad starts a fresh memory epoch.
    bool Stable(ValueId A, ValueId B, const IrNode& Read) const {
        auto X = Loc[A], Y = Loc[B];
        return MemoryAvailable(IR, X.Block, X.Index, Y.Block, Y.Index - 1, Read);
    }
};

bool Guard(K O) {
    return O == K::GuardNumber || O == K::GuardType || O == K::GuardBounds || O == K::GuardShape ||
           O == K::GuardNonNull || O == K::CheckValue;
}
void NumberValues(FunctionIR& IR, bool Guards) {
    Scope S(IR);
    Renames R(IR.Nodes.size());
    std::vector<bool> Drop(IR.Nodes.size());
    using Key = std::tuple<K, Repr, uint64_t, Values, bool, Bytecode::Kind, unsigned, unsigned>;
    std::map<Key, Values> Available;
    // Parents precede children even after inlining splits an existing block.
    std::vector<BlockId> Order(IR.Blocks.size());
    std::iota(Order.begin(), Order.end(), 0u);
    std::ranges::stable_sort(Order, {}, [&](auto B) { return S.Dom.Depth[B]; });
    for (auto B : Order)
        for (auto V : IR.Blocks[B].Code) {
            auto& N = IR.Nodes[V];
            for (auto& A : N.Inputs)
                A = R.Get(A);
            if (!Guards && (N.Op == K::InlineArgument || N.Op == K::CheckReturn)) {
                auto Input = N.Inputs[0];
                const auto Tag = N.Fact.Tag;
                bool ScalarCopy = (Tag == Bytecode::Kind::Number || Tag == Bytecode::Kind::Byte || Tag == Bytecode::Kind::Bool) &&
                                  N.Fact == IR.Nodes[Input].Fact;
                if (N.Op == K::InlineArgument ? ScalarCopy : ProvenScalarReturn(IR, N.Function, Input)) {
                    R.Map[V] = Input;
                    Drop[V] = true;
                    continue;
                }
            }
            bool IsStore = Store(N.Op);
            bool Memory = N.Op == K::LookupStringSlot || Field(N.Op) || N.Op == K::LoadArrayData || N.Op == K::LoadArrayLen;
            if (Guards != Guard(N.Op)) continue;
            if (Guards && !N.Inputs.empty()) {
                auto Input = N.Inputs.front();
                auto Tag = IR.Nodes[Input].Fact.Tag;
                if ((N.Op == K::GuardNumber && Tag == Bytecode::Kind::Number) ||
                    (N.Op == K::GuardNonNull && Tag == Bytecode::Kind::NonNullClass) ||
                    (N.Op == K::CheckValue && (Tag == Bytecode::Kind::Number || Tag == Bytecode::Kind::Byte ||
                                               Tag == Bytecode::Kind::Bool || Tag == Bytecode::Kind::Null))) {
                    R.Map[V] = Input;
                    Drop[V] = true;
                    continue;
                }
            }
            if (!Guards && !Memory &&
                (Ordered(N) || N.Op == K::Parameter || N.Op == K::EntrySlot || N.Op == K::Projection || N.Op == K::CatchSlot ||
                 N.Op == K::InlineArgument || N.Op == K::InlineLeave))
                continue;
            if (N.Effects & MayCall) continue;
            if (N.Op == K::StoreArrayElem || N.Op == K::GuardCallable) continue;
            auto Inputs = N.Inputs;
            if (Field(N.Op) || N.Op == K::LookupStringSlot || Guards)
                for (auto& A : Inputs)
                    A = Identity(IR, A);
            if (IsStore) Inputs.pop_back();
            auto Op = IsStore ? (N.Op == K::StoreSlot ? K::LoadSlot : K::LoadDynField) : N.Op;
            // Open type expressions may depend on a frame's hidden environment.
            if (N.Op == K::GuardType && !IR.Owner->Types.at(N.Key).IsScalarContract() &&
                IR.Owner->Types.at(N.Key).Kind != TypeKind::DeclRef)
                continue;
            Key Signature{Op,
                          N.Type,
                          N.Key,
                          Inputs,
                          N.Guarded,
                          Memory ? Bytecode::Kind::Dynamic : N.Fact.Tag,
                          Memory ? 0 : N.Fact.Id,
                          Memory ? 0 : N.Fact.Application};
            auto& Candidates = Available[Signature];
            if (!IsStore)
                for (auto It = Candidates.rbegin(); It != Candidates.rend(); ++It) {
                    auto D = *It;
                    if (N.Op == K::LookupStringSlot && S.Loc[D].Block != B) continue;
                    if (!S.Before(D, V) || ((Memory || N.Op == K::GuardShape) && !S.Stable(D, V, N))) continue;
                    auto Replacement = Store(IR.Nodes[D].Op) ? R.Get(IR.Nodes[D].Inputs.back()) : D;
                    if (N.Fact.Tag != Bytecode::Kind::Dynamic && N.Fact.Tag != Bytecode::Kind::Uninit &&
                        IR.Nodes[Replacement].Fact != N.Fact)
                        continue;
                    R.Map[V] = Replacement;
                    Drop[V] = true;
                    break;
                }
            if (!Drop[V]) Candidates.push_back(V);
        }
    R.Apply(IR);
    RemoveNodes(IR, Drop);
}

void Hoist(FunctionIR& IR, IrOptimizationStats& Stats) {
    auto OriginalCount = IR.Blocks.size();
    auto Dom = Dominators(IR);
    for (BlockId Header = 0; Header < OriginalCount; ++Header) {
        std::set<BlockId> Loop{Header}, Outside;
        std::vector<BlockId> Work;
        for (auto P : IR.Blocks[Header].Pred) {
            if (Dom.Dominates(Header, P)) {
                if (Loop.insert(P).second) Work.push_back(P);
            } else
                Outside.insert(P);
        }
        if (Outside.size() != 1 ||
            (Loop.size() == 1 && std::ranges::find(IR.Blocks[Header].Pred, Header) == IR.Blocks[Header].Pred.end()))
            continue;
        while (!Work.empty()) {
            auto B = Work.back();
            Work.pop_back();
            for (auto P : IR.Blocks[B].Pred)
                if (Loop.insert(P).second) Work.push_back(P);
        }
        auto Pre = *Outside.begin();
        auto Incoming = std::ranges::find(IR.Blocks[Pre].End.Edges, Header, &Edge::To);
        if (Incoming == IR.Blocks[Pre].End.Edges.end()) continue;
        auto EntryState = Incoming->State;
        if (IR.Blocks[Pre].End.Edges.size() != 1) {
            auto Forward = *Incoming;
            Pre = static_cast<BlockId>(IR.Blocks.size());
            *Incoming = {Pre, {}, EntryState};
            IrBlock Pad;
            Pad.End = {Exit::Jump, NoId, NoId, {std::move(Forward)}};
            IR.Blocks.push_back(std::move(Pad));
            RebuildLinks(IR);
            Dom = Dominators(IR);
        }
        std::set<ValueId> Variant;
        for (auto B : Loop) {
            auto& C = IR.Blocks[B];
            Variant.insert(C.Params.begin(), C.Params.end());
            Variant.insert(C.Code.begin(), C.Code.end());
        }
        for (auto B : Loop) {
            auto& C = IR.Blocks[B];
            std::erase_if(C.Code, [&](ValueId V) {
                auto& N = IR.Nodes[V];
                if (std::ranges::any_of(N.Inputs, [&](auto A) { return Variant.contains(A); })) return false;
                // Failing the speculative test only materializes the loop entry.
                // The original bytecode decides if/when to throw, after all
                // intervening index checks and side effects.
                if (N.Op == K::GuardNonNull && !N.Speculative && EntryState != NoId && C.Exceptions.empty()) {
                    auto S = IR.States[EntryState];
                    if (S.Function != N.Function || S.Caller != IR.States[N.State].Caller) return false;
                    S.Stage = Phase::BeforeOp;
                    N.Pc = S.Pc;
                    N.State = static_cast<StateId>(IR.States.size());
                    IR.States.push_back(std::move(S));
                    N.Speculative = true;
                    N.Effects = MayDeopt;
                    ++Stats.GuardsHoisted;
                } else if (N.Effects || N.State != NoId || N.Committed != NoId || N.Op == K::Projection ||
                           N.Op == K::CatchSlot || N.Op == K::HomeLoad || N.Op == K::InlineArgument ||
                           N.Op == K::InlineLeave)
                    return false;
                if (N.Memory != Address::None)
                    for (auto L : Loop)
                        for (auto W : IR.Blocks[L].Code)
                            if (Invalidates(IR.Nodes[W], N)) return false;
                Stats.LoadsHoisted += N.Memory != Address::None;
                Variant.erase(V);
                IR.Blocks[Pre].Code.push_back(V);
                return true;
            });
        }
    }
    RebuildLinks(IR);
}

void Canonicalize(FunctionIR& IR) {
    Renames R(IR.Nodes.size());
    for (auto& B : IR.Blocks)
        for (auto V : B.Code) {
            auto& N = IR.Nodes[V];
            if (N.Op == K::Unbox) {
                auto& Box = IR.Nodes[N.Inputs[0]];
                // All Feather F64 producers denote canonical NaNs, including values
                // restored into a frame. Never apply algebraic identities to floats.
                if (Box.Op == K::Box && IR.Nodes[Box.Inputs[0]].Type == N.Type) R.Map[V] = Box.Inputs[0];
            }
        }
    R.Apply(IR);
    SimplifyPhis(IR);
    // States use the representation as a materialization recipe. Box is pure;
    // a scalar need not occupy a root slot until the frame is published.
    for (auto& S : IR.States)
        for (auto& Slot : S.Slots)
            if (!Slot.Home) {
                auto& N = IR.Nodes[Slot.Value];
                if (N.Op == K::Box) Slot.Value = N.Inputs[0];
            }
}
ValueId AddNode(FunctionIR& IR, BlockId B, IrNode N, bool AtEntry = false) {
    auto Id = static_cast<ValueId>(IR.Nodes.size());
    IR.Nodes.push_back(std::move(N));
    auto& Code = IR.Blocks[B].Code;
    if (AtEntry)
        Code.insert(Code.begin(), Id);
    else
        Code.push_back(Id);
    return Id;
}
std::optional<double> FloatLiteral(const FunctionIR& IR, ValueId V) {
    const auto& N = IR.Nodes[V];
    if (N.Op == K::Constant && N.Type == Repr::F64) return std::bit_cast<double>(N.Key);
    return {};
}
// A bottom-tested recurrence with an exact nonnegative entry and a finite
// constant upper bound cannot overflow or encounter -0. The terminating
// increment must itself fit in the binary64 exact-integer range.
std::set<ValueId> LowerCounters(FunctionIR& IR, IrOptimizationStats& Stats) {
    std::set<ValueId> Exact;
    Scope S(IR);
    for (BlockId H = 0; H < IR.Blocks.size(); ++H) {
        auto& Header = IR.Blocks[H];
        BlockId Latch = NoId;
        std::vector<BlockId> Outside;
        for (auto Pred : Header.Pred) {
            if (!S.Dom.Dominates(H,Pred)) Outside.push_back(Pred);
            else if (Latch == NoId) Latch = Pred;
            else { Latch = NoId; break; }
        }
        if (Latch == NoId || Outside.empty()) continue;
        auto& End = IR.Blocks[Latch].End;
        if (End.Kind != Exit::CondBranch || End.Edges[1].To != H || End.Edges[0].To == H) continue;
        auto Test = IR.Nodes[End.Input];
        if (Test.Op != K::F64Cmp || Test.Key != unsigned(Op::Less)) continue;
        auto Limit = FloatLiteral(IR, Test.Inputs[1]);
        if (!Limit || !std::isfinite(*Limit) || *Limit > 9007199254740991.0) continue;
        auto NextId = Test.Inputs[0];
        auto Next = IR.Nodes[NextId];
        if (Next.Op != K::F64Bin || Next.Key != unsigned(Op::Add) || FloatLiteral(IR, Next.Inputs[1]) != 1.0) continue;
        auto Input = IR.Nodes[Next.Inputs[0]];
        if (Input.Op != K::Unbox) continue;
        auto P = std::ranges::find(Header.Params, Input.Inputs[0]);
        if (P == Header.Params.end()) continue;
        auto Col = static_cast<unsigned>(P - Header.Params.begin());
        auto Back = IR.Nodes[End.Edges[1].Args[Col]];
        if (Back.Op != K::Box || Back.Inputs[0] != NextId) continue;
        bool Valid = true;
        for (auto Pre : Outside) {
            auto E = std::ranges::find(IR.Blocks[Pre].End.Edges,H,&Edge::To);
            const auto& Initial = IR.Nodes[E->Args[Col]];
            if (Initial.Op == K::EntrySlot && E->State != NoId) continue;
            auto Start = Initial.Op == K::Box ? FloatLiteral(IR,Initial.Inputs[0]) : std::nullopt;
            if (!Start || !std::isfinite(*Start) || std::signbit(*Start) || std::floor(*Start) != *Start ||
                *Start > 9007199254740991.0) { Valid = false; break; }
        }
        if (!Valid) continue;
        auto Phi = *P;
        auto Src = IR.Nodes[Phi];
        for (auto Pre : Outside) {
            auto E = std::ranges::find(IR.Blocks[Pre].End.Edges,H,&Edge::To);
            auto V = E->Args[Col];
            const auto Initial = IR.Nodes[V];
            if (Initial.Op == K::EntrySlot) {
                auto S = IR.States[E->State];
                S.Stage = Phase::BeforeOp;
                IrNode Check{K::CounterStart,Repr::I64,S.Function,S.Pc,{V}};
                Check.State = static_cast<StateId>(IR.States.size());
                Check.Effects = MayDeopt;
                IR.States.push_back(std::move(S));
                E->Args[Col] = AddNode(IR,Pre,std::move(Check));
            } else {
                auto Start = FloatLiteral(IR,Initial.Inputs[0]).value();
                E->Args[Col] = AddNode(IR,Pre,{K::Constant,Repr::I64,Src.Function,Src.Pc,{},uint64_t(Start)});
            }
        }
        auto One = AddNode(IR,H,{K::Constant,Repr::I64,Src.Function,Src.Pc,{},1},true);
        // Keep the original ValueId for boxed uses and all frame snapshots.
        *P = static_cast<ValueId>(IR.Nodes.size());
        auto Integer = *P;
        IR.Nodes.push_back({K::Phi, Repr::I64, Src.Function, Src.Pc});
        auto AsFloat = AddNode(
            IR, H, {K::I64ToF64, Repr::F64, Src.Function, Src.Pc, {Integer}, 0, {Bytecode::Kind::Number}}, true);
        IR.Nodes[Phi] = {
            K::Box, Repr::Boxed, Src.Function, Src.Pc, {AsFloat}, unsigned(Repr::F64), {Bytecode::Kind::Number}};
        IR.Nodes[Phi].CanonicalNaN = true;
        Header.Code.insert(Header.Code.begin() + 1, Phi);
        auto& Code = IR.Blocks[S.Loc[NextId].Block].Code;
        auto Increment = static_cast<ValueId>(IR.Nodes.size());
        IR.Nodes.push_back({K::I64Bin, Repr::I64, Next.Function, Next.Pc, {Integer, One}, unsigned(Op::Add)});
        Code.insert(std::ranges::find(Code, NextId), Increment);
        IR.Nodes[NextId] = {K::I64ToF64, Repr::F64, Next.Function, Next.Pc, {Increment}, 0, {Bytecode::Kind::Number}};
        End.Edges[1].Args[Col] = Increment;
        ++Stats.IntegerCounters;
        Exact.insert(Integer);
    }
    return Exact;
}

// Preserve numeric representation across joins with a proven number on every
// incoming edge. Box once at the join for any remaining boxed consumers.
void FloatPhis(FunctionIR& IR) {
    for (BlockId B=0; B<IR.Blocks.size(); ++B) {
        auto& Block = IR.Blocks[B];
        for (unsigned J=0; J<Block.Params.size(); ++J) {
            auto Phi = Block.Params[J];
            const auto Source = IR.Nodes[Phi];
            if (Source.Type != Repr::Boxed || Source.Fact.Tag != Bytecode::Kind::Number) continue;
            std::vector<std::pair<BlockId,Edge*>> Incoming;
            bool Numbers = true;
            for (auto Pred : Block.Pred)
                for (auto& E : IR.Blocks[Pred].End.Edges)
                    if (E.To == B) {
                        Numbers &= IR.Nodes[E.Args[J]].Fact.Tag == Bytecode::Kind::Number;
                        Incoming.emplace_back(Pred,&E);
                    }
            if (!Numbers || Incoming.empty()) continue;
            auto Number = static_cast<ValueId>(IR.Nodes.size());
            IR.Nodes.push_back({K::Phi,Repr::F64,Source.Function,Source.Pc,{},Source.Key,Source.Fact});
            Block.Params[J] = Number;
            // Repeated branch edges may name the same predecessor.
            std::set<Edge*> Seen;
            for (auto [Pred,E] : Incoming) {
                if (!Seen.insert(E).second) continue;
                auto V = E->Args[J];
                if (V == Phi) E->Args[J] = Number;
                else if (IR.Nodes[V].Op == K::Box) E->Args[J] = IR.Nodes[V].Inputs.front();
                else E->Args[J] = AddNode(IR,Pred,{K::Unbox,Repr::F64,Source.Function,Source.Pc,{V},0,Source.Fact});
            }
            IR.Nodes[Phi] = {K::Box,Repr::Boxed,Source.Function,Source.Pc,{Number},unsigned(Repr::F64),Source.Fact};
            IR.Nodes[Phi].CanonicalNaN = true;
            Block.Code.insert(Block.Code.begin(),Phi);
        }
    }
}

void SimplifyBounds(FunctionIR& IR, const std::set<ValueId>& Exact) {
    Scope S(IR);
    Renames R(IR.Nodes.size());
    std::vector<bool> Drop(IR.Nodes.size());
    // Results of checked conversions are exact. Range checks must use the
    // same length SSA value, including its memory epoch, on the taken edge.
    auto Nonnegative = [&](ValueId V) {
        auto& N = IR.Nodes[V];
        if (N.Op == K::Constant) return int64_t(N.Key) >= 0;
        return Exact.contains(V);
    };
    for (auto& B : IR.Blocks)
        for (auto V : B.Code) {
            auto& N = IR.Nodes[V];
            if (N.Op != K::F64ToI64Checked) continue;
            auto& A = IR.Nodes[N.Inputs[0]];
            if (A.Op == K::I64ToF64 && Nonnegative(A.Inputs[0]) && IR.Nodes[A.Inputs[0]].Op == K::Phi) {
                R.Map[V] = A.Inputs[0];
                Drop[V] = true;
            }
        }
    R.Apply(IR);
    for (BlockId B = 0; B < IR.Blocks.size(); ++B)
        for (auto V : IR.Blocks[B].Code) {
            auto& N = IR.Nodes[V];
            if (N.Op != K::GuardBounds || !Nonnegative(N.Inputs[0])) continue;
            for (auto& C : IR.Blocks) {
                auto& T = C.End;
                if (T.Kind != Exit::CondBranch || IR.Blocks[T.Edges[1].To].Pred.size() != 1 ||
                    !S.Dom.Dominates(T.Edges[1].To, B))
                    continue;
                auto& Cmp = IR.Nodes[T.Input];
                if (Cmp.Key != unsigned(Op::Less)) continue;
                if (Cmp.Op == K::I64Cmp && Cmp.Inputs == N.Inputs) Drop[V] = true;
                if (Cmp.Op == K::F64Cmp) {
                    auto& L = IR.Nodes[Cmp.Inputs[0]];
                    auto& Len = IR.Nodes[Cmp.Inputs[1]];
                    if (L.Op == K::I64ToF64 && Len.Op == K::I64ToF64 && L.Inputs[0] == N.Inputs[0] &&
                        Len.Inputs[0] == N.Inputs[1])
                        Drop[V] = true;
                }
            }
        }
    RemoveNodes(IR, Drop);
}
} // namespace
void PackIr(FunctionIR& IR, bool EliminateDead) {
    std::vector<bool> Live(IR.Nodes.size()), StateLive(IR.States.size());
    std::vector<Values> Incoming(IR.Nodes.size());
    Values Work;
    auto Use = [&](ValueId V) {
        if (V != NoId && !Live[V]) {
            Live[V] = true;
            Work.push_back(V);
        }
    };
    auto State = [&](StateId S) {
        while (S != NoId && !StateLive[S]) {
            StateLive[S] = true;
            for (auto& Slot : IR.States[S].Slots)
                Use(Slot.Value);
            for (auto A : IR.States[S].Arguments)
                Use(A);
            S = IR.States[S].Caller;
        }
    };
    for (auto& B : IR.Blocks) {
        if (!EliminateDead)
            for (auto P : B.Params)
                Use(P);
        for (auto V : B.Code)
            if (!EliminateDead || IR.Nodes[V].Effects || IR.Nodes[V].Committed != NoId) Use(V);
        for (auto& E : B.End.Edges) {
            State(E.State);
            auto& Params = IR.Blocks[E.To].Params;
            for (unsigned J = 0; J < Params.size(); ++J)
                Incoming[Params[J]].push_back(E.Args[J]);
        }
        Use(B.End.Input);
        State(B.End.State);
        for (auto& E : B.Exceptions)
            State(E.State);
    }
    while (!Work.empty()) {
        auto V = Work.back();
        Work.pop_back();
        auto& N = IR.Nodes[V];
        for (auto A : N.Inputs)
            Use(A);
        for (auto A : Incoming[V])
            Use(A);
        State(N.State);
        State(N.Committed);
    }
    Values Map(Live.size(), NoId), States(StateLive.size(), NoId);
    std::vector<IrNode> Nodes;
    std::vector<FrameState> Kept;
    for (ValueId V = 0; V < Live.size(); ++V)
        if (Live[V]) {
            Map[V] = static_cast<ValueId>(Nodes.size());
            Nodes.push_back(std::move(IR.Nodes[V]));
        }
    for (StateId S = 0; S < StateLive.size(); ++S)
        if (StateLive[S]) {
            States[S] = static_cast<StateId>(Kept.size());
            Kept.push_back(std::move(IR.States[S]));
        }
    auto Remap = [](auto& Map, auto& Id) {
        if (Id != NoId) Id = Map.at(Id);
    };
    for (auto& N : Nodes) {
        for (auto& A : N.Inputs)
            Remap(Map, A);
        Remap(States, N.State);
        Remap(States, N.Committed);
    }
    for (auto& S : Kept) {
        Remap(States, S.Caller);
        for (auto& Slot : S.Slots)
            Remap(Map, Slot.Value);
        for (auto& A : S.Arguments)
            Remap(Map, A);
    }
    for (auto& B : IR.Blocks)
        for (auto& E : B.End.Edges) {
            Values KeptArgs;
            auto& Params = IR.Blocks[E.To].Params;
            for (unsigned J = 0; J < Params.size(); ++J)
                if (Live[Params[J]]) KeptArgs.push_back(Map[E.Args[J]]);
            E.Args = std::move(KeptArgs);
        }
    for (auto& B : IR.Blocks) {
        std::erase_if(B.Code, [&](auto V) { return !Live[V]; });
        std::erase_if(B.Params, [&](auto V) { return !Live[V]; });
        for (auto& V : B.Code)
            Remap(Map, V);
        for (auto& V : B.Params)
            Remap(Map, V);
        Remap(Map, B.End.Input);
        Remap(States, B.End.State);
        for (auto& E : B.End.Edges)
            Remap(States, E.State);
        for (auto& E : B.Exceptions) {
            Remap(Map, E.Site);
            Remap(States, E.State);
        }
    }
    IR.Nodes = std::move(Nodes);
    IR.States = std::move(Kept);
    RebuildLinks(IR);
}
IrOptimizationStats OptimizeIr(FunctionIR& IR, const IrProfile& Profile) {
    IrOptimizationStats Stats;
    VerifyIr(IR);
    SimplifyPhis(IR);
    Inline(IR, Profile, Stats);
    PruneBlocks(IR);
    SimplifyPhis(IR);
    NumberValues(IR, false);
    Hoist(IR, Stats);
    NumberValues(IR, true);
    PruneBlocks(IR);
    Canonicalize(IR);
    auto Exact = LowerCounters(IR, Stats);
    FloatPhis(IR);
    Canonicalize(IR);
    SimplifyBounds(IR, Exact);
    NumberValues(IR, false);
    PackIr(IR, true);
    ComputeRoots(IR);
    VerifyIr(IR);
    return Stats;
}
} // namespace Feather::Codegen
