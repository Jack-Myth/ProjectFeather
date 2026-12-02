#include "Analysis.hpp"
#include "../Bytecode/Instruction.hpp"
#include <algorithm>
#include <bit>

namespace Feather::Codegen {
bool ReplayableLeaf(const FunctionPrototype& Body, const Module& Owner) {
    // A guard miss can replay the call. After a visible store only infallible clears
    // and a void return are permitted.
    const auto& Code = Body.Code;
    if (Code.empty() || Code.size() > 32 || Body.MaxRegisters > LeafRegisterLimit ||
        !Body.Handlers.empty() || (Code.back().Code != Op::Return && Code.back().Code != Op::ReturnNull)) return false;
    bool Committed = false;
    for (size_t N = 0; N + 1 < Code.size(); ++N) {
        const auto& I = Code[N];
        if (Committed && I.Code != Op::Clear) return false;
        switch (I.Code) {
        case Op::LoadConst: {
            auto Kind = Owner.Constants[I.Bx].Type;
            if (Kind != Constant::Kind::Number && Kind != Constant::Kind::Byte) return false;
            break;
        }
        case Op::SetField: case Op::SetIndex:
            if (Code.back().Code != Op::ReturnNull) return false;
            Committed = true;
            break;
        case Op::CheckType: case Op::GetField: case Op::GetIndex: case Op::GetIndexOffset: case Op::Clear:
        case Op::Move: case Op::LoadBool: case Op::LoadNull:
        case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Negate:
        case Op::AddConst: case Op::SubConst: case Op::MulConst:
        case Op::Less: case Op::LessEqual: case Op::Equal: case Op::NotEqual: break;
        default: return false;
        }
    }
    return true;
}

namespace {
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
    std::vector<unsigned> Heat(Body.MaxRegisters);
    for (uint32_t Pc = 0; Pc < Body.Code.size();) {
        if (!RegionOpcode(Body.Code[Pc].Code)) { ++Pc; continue; }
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
                 !Info.Sites[Pc].Leader && RegionOpcode(Body.Code[Pc].Code));
        Region.End = Pc;
        if (Pc - Region.Begin < 2 || std::all_of(Body.Code.begin() + Region.Begin, Body.Code.begin() + Pc,
            [](const Instruction& I) { return I.Code == Op::Move; })) continue;
        // A lone field temporary is overwritten by the next heap read. Favor
        // connected arithmetic uses that can amortize entry and exit copies.
        for (auto& Use : Uses) Heat[Use.Slot] += Use.Count * (Info.Sites[Pc - 1].BackEdge ? 8u : 1u);
        std::stable_sort(Uses.begin(), Uses.end(), [](auto& A, auto& B) { return A.Count > B.Count; });
        for (auto& Use : Uses) {
            if (Region.Residents.size() == 3) break;
            Region.Residents.push_back({Use.Slot, Use.LiveIn, Use.Written});
        }
        Info.NumericRegions.push_back(std::move(Region));
    }
    for (unsigned N = 0; N < 4 && !Heat.empty(); ++N) {
        auto Hottest = std::ranges::max_element(Heat);
        if (*Hottest < 2) break;
        Info.HotRegisters.push_back(static_cast<unsigned>(Hottest - Heat.begin()));
        *Hottest = 0;
    }
}
}

void RegisterUsage::Include(uint32_t BeginPc, uint32_t EndPc) {
    First = std::min(First, BeginPc);
    Last = std::max(Last, EndPc);
}

Analysis::Analysis(const FunctionPrototype& Function)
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
    FindNumericRegions(*this, Function);
    if (Windows.empty()) return;
    for (uint32_t N = 2; N < Windows.size(); ++N)
        Windows[N].Include(Windows[N / 2].First, Windows[N / 2].Last);
    for (uint32_t N = 0; N < Registers.size(); ++N)
        Registers[N].Include(Windows[Leaves + N].First, Windows[Leaves + N].Last);
}
}
