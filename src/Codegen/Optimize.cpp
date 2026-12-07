#include "IrInternal.h"
#include "../ForeignAbi.hpp"
#include "../Bytecode/Instruction.h"
#include "../Vm/NumericBinary.hpp"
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
            for (auto& Slot : S.Slots) {
                Slot.Value = Get(Slot.Value);
                Slot.Present = Get(Slot.Present);
            }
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
        for (auto& Slot : S.Slots) {
            if (!Slot.Home) Slot.Value = Map[Slot.Value];
            if (Slot.Present != NoId) Slot.Present = Map[Slot.Present];
        }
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
            auto Inputs = CallArguments(IR, N);
            Values Args(Inputs.begin(), Inputs.end());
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

// Predict a script field read when the same SSA receiver also has a guarded
// field write. Each read tests its own cache. Read and write identities stay
// distinct because only a write site establishes the store contract.
void SpecializeScriptReads(FunctionIR& IR) {
    std::set<ValueId> Receivers;
    for (const auto& N : IR.Nodes)
        if (N.Op == K::StoreDynField && N.Guarded) Receivers.insert(Identity(IR, N.Inputs[0]));
    if (Receivers.empty()) return;
    for (auto& B : IR.Blocks) {
        Values Code;
        for (auto V : B.Code) {
            auto& N = IR.Nodes[V];
            if (N.Op == K::LoadDynField && !N.Guarded && Receivers.contains(Identity(IR, N.Inputs[0]))) {
                const auto& I = BodyOf(IR, N.Function).Code[N.Pc];
                auto Key = (uint64_t(N.Function) << 32) | (uint64_t(I.BC.C) << 1);
                IrNode Guard{K::GuardShape, Repr::Boxed, N.Function, N.Pc, N.Inputs, Key};
                Guard.State = N.State;
                Guard.Effects = RequiredEffects(Guard, I);
                N.Guarded = true;
                N.Binding = Key;
                N.Effects = RequiredEffects(N, I);
                N.Inputs[0] = ValueId(IR.Nodes.size());
                Code.push_back(N.Inputs[0]);
                IR.Nodes.push_back(std::move(Guard));
            }
            Code.push_back(V);
        }
        B.Code = std::move(Code);
    }
    RebuildLinks(IR);
}

