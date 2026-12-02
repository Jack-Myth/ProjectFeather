#include "Analysis.hpp"
#include "../Bytecode/Instruction.hpp"
#include <algorithm>
#include <bit>

namespace Feather::Codegen {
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
    if (Windows.empty()) return;
    for (uint32_t N = 2; N < Windows.size(); ++N)
        Windows[N].Include(Windows[N / 2].First, Windows[N / 2].Last);
    for (uint32_t N = 0; N < Registers.size(); ++N)
        Registers[N].Include(Windows[Leaves + N].First, Windows[Leaves + N].Last);
}
}
