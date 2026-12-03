#include "Analysis.hpp"
#include "../Bytecode/Instruction.hpp"
#include "../Vm/VmValue.hpp"
#include <algorithm>
#include <bit>
#include <map>
#include <set>

namespace Feather::Codegen {
#ifdef FEATHER_TYPE_CONTRACTS
bool NeedsParameterCheck(const FunctionPrototype& Body) {
    return std::ranges::any_of(Body.ParameterTypes, [](const std::string& Type) {
        return PrimitiveTypeMask(Type) != UINT8_MAX;
    });
}
#endif

ReplayKind ClassifyReplay(const FunctionPrototype& Body, const Module& Owner) {
    // A guard miss can replay the call. After a visible store only infallible clears
    // and a void return are permitted.
    const auto& Code = Body.Code;
    if (Code.empty() || Code.size() > 128 || Body.MaxRegisters > LeafRegisterLimit ||
        !Body.Handlers.empty()) return ReplayKind::None;
#ifdef FEATHER_TYPE_CONTRACTS
    if (NeedsParameterCheck(Body) || PrimitiveTypeMask(Body.ReturnType) != UINT8_MAX) return ReplayKind::None;
#endif
    bool StraightLine = true;
    bool Committed = false;
    for (const auto& I : Code) {
        const bool Final = &I == &Code.back();
        if (Committed && I.Code != Op::Clear && !(Final && I.Code == Op::ReturnNull)) return ReplayKind::None;
        switch (I.Code) {
        case Op::LoadConst: {
            auto Kind = Owner.Constants[I.Bx].Type;
            if (Kind != Constant::Kind::Number && Kind != Constant::Kind::Byte) return ReplayKind::None;
            break;
        }
        case Op::SetField: case Op::SetIndex:
            if (!StraightLine || Code.size() > 32 || Code.back().Code != Op::ReturnNull) return ReplayKind::None;
            Committed = true;
            break;
        case Op::Return: case Op::ReturnNull:
            if (!Final) StraightLine = false;
            break;
        case Op::GetGlobal: case Op::ResolveMethod: case Op::Call: case Op::CallGlobal: case Op::CallMethod:
        case Op::Jump: case Op::JumpIfTrue: case Op::JumpIfFalse:
        case Op::BranchLess: case Op::BranchLessConst: case Op::BranchEqual: case Op::BranchNotEqual:
        case Op::IncrementBranchLessConst: case Op::MinAssign:
            StraightLine = false;
            break;
        case Op::CheckType: case Op::GetField: case Op::GetIndex: case Op::GetIndexOffset: case Op::Clear:
        case Op::Move: case Op::LoadBool: case Op::LoadNull:
        case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Negate:
        case Op::AddConst: case Op::SubConst: case Op::MulConst:
        case Op::Less: case Op::LessEqual: case Op::Equal: case Op::NotEqual: break;
        default: return ReplayKind::None;
        }
    }
    return Committed ? ReplayKind::TailStore : ReplayKind::Pure;
}

const std::string& Analysis::CallName(const Module& Owner, uint32_t Pc) const {
    static const std::string Unknown;
    auto Name = Sites[Pc].CallNameConstant;
    return Name == UINT32_MAX ? Unknown : Owner.Constants[Name].Text;
}

namespace {
// Names only predict a target. A join or rebinding can select a different
// callable, so both backends guard its identity. Track moves and consumed
// windows without rescanning argument expressions at every call.
void FindCallNames(Analysis& Info, const FunctionPrototype& Body) {
    std::map<unsigned, uint32_t> Names;
    auto NameAt = [&](unsigned Slot) {
        auto It = Names.find(Slot);
        return It == Names.end() ? UINT32_MAX : It->second;
    };
    for (uint32_t Pc = 0; Pc < Body.Code.size(); ++Pc) {
        const auto& I = Body.Code[Pc];
        switch (I.Code) {
        case Op::GetGlobal: Names[I.A] = I.Bx; break;
        case Op::ResolveMethod: Names.erase(I.A + 1u); [[fallthrough]];
        case Op::GetField: Names[I.A] = I.BC.C; break;
        case Op::Move: {
            auto Source = NameAt(I.BC.B);
            if (Source == UINT32_MAX) Names.erase(I.A);
            else Names[I.A] = Source;
            break;
        }
        case Op::Clear:
            Names.erase(Names.lower_bound(I.A), Names.upper_bound(I.BC.B));
            break;
        case Op::Call: case Op::CallMethod: case Op::CallGlobal: {
            const auto Base = I.Code == Op::CallGlobal ? I.A : I.BC.B;
            Info.Sites[Pc].CallNameConstant = I.Code == Op::CallGlobal ? I.BC.B : NameAt(Base);
            Names.erase(Names.lower_bound(Base), Names.end());
            if (!(I.Flags & Instruction::Discard)) Names.erase(I.A);
            break;
        }
        default:
            if (Bytecode::Describe(I.Code).A == Bytecode::Role::Destination) Names.erase(I.A);
            break;
        }
    }
}

// All definitions in this subset preserve the numeric representation. A
// conditional branch can end the trace, but control cannot enter its interior.
bool RegionOpcode(Op Code) {
    switch (Code) {
    case Op::Add: case Op::Sub: case Op::Mul: case Op::Div:
    case Op::AddConst: case Op::SubConst: case Op::MulConst: case Op::Move:
    case Op::BranchLess: case Op::BranchLessConst: case Op::IncrementBranchLessConst:
        return true;
    default: return false;
    }
}

void FindNumericRegions(Analysis& Info, const FunctionPrototype& Body) {
    // A Move can carry any boxed value. Include it in a numeric region only
    // when its destination feeds a numeric operation along this fallthrough.
    std::vector<bool> NumericMove(Body.Code.size());
    std::set<unsigned> Needed;
    for (size_t Pc = Body.Code.size(); Pc-- > 0;) {
        const auto& I = Body.Code[Pc];
        const auto& D = Bytecode::Describe(I.Code);
        if (Pc + 1 < Body.Code.size() && Info.Sites[Pc + 1].Leader) Needed.clear();
        if (!RegionOpcode(I.Code)) { Needed.clear(); continue; }
        if (I.Code == Op::Move) {
            if (Needed.erase(I.A)) { NumericMove[Pc] = true; Needed.insert(I.BC.B); }
            continue;
        }
        if (D.A == Bytecode::Role::Destination) Needed.erase(I.A);
        if (D.A == Bytecode::Role::Register || I.Code == Op::IncrementBranchLessConst) Needed.insert(I.A);
        if (D.B == Bytecode::Role::Register) Needed.insert(I.BC.B);
        if (D.C == Bytecode::Role::Register) Needed.insert(I.BC.C);
    }
    auto Eligible = [&](uint32_t Pc) {
        return Body.Code[Pc].Code == Op::Move ? NumericMove[Pc] : RegionOpcode(Body.Code[Pc].Code);
    };
    for (uint32_t Pc = 0; Pc < Body.Code.size();) {
        if (!Eligible(Pc)) { ++Pc; continue; }
        NumericRegion Region{Pc, Pc, {}, {}};
        struct Use { unsigned Slot, Count; bool LiveIn, Written; };
        std::vector<Use> Uses;
        auto Touch = [&](unsigned Slot, bool Write) {
            auto It = std::ranges::find(Uses, Slot, &Use::Slot);
            if (It == Uses.end()) {
                Uses.push_back({Slot, 1, !Write, Write});
                if (!Write) Region.Inputs.push_back(Slot);
            } else {
                ++It->Count;
                It->Written |= Write;
            }
        };
        do {
            const auto& I = Body.Code[Pc];
            const auto& D = Bytecode::Describe(I.Code);
            if (D.A == Bytecode::Role::Register || I.Code == Op::IncrementBranchLessConst) Touch(I.A, false);
            if (D.B == Bytecode::Role::Register) Touch(I.BC.B, false);
            if (D.C == Bytecode::Role::Register) Touch(I.BC.C, false);
            if (D.A == Bytecode::Role::Destination) Touch(I.A, true);
            ++Pc;
            if (D.Control != Bytecode::Flow::Next) break;
        } while (Pc < Body.Code.size() && Pc - Region.Begin < 32 &&
                 !Info.Sites[Pc].Leader && Eligible(Pc));
        Region.End = Pc;
        if (Pc - Region.Begin < 2 || std::all_of(Body.Code.begin() + Region.Begin, Body.Code.begin() + Pc,
            [](const Instruction& I) { return I.Code == Op::Move; })) continue;
        std::stable_sort(Uses.begin(), Uses.end(), [](auto& A, auto& B) { return A.Count > B.Count; });
        for (auto& Use : Uses) {
            if (Region.Residents.size() == 3) break;
            Region.Residents.push_back({Use.Slot, Use.LiveIn, Use.Written});
        }
        Info.NumericRegions.push_back(std::move(Region));
    }
}

// Every proof is confined to one fallthrough path. Misses run the VM at the
// faulting PC. Native field/index stores overwrite existing cells only.
void FindGuardFacts(Analysis& Info, const FunctionPrototype& Body, const Module& Owner) {
    constexpr uint32_t None = UINT32_MAX;
    struct Fact { uint32_t Number = UINT32_MAX, Layout = UINT32_MAX; bool Array = false; };
    std::map<unsigned, Fact> Facts;
    std::map<std::pair<uint32_t, unsigned>, uint32_t> FieldReads;
    auto Reset = [&] { Facts.clear(); FieldReads.clear(); };
    std::vector<uint32_t> LastUse(Body.Code.size());
    auto Region = Info.NumericRegions.begin();
    for (uint32_t Pc = 0; Pc < Body.Code.size(); ++Pc) {
        const auto& I = Body.Code[Pc];
        auto& Site = Info.Sites[Pc];
        if (Site.Leader) Reset();
        if (Region != Info.NumericRegions.end() && Pc == Region->End) ++Region;
        bool InRegion = Region != Info.NumericRegions.end() && Pc >= Region->Begin;
        auto Depend = [&](uint32_t From) { LastUse[From] = Pc; };
        auto Number = [&](unsigned Slot, unsigned Operand) {
            auto& Origin = Facts[Slot].Number;
            if (Origin < Pc && !InRegion) {
                Site.NumericOperands |= Operand;
                Depend(Origin);
            }
            if (Origin == None) Origin = InRegion ? Region->Begin : Pc;
        };
        bool NumericResult = false;
        uint32_t Definition = Pc;
        switch (I.Code) {
        case Op::GetIndex: case Op::GetIndexOffset: case Op::SetIndex:
        case Op::GetField: case Op::SetField: {
            bool Array = I.Code != Op::GetField && I.Code != Op::SetField;
            auto& Fact = Facts[I.BC.B];
            if (Fact.Layout != None && Fact.Array == Array) {
                Site.LayoutSource = Fact.Layout;
                Info.Sites[Fact.Layout].KeepLayout = true;
                Depend(Fact.Layout);
            } else { Fact.Layout = Pc; Fact.Array = Array; }
            if (Array) Number(I.BC.C, 4);
            if (I.Code == Op::SetField && Facts[I.A].Number < Pc) {
                Site.NumericOperands |= 1;
                Depend(Facts[I.A].Number);
            }
            // A prior read resolved this name to a field. Its index and
            // primitive mask belong to the validated shape. Object-valued
            // stores still probe their own VM-refilled accepted value shape.
            if (!Array) {
                auto Key = std::pair{Fact.Layout, unsigned(I.BC.C)};
                if (I.Code == Op::GetField) {
                    auto [It, First] = FieldReads.try_emplace(Key, Pc);
                    if (!First) Site.FieldSource = It->second;
                } else if (Site.NumericOperands & 1) {
                    auto It = FieldReads.find(Key);
                    if (It != FieldReads.end()) Site.FieldSource = It->second;
                }
            }
            // A native store preserves the value register, including when it
            // aliases the receiver. A getter defines its destination.
            if (I.Code == Op::SetField || I.Code == Op::SetIndex) continue;
            break;
        }
        case Op::Move:
            NumericResult = InRegion || Facts[I.BC.B].Number != None;
            if (NumericResult && !InRegion) Definition = Facts[I.BC.B].Number;
            break;
        case Op::Add: case Op::Sub: case Op::Mul: case Op::Div:
        case Op::AddConst: case Op::SubConst: case Op::MulConst: case Op::Negate:
        case Op::Less: case Op::LessEqual:
            Number(I.BC.B, 2);
            if (!Site.ConstantOperand && I.Code != Op::Negate) Number(I.BC.C, 4);
            NumericResult = I.Code != Op::Less && I.Code != Op::LessEqual;
            break;
        case Op::BranchLess: case Op::BranchLessConst:
        case Op::IncrementBranchLessConst: case Op::MinAssign:
            Number(I.A, 1);
            if (I.Code == Op::BranchLess || I.Code == Op::MinAssign) Number(I.BC.B, 2);
            NumericResult = true;
            break;
        case Op::Clear:
            Facts.erase(Facts.lower_bound(I.A), Facts.upper_bound(I.BC.B));
            continue;
        case Op::ResolveMethod: Facts.erase(I.A + 1u); break;
        case Op::LoadConst:
            NumericResult = Owner.Constants[I.Bx].Type == Constant::Kind::Number;
            break;
        case Op::CheckType:
            if (Owner.Constants[I.Bx].Text == "number") Facts[I.A].Number = Pc;
            break;
        case Op::LoadNull: case Op::LoadBool: case Op::GetGlobal:
        case Op::SetGlobal: case Op::Equal: case Op::NotEqual:
            break;
        default:
            // Calls, possible resizing/shape transitions, and unknown opcodes.
            Reset();
            continue;
        }
        if (Bytecode::Describe(I.Code).A == Bytecode::Role::Destination || I.Code == Op::ResolveMethod) {
            Facts.erase(I.A);
            if (NumericResult) Facts[I.A].Number = Definition;
        }
    }
    // Take the union of (proof, last use] intervals in linear time. Only
    // those PCs need a separate checked entry when resumed by the VM.
    uint32_t End = 0;
    for (uint32_t Pc = 0; Pc < LastUse.size(); ++Pc) {
        Info.Sites[Pc].NeedsPrefix = Pc != 0 && Pc <= End;
        End = std::max(End, LastUse[Pc]);
    }
}

// The VM can observe the entire window at a cold exit (roots, handlers and
// borrowed locals). Publish every promoted slot possibly written on a path
// to that PC. A call consumes the register suffix on its successful edge.
void FindPromotions(Analysis& Info, const FunctionPrototype& Body, unsigned Limit) {
    using namespace Bytecode;
    std::vector<unsigned> Heat(Body.MaxRegisters);
    for (uint32_t Pc = 0; Pc < Body.Code.size(); ++Pc) {
        const auto& I = Body.Code[Pc];
        const auto& D = Describe(I.Code);
        auto Touch = [&](Role R, unsigned N) {
            if (R == Role::Register || R == Role::Destination || R == Role::PairDestination)
                Heat[N] += Info.Sites[Pc].InLoop ? 8 : 1;
        };
        Touch(D.A, I.A); Touch(D.B, I.BC.B); Touch(D.C, I.BC.C);
    }
    for (unsigned N = 0; N < Limit && !Heat.empty(); ++N) {
        auto Best = std::ranges::max_element(Heat);
        if (*Best < 2) break;
        Info.HotRegisters.push_back(static_cast<unsigned>(Best - Heat.begin()));
        *Best = 0;
    }
    std::vector<uint32_t> Written(Body.Code.size()), Pending;
    for (uint32_t Pc = 0; Pc < Body.Code.size(); ++Pc) {
        const auto& I = Body.Code[Pc];
        const auto& D = Describe(I.Code);
        for (unsigned K = 0; K < Info.HotRegisters.size(); ++K) {
            unsigned N = Info.HotRegisters[K];
            bool Write = (D.A == Role::Destination && N == I.A && I.Code != Op::SetField && I.Code != Op::SetIndex) ||
                (D.A == Role::PairDestination && (N == I.A || N == I.A + 1u)) ||
                (I.Code == Op::Clear && N >= I.A && N <= I.BC.B) ||
                (D.B == Role::Window && N >= I.BC.B) || (D.A == Role::Window && N >= I.A);
            if (I.Code == Op::BranchEqual || I.Code == Op::BranchNotEqual)
                Write |= ((I.Flags & Instruction::ReleaseA) && N == I.A) || ((I.Flags & Instruction::ReleaseB) && N == I.BC.B);
            if (Write) Written[Pc] |= 1u << K;
        }
        if (Written[Pc]) Pending.push_back(Pc);
    }
    std::ranges::reverse(Pending);
    while (!Pending.empty()) {
        auto Pc = Pending.back(); Pending.pop_back();
        auto Mask = Info.Sites[Pc].DirtyIn | Written[Pc];
        auto Propagate = [&](uint32_t Next) {
            if (Next >= Info.Sites.size()) return;
            auto& Incoming = Info.Sites[Next].DirtyIn;
            if (Mask & ~Incoming) { Incoming |= Mask; Pending.push_back(Next); }
        };
        Propagate(Info.Sites[Pc].Target);
        auto Control = Describe(Body.Code[Pc].Code).Control;
        if (Control == Flow::Next || Control == Flow::Branch) Propagate(Pc + 1);
    }
}

}

void RegisterUsage::Include(uint32_t BeginPc, uint32_t EndPc) {
    First = std::min(First, BeginPc);
    Last = std::max(Last, EndPc);
}

Analysis::Analysis(const FunctionPrototype& Function, const Module& Owner, unsigned Promote)
    : Sites(Function.Code.size()), Registers(Function.MaxRegisters) {
    using namespace Bytecode;
    if (Sites.empty()) return;
    Sites.front().Leader = true;
    const auto Leaves = std::bit_ceil(std::max(1u, Function.MaxRegisters));
    std::vector<RegisterUsage> Windows;
    for (const auto& Handler : Function.Handlers) {
        Sites.at(Handler.CatchPc).Leader = true;
        Registers.at(Handler.CatchLocal).Include(Handler.CatchPc, Handler.CatchPc);
    }
    for (uint32_t Pc = 0; Pc < Sites.size(); ++Pc) {
        const auto& I = Function.Code[Pc];
        const auto& D = Describe(I.Code);
        HasSiteOperations |= SiteOperation(I.Code) != FeatherSiteCount;
        HasCalls |= I.Code == Op::Call || I.Code == Op::CallGlobal || I.Code == Op::CallMethod;
        auto& Site = Sites[Pc];
        if (D.Control == Flow::Branch || D.Control == Flow::Jump) {
            const auto Delta = D.C == Role::ShortJump ? std::bit_cast<int16_t>(I.BC.C) : I.sBx;
            Site.Target = static_cast<uint32_t>(int64_t(Pc) + 1 + Delta);
            auto& Target = Sites.at(Site.Target);
            Target.Leader = true;
            Site.BackEdge = Site.Target <= Pc;
            Target.LoopHeader |= Site.BackEdge;
        }
        if (D.Control != Flow::Next && Pc + 1 < Sites.size()) Sites[Pc + 1].Leader = true;
        Site.Numeric = (I.Code >= Op::Add && I.Code <= Op::Div) ||
            (I.Code >= Op::Less && I.Code <= Op::Negate) || I.Code == Op::LessEqual ||
            I.Code == Op::MinAssign || I.Code == Op::IncrementBranchLessConst ||
            I.Code == Op::BranchLess || I.Code == Op::BranchLessConst;
        Site.ConstantOperand = D.B == Role::Numeric || D.C == Role::Numeric || I.Code == Op::LoadConst;
        Site.Safepoint = Site.BackEdge || !(I.Code == Op::LoadConst || I.Code == Op::LoadNull ||
            I.Code == Op::LoadBool || I.Code == Op::Clear || I.Code == Op::Jump);
        auto Touch = [&](uint32_t N) {
            Registers.at(N).Include(Pc, Pc);
        };
        // Record a wide clear/call in logarithmic time. A valid function can
        // contain thousands of full-window clears.
        auto Window = [&](uint32_t First, uint32_t End) {
            if (End - First <= 8) {
                for (auto N = First; N < End; ++N) Touch(N);
                return;
            }
            if (Windows.empty()) Windows.resize(2 * Leaves);
            for (First += Leaves, End += Leaves; First < End; First /= 2, End /= 2) {
                if (First & 1) Windows[First++].Include(Pc, Pc);
                if (End & 1) Windows[--End].Include(Pc, Pc);
            }
        };
        auto Operand = [&](Role R, uint32_t N) {
            if (R == Role::Register || R == Role::Destination || R == Role::Local || R == Role::PairDestination) Touch(N);
            if (R == Role::PairDestination) Touch(N + 1);
        };
        Operand(D.A, I.A);
        Operand(D.B, I.BC.B);
        Operand(D.C, I.BC.C);
        if (I.Code == Op::Clear) Window(I.A, I.BC.B + 1u);
        if (D.A == Role::Window || D.B == Role::Window) {
            const uint32_t Base = D.A == Role::Window ? I.A : I.BC.B;
            const uint32_t Count = I.BC.C + (I.Code == Op::Call) + 2u * (I.Code == Op::CallMethod);
            if (I.Code == Op::CallGlobal && !(I.Flags & Instruction::Discard)) Touch(I.A);
            Window(Base, Base + Count);
        }
    }
    uint32_t Header = UINT32_MAX;
    for (auto Pc = Sites.size(); Pc-- > 0;) {
        auto& Site = Sites[Pc];
        if (Site.BackEdge) Header = std::min(Header, Site.Target);
        Site.InLoop = Pc >= Header;
    }
    if (HasCalls) FindCallNames(*this, Function);
    FindNumericRegions(*this, Function);
    FindGuardFacts(*this, Function, Owner);
    if (Promote) FindPromotions(*this, Function, std::min(Promote, PromotionLimit));
    if (Windows.empty()) return;
    for (uint32_t N = 2; N < Windows.size(); ++N)
        Windows[N].Include(Windows[N / 2].First, Windows[N / 2].Last);
    for (uint32_t N = 0; N < Registers.size(); ++N)
        Registers[N].Include(Windows[Leaves + N].First, Windows[Leaves + N].Last);
}
}