bool Guard(K O) {
    return O == K::GuardBuffer || O == K::GuardString || O == K::GuardNumber || O == K::GuardType || O == K::GuardBounds || O == K::GuardShape ||
           O == K::GuardNonNull || O == K::CheckValue || O == K::F64ToI64Checked || O == K::CounterStart;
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
            bool Memory = N.Op == K::LookupStringSlot || Field(N.Op) || N.Op == K::LoadFieldBase ||
                          N.Op == K::LoadArrayData || N.Op == K::LoadArrayLen;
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
            if (Field(N.Op) || N.Op == K::LoadFieldBase || N.Op == K::LookupStringSlot || Guards)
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
                    if (N.Op == K::GuardShape) {
                        const auto& Prior = IR.Nodes[D];
                        const auto& PreviousSite = BodyOf(IR, Prior.Function).Code[Prior.Pc];
                        const auto& Site = BodyOf(IR, N.Function).Code[N.Pc];
                        // A field cache also supplies the slot and a write site's contract.
                        auto FieldSite = [](Feather::Op O) { return O == Op::GetField || O == Op::SetField; };
                        if ((FieldSite(PreviousSite.Code) || FieldSite(Site.Code)) &&
                            (PreviousSite.Code != Site.Code || PreviousSite.BC.C != Site.BC.C)) continue;
                    }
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
        if (Outside.empty() ||
            (Loop.size() == 1 && std::ranges::find(IR.Blocks[Header].Pred, Header) == IR.Blocks[Header].Pred.end()))
            continue;
        while (!Work.empty()) {
            auto B = Work.back();
            Work.pop_back();
            for (auto P : IR.Blocks[B].Pred)
                if (Loop.insert(P).second) Work.push_back(P);
        }
        if (Outside.size() > 1) {
            // Native loop entries bypass the source preheader. Resolve the same
            // symbol on every external edge and carry it around the backedge.
            const auto& Pred = IR.Blocks[Header].Pred;
            if (IR.Blocks[Header].CatchPc != NoId || std::set<BlockId>(Pred.begin(), Pred.end()).size() != Pred.size())
                continue;
            for (auto B : Loop) {
                Values Code;
                for (auto V : IR.Blocks[B].Code)
                    if (IR.Nodes[V].Op == K::ResolveForeign) Code.push_back(V);
                for (auto V : Code) {
                    auto Target = IR.Nodes[V];
                    auto CanMove = [&](BlockId P) {
                        auto& Edges = IR.Blocks[P].End.Edges;
                        auto E = std::ranges::find(Edges, Header, &Edge::To);
                        return E != Edges.end() && E->State != NoId &&
                               IR.States[E->State].Function == Target.Function &&
                               IR.States[E->State].Caller == IR.States[Target.State].Caller;
                    };
                    if (!std::ranges::all_of(Outside, CanMove)) continue;
                    for (auto P : IR.Blocks[Header].Pred) {
                        for (auto& E : IR.Blocks[P].End.Edges) {
                            if (E.To != Header) continue;
                            if (!Outside.contains(P)) { E.Args.push_back(V); continue; }
                            auto S = IR.States[E.State];
                            S.Stage = Phase::BeforeOp;
                            Target.State = StateId(IR.States.size());
                            Target.Pc = S.Pc;
                            Target.Speculative = true;
                            IR.States.push_back(std::move(S));
                            auto Id = ValueId(IR.Nodes.size());
                            IR.Nodes.push_back(Target);
                            E.Args.push_back(Id);
                            if (IR.Blocks[P].End.Edges.size() == 1) IR.Blocks[P].Code.push_back(Id);
                            else {
                                IrBlock Pad;
                                Pad.Code.push_back(Id);
                                Pad.End = {Exit::Jump, NoId, NoId, {E}};
                                E = {BlockId(IR.Blocks.size()), {}, E.State};
                                IR.Blocks.push_back(std::move(Pad));
                            }
                        }
                    }
                    std::erase(IR.Blocks[B].Code, V);
                    IR.Blocks[Header].Params.push_back(V);
                    IR.Nodes[V] = {K::Phi, Repr::Ptr, Target.Function, Target.Pc, {}, Target.Key};
                    ++Stats.GuardsHoisted;
                    RebuildLinks(IR);
                    Dom = Dominators(IR);
                    Outside.clear();
                    for (auto P : IR.Blocks[Header].Pred)
                        if (!Dom.Dominates(Header, P)) Outside.insert(P);
                }
            }
            continue;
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
                if ((N.Op == K::GuardNonNull || N.Op == K::ResolveForeign) && !N.Speculative && EntryState != NoId && C.Exceptions.empty()) {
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
    auto Scalar = [&](ValueId V) {
        const auto& N = IR.Nodes[V];
        return N.Op == K::Box ? N.Inputs.front() : V;
    };
    for (auto& S : IR.States) {
        for (auto& Slot : S.Slots)
            if (!Slot.Home) Slot.Value = Scalar(Slot.Value);
        for (auto& V : S.Arguments) V = Scalar(V);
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
constexpr int64_t MaxExact = INT64_C(1) << 53;
struct IntegerRange { int64_t Min, Max; };
using IntegerRanges = std::map<ValueId, IntegerRange>;

ValueId GuardInteger(FunctionIR& IR, BlockId Pre, const Edge& E, ValueId Input, IntegerRange Range) {
    auto State = IR.States.at(E.State);
    State.Stage = Phase::BeforeOp;
    auto Lower = AddNode(IR, Pre, {K::Constant, Repr::I64, State.Function, State.Pc, {}, uint64_t(Range.Min)});
    IrNode Check{K::CounterStart, Repr::I64, State.Function, State.Pc, {Input, Lower}, uint64_t(Range.Max)};
    Check.State = static_cast<StateId>(IR.States.size());
    Check.Effects = MayDeopt;
    IR.States.push_back(std::move(State));
    return AddNode(IR, Pre, std::move(Check));
}

// A bottom-tested recurrence with an exact nonnegative entry and a finite
// constant upper bound cannot overflow or encounter -0. The terminating
// increment must itself fit in the binary64 exact-integer range.
IntegerRanges LowerCounters(FunctionIR& IR, IrOptimizationStats& Stats) {
    IntegerRanges Exact;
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
        if (Next.Op != K::F64Bin || Next.Key != unsigned(Op::Add)) continue;
        auto Step = FloatLiteral(IR, Next.Inputs[1]);
        if (!Step || !(*Step >= 1 && *Step < MaxExact) || std::floor(*Step) != *Step ||
            std::ceil(*Limit) > MaxExact - int64_t(*Step)) continue;
        auto Input = IR.Nodes[Next.Inputs[0]];
        if (Input.Op != K::Unbox) continue;
        auto P = std::ranges::find(Header.Params, Input.Inputs[0]);
        if (P == Header.Params.end()) continue;
        auto Col = static_cast<unsigned>(P - Header.Params.begin());
        auto Back = IR.Nodes[End.Edges[1].Args[Col]];
        if (Back.Op != K::Box || Back.Inputs[0] != NextId) continue;
        bool Valid = true;
        int64_t MinStart = MaxExact, MaxStart = 0;
        for (auto Pre : Outside) {
            auto E = std::ranges::find(IR.Blocks[Pre].End.Edges,H,&Edge::To);
            const auto& Initial = IR.Nodes[E->Args[Col]];
            if (Initial.Op == K::EntrySlot && E->State != NoId) continue;
            auto Start = Initial.Op == K::Box ? FloatLiteral(IR,Initial.Inputs[0]) : std::nullopt;
            if (!Start || !std::isfinite(*Start) || std::signbit(*Start) || std::floor(*Start) != *Start ||
                *Start > MaxExact - int64_t(*Step)) { Valid = false; break; }
            MinStart = std::min(MinStart, int64_t(*Start));
            MaxStart = std::max(MaxStart, int64_t(*Start));
        }
        if (!Valid || MinStart == MaxExact) continue;
        IntegerRange Range{MinStart, std::max(MaxStart, int64_t(std::max(0., std::ceil(*Limit))))};
        auto Phi = *P;
        auto Src = IR.Nodes[Phi];
        for (auto Pre : Outside) {
            auto E = std::ranges::find(IR.Blocks[Pre].End.Edges,H,&Edge::To);
            auto V = E->Args[Col];
            const auto Initial = IR.Nodes[V];
            if (Initial.Op == K::EntrySlot) {
                E->Args[Col] = GuardInteger(IR, Pre, *E, V, Range);
            } else {
                auto Start = FloatLiteral(IR,Initial.Inputs[0]).value();
                E->Args[Col] = AddNode(IR,Pre,{K::Constant,Repr::I64,Src.Function,Src.Pc,{},uint64_t(Start)});
            }
        }
        auto Stride = AddNode(IR,H,{K::Constant,Repr::I64,Src.Function,Src.Pc,{},uint64_t(*Step)},true);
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
        IR.Nodes.push_back({K::I64Bin, Repr::I64, Next.Function, Next.Pc, {Integer, Stride}, unsigned(Op::Add)});
        Code.insert(std::ranges::find(Code, NextId), Increment);
        IR.Nodes[NextId] = {K::I64ToF64, Repr::F64, Next.Function, Next.Pc, {Increment}, 0, {Bytecode::Kind::Number}};
        End.Edges[1].Args[Col] = Increment;
        ++Stats.IntegerCounters;
        Exact[Integer] = Range;
        Exact[Increment] = {Range.Min + int64_t(*Step), Range.Max + int64_t(*Step)};
    }
    return Exact;
}

// Infer numeric representation through cycles of block arguments. A single
// incoming non-number invalidates every dependent join. The original ID stays
// a Box for real boxed consumers and becomes a scalar recipe in frame states.
void FloatPhis(FunctionIR& IR) {
    using IncomingEdge = std::pair<BlockId, Edge*>;
    std::vector<std::vector<IncomingEdge>> Incoming(IR.Blocks.size());
    std::vector<Values> Users(IR.Nodes.size());
    std::vector<bool> Numeric(IR.Nodes.size());
    Values Unknown;
    for (auto& B : IR.Blocks)
        for (auto P : B.Params) Numeric[P] = IR.Nodes[P].Type == Repr::Boxed;
    for (BlockId B = 0; B < IR.Blocks.size(); ++B)
        for (auto& E : IR.Blocks[B].End.Edges) {
            Incoming[E.To].emplace_back(B, &E);
            for (size_t J = 0; J < E.Args.size(); ++J) {
                auto P = IR.Blocks[E.To].Params[J], V = E.Args[J];
                if (!Numeric[P] || IR.Nodes[V].Fact.Tag == Bytecode::Kind::Number) continue;
                if (IR.Nodes[V].Op == K::Phi && IR.Nodes[V].Type == Repr::Boxed)
                    Users[V].push_back(P);
                else Unknown.push_back(P);
            }
        }
    while (!Unknown.empty()) {
        auto P = Unknown.back();
        Unknown.pop_back();
        if (!Numeric[P]) continue;
        Numeric[P] = false;
        Unknown.insert(Unknown.end(), Users[P].begin(), Users[P].end());
    }
    const Bytecode::Fact Number{Bytecode::Kind::Number};
    const auto OriginalCount = IR.Nodes.size();
    Values Scalar(OriginalCount, NoId);
    for (auto& B : IR.Blocks)
        for (auto& P : B.Params) {
            if (!Numeric[P]) continue;
            auto N = IR.Nodes[P];
            auto V = static_cast<ValueId>(IR.Nodes.size());
            IR.Nodes.push_back({K::Phi, Repr::F64, N.Function, N.Pc, {}, N.Key, Number});
            IR.Nodes[P] = {K::Box, Repr::Boxed, N.Function, N.Pc, {V}, unsigned(Repr::F64), Number};
            IR.Nodes[P].CanonicalNaN = true;
            B.Code.insert(B.Code.begin(), P);
            Scalar[P] = V;
            P = V;
        }
    for (BlockId B = 0; B < IR.Blocks.size(); ++B)
        for (auto [Pred, E] : Incoming[B])
            for (size_t J = 0; J < E->Args.size(); ++J) {
                auto P = IR.Blocks[B].Params[J];
                if (P < OriginalCount) continue; // An unchanged parameter has its original edge representation.
                auto& V = E->Args[J];
                if (Scalar[V] != NoId) V = Scalar[V];
                else if (IR.Nodes[V].Op == K::Box) V = IR.Nodes[V].Inputs.front();
                else {
                    auto N = IR.Nodes[P];
                    V = AddNode(IR, Pred, {K::Unbox, Repr::F64, N.Function, N.Pc, {V}, 0, Number});
                }
            }
}

// An uninitialized VM temporary is null on the entry edge and numeric on a
// later edge. Keep the payload and its presence separate until publication.
void LowerRecoveryPhis(FunctionIR& IR) {
    std::vector<bool> Executed(IR.Nodes.size());
    std::vector<std::vector<std::pair<BlockId, Edge*>>> Incoming(IR.Blocks.size());
    for (auto& N : IR.Nodes)
        for (auto V : N.Inputs) Executed[V] = true;
    for (BlockId B = 0; B < IR.Blocks.size(); ++B) {
        auto& T = IR.Blocks[B].End;
        if (T.Input != NoId) Executed[T.Input] = true;
        for (auto& E : T.Edges) {
            Incoming[E.To].emplace_back(B, &E);
            for (auto V : E.Args) Executed[V] = true;
        }
    }
    std::vector<ValueId> Presence(IR.Nodes.size(), NoId);
    for (auto& S : IR.States)
        for (auto V : S.Arguments) Executed[V] = true;
    for (BlockId B = 0; B < IR.Blocks.size(); ++B) {
        auto& Params = IR.Blocks[B].Params;
        std::map<std::vector<bool>, ValueId> Masks;
        auto Count = Params.size();
        for (unsigned J = 0; J < Count; ++J) {
            auto Phi = Params[J];
            auto N = IR.Nodes[Phi];
            if (Executed[Phi] || N.Type != Repr::Boxed) continue;
            std::vector<bool> Mask;
            for (auto [Pred, E] : Incoming[B]) {
                auto& Arg = IR.Nodes[E->Args[J]];
                bool Number = Arg.Op == K::Box && IR.Nodes[Arg.Inputs[0]].Type == Repr::F64;
                if (!Number && Arg.Op != K::Null && Arg.Op != K::Absent) break;
                Mask.push_back(Number);
            }
            if (Mask.size() != Incoming[B].size() || std::ranges::find(Mask, true) == Mask.end()) continue;
            bool Optional = std::ranges::find(Mask, false) != Mask.end();
            bool NewMask = Optional && !Masks.contains(Mask);
            if (NewMask) {
                Masks[Mask] = static_cast<ValueId>(IR.Nodes.size());
                Params.push_back(Masks[Mask]);
                IR.Nodes.push_back({K::Phi, Repr::Bool, N.Function, N.Pc, {}, 0, {Bytecode::Kind::Bool}});
            }
            IR.Nodes[Phi].Type = Repr::F64;
            IR.Nodes[Phi].Fact = {Bytecode::Kind::Number};
            if (Optional) Presence[Phi] = Masks.at(Mask);
            for (unsigned I = 0; I < Mask.size(); ++I) {
                auto [Pred, E] = Incoming[B][I];
                E->Args[J] = Mask[I] ? IR.Nodes[E->Args[J]].Inputs[0] :
                    AddNode(IR, Pred, {K::Constant, Repr::F64, N.Function, N.Pc, {}, 0, {Bytecode::Kind::Number}});
                if (NewMask)
                    E->Args.push_back(AddNode(IR, Pred, {K::Constant, Repr::Bool, N.Function, N.Pc, {},
                                                          uint64_t(Mask[I]), {Bytecode::Kind::Bool}}));
            }
        }
    }
    for (auto& S : IR.States)
        for (auto& Slot : S.Slots)
            if (!Slot.Home) Slot.Present = Presence[Slot.Value];
}

// A top-tested loop can admit a runtime seed, limit and positive invariant
// stride. Restrict each to half the exact range on entry: even the last sum
// is exact. Entry misses reconstruct the untouched loop header.
void LowerAffineLoops(FunctionIR& IR, IntegerRanges& Exact, IrOptimizationStats& Stats) {
    constexpr int64_t Half = MaxExact / 2 - 1;
    Scope S(IR);
    for (BlockId H = 0; H < IR.Blocks.size(); ++H) {
        auto& Header = IR.Blocks[H];
        if (Header.End.Kind != Exit::CondBranch || Header.Pred.size() != 2) continue;
        auto TestId = Header.End.Input;
        const auto Test = IR.Nodes[TestId];
        if (Test.Op != K::F64Cmp || S.Loc[TestId].Block != H ||
            (Test.Key != unsigned(Op::Less) && Test.Key != unsigned(Op::LessEqual))) continue;
        auto Pre = Header.Pred[0], Latch = Header.Pred[1];
        if (S.Dom.Dominates(H, Pre)) std::swap(Pre, Latch);
        if (S.Dom.Dominates(H, Pre) || !S.Dom.Dominates(H, Latch) ||
            IR.Blocks[Pre].End.Edges.size() != 1 || IR.Blocks[Latch].End.Edges.size() != 1) continue;
        auto& Entry = IR.Blocks[Pre].End.Edges[0];
        auto& Back = IR.Blocks[Latch].End.Edges[0];
        auto Body = Header.End.Edges[1].To;
        if (Entry.State == NoId || Entry.To != H || Back.To != H || IR.Blocks[Body].Pred.size() != 1 ||
            !S.Dom.Dominates(Body, Latch)) continue;
        auto Counter = Test.Inputs[0], Limit = Test.Inputs[1];
        auto P = std::ranges::find(Header.Params, Counter);
        if (P == Header.Params.end()) continue;
        auto Col = size_t(P - Header.Params.begin());
        const auto Next = IR.Nodes[Back.Args[Col]];
        if (Next.Op != K::F64Bin || Next.Key != unsigned(Op::Add) || Next.Inputs[0] != Counter ||
            !S.Dom.Dominates(Body, S.Loc[Back.Args[Col]].Block)) continue;
        auto Step = Next.Inputs[1];
        auto Invariant = [&](ValueId V, int64_t Min) {
            if (auto K = FloatLiteral(IR, V))
                return !std::signbit(*K) && *K >= Min && *K <= Half && std::floor(*K) == *K;
            return V < S.Loc.size() && S.Dom.Dominates(S.Loc[V].Block, Pre) &&
                   IR.Blocks[S.Loc[V].Block].Exceptions.empty();
        };
        if (!Invariant(Step, 1) || !Invariant(Limit, 0) || !Invariant(Entry.Args[Col], 0)) continue;
        auto AtEntry = [&](ValueId V, int64_t Min) {
            if (auto Number = FloatLiteral(IR, V))
                return AddNode(IR, Pre, {K::Constant, Repr::I64, Test.Function, Test.Pc, {}, uint64_t(*Number)});
            return GuardInteger(IR, Pre, Entry, V, {Min, Half});
        };
        auto Stride = AtEntry(Step, 1), Bound = AtEntry(Limit, 0), Initial = AtEntry(Entry.Args[Col], 0);
        const auto Unit = FloatLiteral(IR, Step) == 1.0;
        // A secondary cursor can advance by one on either arm, at most once
        // per iteration of the controlling unit-stride loop.
        for (size_t J = 0; J < Header.Params.size(); ++J) {
            auto Phi = Header.Params[J];
            if (IR.Nodes[Phi].Type != Repr::F64 || (J != Col && !Unit) || !Invariant(Entry.Args[J], 0)) continue;
            std::map<ValueId, bool> Family;
            std::map<std::pair<ValueId, bool>, bool> Proved;
            auto Trace = [&](auto& Self, ValueId V, bool CanAdd) -> bool {
                if (V == Phi) return true;
                if (V >= S.Loc.size() || !S.Dom.Dominates(Body, S.Loc[V].Block)) return false;
                auto [Proof, New] = Proved.try_emplace({V, CanAdd}, false);
                if (!New) return Proof->second;
                const auto& N = IR.Nodes[V];
                if (N.Op == K::F64Bin && N.Key == unsigned(Op::Add) && CanAdd &&
                    (J == Col ? N.Inputs[1] == Step : FloatLiteral(IR, N.Inputs[1]) == 1.0)) {
                    if (!Self(Self, N.Inputs[0], false)) return false;
                    Family[V] = true;
                    Proof->second = true;
                    return true;
                }
                if (N.Op != K::Phi || N.Type != Repr::F64) return false;
                auto B = S.Loc[V].Block;
                const auto& Block = IR.Blocks[B];
                auto Pos = std::ranges::find(Block.Params, V) - Block.Params.begin();
                // Only acyclic joins dominated by the body entry participate.
                for (auto Pred : Block.Pred) {
                    if (S.Dom.Dominates(B, Pred)) return false;
                    for (auto& E : IR.Blocks[Pred].End.Edges)
                        if (E.To == B && !Self(Self, E.Args[Pos], CanAdd)) return false;
                }
                Family[V] = false;
                Proof->second = true;
                return true;
            };
            if (!Trace(Trace, Back.Args[J], true) || Family.empty()) continue;
            Family[Phi] = false;
            std::map<ValueId, ValueId> Integer;
            for (auto [V, Add] : Family) {
                auto N = IR.Nodes[V];
                Integer[V] = static_cast<ValueId>(IR.Nodes.size());
                IR.Nodes.push_back({Add ? K::I64Bin : K::Phi, Repr::I64, N.Function, N.Pc});
                auto Upper = MaxExact;
                if (J == Col) {
                    auto Seed = FloatLiteral(IR, Entry.Args[J]);
                    auto Bound = FloatLiteral(IR, Limit);
                    auto Stride = FloatLiteral(IR, Step);
                    if (Seed && Bound && Stride)
                        Upper = std::max(int64_t(*Seed), int64_t(*Bound) + int64_t(*Stride));
                }
                Exact[Integer[V]] = {0, Upper};
            }
            auto Seed = J == Col ? Initial : AtEntry(Entry.Args[J], 0);
            for (auto [V, Add] : Family) {
                auto Id = Integer.at(V);
                auto& Block = IR.Blocks[S.Loc[V].Block];
                auto N = IR.Nodes[V];
                if (Add) {
                    IR.Nodes[Id].Inputs = {Integer.at(N.Inputs[0]), Stride};
                    IR.Nodes[Id].Key = unsigned(Op::Add);
                    Block.Code.insert(std::ranges::find(Block.Code, V), Id);
                } else {
                    auto Param = std::ranges::find(Block.Params, V);
                    auto Index = Param - Block.Params.begin();
                    *Param = Id;
                    for (auto Pred : Block.Pred)
                        for (auto& E : IR.Blocks[Pred].End.Edges)
                            if (E.To == S.Loc[V].Block)
                                E.Args[Index] = &E == &Entry ? Seed : Integer.at(E.Args[Index]);
                    Block.Code.insert(Block.Code.begin(), V);
                }
                IR.Nodes[V] = {K::I64ToF64, Repr::F64, N.Function, N.Pc, {Id}, 0, {Bytecode::Kind::Number}};
            }
            if (J == Col) {
                auto& Compare = IR.Nodes[TestId];
                Compare.Op = K::I64Cmp;
                Compare.Inputs = {Integer.at(Phi), Bound};
            }
            ++Stats.IntegerCounters;
        }
    }
}

void SimplifyBitwise(FunctionIR& IR, IntegerRanges& Exact) {
    Renames R(IR.Nodes.size());
    for (auto& Block : IR.Blocks) {
        for (auto V : Block.Code) {
            auto& N = IR.Nodes[V];
            if (N.Op == K::ToIntegerBits) {
                auto Input = N.Inputs.front();
                const auto& Source = IR.Nodes[Input];
                if (auto Literal = FloatLiteral(IR, Input)) {
                    N = {K::Constant, Repr::I64, N.Function, N.Pc, {}, IntegerBits(*Literal)};
                } else if (Source.Op == K::ByteToF64 || Source.Op == K::I64ToF64) {
                    auto Id = Source.Inputs[0];
                    const auto& Producer = IR.Nodes[Id];
                    bool Signed32 = Producer.Op == K::I64Bin && Producer.Key >= unsigned(Op::BitAnd) &&
                                    Producer.Key <= unsigned(Op::ShiftRight);
                    if (Source.Op == K::ByteToF64 || Signed32 || Exact.contains(Id)) R.Map[V] = Id;
                }
            } else if (N.Op == K::ByteToF64) {
                Exact[N.Inputs[0]] = {0, 255};
            } else if (N.Op == K::I64Bin && N.Key == unsigned(Op::BitAnd)) {
                for (auto Id : N.Inputs) {
                    const auto& Mask = IR.Nodes[Id];
                    if (Mask.Op == K::Constant && Mask.Key <= INT32_MAX) Exact[V] = {0, int64_t(Mask.Key)};
                }
            }
        }
    }
    R.Apply(IR);
}

void LowerOffsets(FunctionIR& IR, IntegerRanges& Exact) {
    for (auto& B : IR.Blocks) {
        Values Code;
        for (auto V : B.Code) {
            const auto N = IR.Nodes[V];
            if (N.Op == K::F64Bin) {
                auto OpCode = static_cast<Op>(N.Key);
                const auto& L = IR.Nodes[N.Inputs[0]];
                const auto& R = IR.Nodes[N.Inputs[1]];
                auto C = FloatLiteral(IR, N.Inputs[1]);
                if (L.Op == K::I64ToF64 && Exact.contains(L.Inputs[0])) {
                    auto Left = L.Inputs[0];
                    auto Range = Exact.at(Left);
                    ValueId Right = NoId;
                    int64_t Imm = 0;
                    if ((OpCode == Op::Add || OpCode == Op::Sub) && C &&
                        std::abs(*C) <= MaxExact && std::trunc(*C) == *C) {
                        Imm = int64_t(*C);
                        auto Delta = OpCode == Op::Add ? Imm : -Imm;
                        Range = {Range.Min + Delta, Range.Max + Delta};
                    } else if (OpCode == Op::Add && R.Op == K::I64ToF64 && Exact.contains(R.Inputs[0])) {
                        Right = R.Inputs[0];
                        auto Offset = Exact.at(Right);
                        Range = {Range.Min + Offset.Min, Range.Max + Offset.Max};
                    } else if (OpCode == Op::Mod && C && *C >= 1 && *C <= 0x1p31 &&
                               std::trunc(*C) == *C && std::has_single_bit(uint64_t(*C))) {
                        // BitAnd produces a signed 32-bit result. This mask clears its sign bit.
                        OpCode = Op::BitAnd;
                        Imm = int64_t(*C) - 1;
                        Range = {0, std::min(Range.Max, Imm)};
                    } else {
                        Code.push_back(V);
                        continue;
                    }
                    if (Range.Min >= 0 && Range.Max <= MaxExact) {
                        if (Right == NoId) {
                            Right = ValueId(IR.Nodes.size());
                            IR.Nodes.push_back({K::Constant, Repr::I64, N.Function, N.Pc, {}, uint64_t(Imm)});
                            Code.push_back(Right);
                        }
                        auto Result = ValueId(IR.Nodes.size());
                        IR.Nodes.push_back({K::I64Bin, Repr::I64, N.Function, N.Pc, {Left, Right}, unsigned(OpCode)});
                        Code.push_back(Result);
                        Exact[Result] = Range;
                        IR.Nodes[V] = {K::I64ToF64, Repr::F64, N.Function, N.Pc, {Result}, 0, {Bytecode::Kind::Number}};
                    }
                }
            }
            Code.push_back(V);
        }
        B.Code = std::move(Code);
    }
}

void LowerForeignIntegers(FunctionIR& IR, const IntegerRanges& Exact) {
    for (auto& Block : IR.Blocks) {
        Values Code;
        for (auto V : Block.Code) {
            if (IR.Nodes[V].Op == K::CallForeign) {
                auto Sig = Foreign::ParseSignature(IR.Owner->Constants[IR.Nodes[V].Key].Text);
                if (IR.Nodes[V].Inputs.size() > Sig.Params.size()) {
                    for (unsigned J = 0; J < Sig.Params.size(); ++J) {
                        auto Kind = Sig.Params[J].Base;
                        if (Sig.Params[J].ByRef || !Foreign::Integral(Kind)) continue;
                        auto Box = IR.Nodes[V].Inputs[J];
                        if (IR.Nodes[Box].Op != K::Box) continue;
                        auto Scalar = IR.Nodes[Box].Inputs[0];
                        auto [Low, High] = Foreign::IntegerBounds(Kind);
                        if (auto X = FloatLiteral(IR, Scalar)) {
                            if (!(*X >= Low && *X <= High && std::trunc(*X) == *X)) continue;
                            auto Id = ValueId(IR.Nodes.size());
                            IR.Nodes.push_back({K::Constant, Repr::I64, IR.Nodes[V].Function, IR.Nodes[V].Pc,
                                                {}, uint64_t(int64_t(*X))});
                            Code.push_back(Id);
                            IR.Nodes[V].Inputs[J] = Id;
                        } else if (IR.Nodes[Scalar].Op == K::I64ToF64) {
                            auto Id = IR.Nodes[Scalar].Inputs[0];
                            auto R = Exact.find(Id);
                            if (R != Exact.end() && R->second.Min >= Low && R->second.Max <= High)
                                IR.Nodes[V].Inputs[J] = Id;
                        }
                    }
                }
            }
            Code.push_back(V);
        }
        Block.Code = std::move(Code);
    }
}

void SimplifyBounds(FunctionIR& IR, const IntegerRanges& Exact) {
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
            if (A.Op == K::ByteToF64 || (A.Op == K::I64ToF64 && Exact.contains(A.Inputs[0]))) {
                R.Map[V] = A.Inputs[0];
                Drop[V] = true;
            }
        }
    R.Apply(IR);
    std::set<std::tuple<BlockId, ValueId, ValueId, bool, StateId>> EntryChecks;
    for (BlockId B = 0; B < IR.Blocks.size(); ++B)
        for (auto V : IR.Blocks[B].Code) {
            auto& N = IR.Nodes[V];
            if (N.Op != K::GuardBounds || !Nonnegative(N.Inputs[0])) continue;
            auto Range = Exact.find(N.Inputs[0]);
            const auto& Limit = IR.Nodes[N.Inputs[1]];
            if (Range != Exact.end() && Limit.Op == K::Constant && uint64_t(Range->second.Max) < Limit.Key) {
                Drop[V] = true;
                continue;
            }
            for (auto& C : IR.Blocks) {
                auto& T = C.End;
                if (T.Kind != Exit::CondBranch || IR.Blocks[T.Edges[1].To].Pred.size() != 1 ||
                    !S.Dom.Dominates(T.Edges[1].To, B))
                    continue;
                auto& Cmp = IR.Nodes[T.Input];
                if (Cmp.Op == K::I64Cmp && Cmp.Inputs[0] == N.Inputs[0] &&
                    (Cmp.Key == unsigned(Op::Less) || Cmp.Key == unsigned(Op::LessEqual))) {
                    auto Limit = Cmp.Inputs[1], Length = N.Inputs[1];
                    bool Inclusive = Cmp.Key == unsigned(Op::LessEqual);
                    const auto& Cap = IR.Nodes[Limit];
                    if (!Inclusive && (Limit == Length ||
                        (Cap.Op == K::CounterStart && IR.Nodes[Cap.Inputs[0]].Op == K::I64ToF64 &&
                         IR.Nodes[Cap.Inputs[0]].Inputs[0] == Length))) {
                        Drop[V] = true;
                        break;
                    }
                    auto H = S.Loc[T.Input].Block;
                    if (&IR.Blocks[H] != &C || C.Pred.size() != 2 || IR.Nodes[Length].Op != K::LoadArrayLen) continue;
                    auto Pre = C.Pred.front();
                    if (S.Dom.Dominates(H, Pre)) Pre = C.Pred.back();
                    const auto& Edges = IR.Blocks[Pre].End.Edges;
                    if (S.Dom.Dominates(H, Pre) || Edges.size() != 1 || Edges[0].To != H || Edges[0].State == NoId ||
                        !S.Dom.Dominates(S.Loc[Limit].Block, Pre) || !S.Dom.Dominates(S.Loc[Length].Block, Pre) ||
                        !IR.Blocks[S.Loc[Length].Block].Exceptions.empty() || !S.Stable(Length, V, IR.Nodes[Length]))
                        continue;
                    if (Cap.Op != K::Constant && Cap.Op != K::CounterStart) continue;
                    EntryChecks.emplace(Pre, Limit, Length, Inclusive, Edges[0].State);
                    Drop[V] = true;
                    break;
                }
                if (Cmp.Key != unsigned(Op::Less)) continue;
                if (Cmp.Op == K::F64Cmp) {
                    auto& L = IR.Nodes[Cmp.Inputs[0]];
                    auto& Len = IR.Nodes[Cmp.Inputs[1]];
                    if (L.Op == K::I64ToF64 && Len.Op == K::I64ToF64 && L.Inputs[0] == N.Inputs[0] &&
                        Len.Inputs[0] == N.Inputs[1])
                        Drop[V] = true;
                }
            }
        }
    for (auto [Pre, Limit, Length, Inclusive, Snapshot] : EntryChecks) {
        auto State = IR.States[Snapshot];
        State.Stage = Phase::BeforeOp;
        auto Last = Limit;
        if (!Inclusive) {
            auto MinusOne = AddNode(IR, Pre, {K::Constant, Repr::I64, State.Function, State.Pc, {}, UINT64_MAX});
            Last = AddNode(IR, Pre, {K::I64Bin, Repr::I64, State.Function, State.Pc, {Last, MinusOne}, unsigned(Op::Add)});
        }
        IrNode Guard{K::GuardBounds, Repr::Void, State.Function, State.Pc, {Last, Length}};
        Guard.Speculative = true;
        Guard.Effects = MayDeopt;
        Guard.State = static_cast<StateId>(IR.States.size());
        IR.States.push_back(std::move(State));
        AddNode(IR, Pre, std::move(Guard));
    }
    Drop.resize(IR.Nodes.size());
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
            for (auto& Slot : IR.States[S].Slots) {
                Use(Slot.Value);
                Use(Slot.Present);
            }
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
        for (auto& Slot : S.Slots) {
            Remap(Map, Slot.Value);
            Remap(Map, Slot.Present);
        }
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
    SpecializeScriptReads(IR);
    NumberValues(IR, false);
    Hoist(IR, Stats);
    NumberValues(IR, true);
    PruneBlocks(IR);
    Canonicalize(IR);
    auto Exact = LowerCounters(IR, Stats);
    FloatPhis(IR);
    Canonicalize(IR);
    SimplifyPhis(IR);
    LowerAffineLoops(IR, Exact, Stats);
    SimplifyBitwise(IR, Exact);
    LowerOffsets(IR, Exact);
    LowerForeignIntegers(IR, Exact);
    SimplifyBounds(IR, Exact);
    NumberValues(IR, false);
    NumberValues(IR, true);
    Canonicalize(IR);
    PackIr(IR, true);
    LowerRecoveryPhis(IR);
    PackIr(IR, true);
    ComputeRoots(IR);
    VerifyIr(IR);
    return Stats;
}
} // namespace Feather::Codegen
