#pragma once

#include <Feather/Runtime.hpp>

namespace Feather {

enum class RegOp : std::uint8_t {
    Move, LoadBool, LoadConstNum, AddConst, AddConstJmp,
    CmpLtLocalJmp, CmpLtConstJmp, CmpEqLocalJmp, Jmp, JmpIfFalse, JmpIfTrue,
    ArrayGet, ArrayGetAddConst, ArraySet, ArrayCopy, ArrayCmpLt, ArrayCmpNeqJmp, Exit
};

struct RegInst {
    RegOp Op;
    std::uint8_t A, B, C;
    std::int32_t Aux;
};
static_assert(sizeof(RegInst) == 8);

struct RegRegion {
    std::uint32_t EntryPc, BackedgePc;
    std::vector<RegInst> Code;
    std::vector<double> ConstNumbers;
    std::vector<std::uint32_t> BailoutPc;
};

// Only the VM's private code gets this tag. Keep the public jump operand for replay.
constexpr auto RegisterBackedge = static_cast<Op>(0x80 | static_cast<unsigned>(Op::Jump));
using ModuleRegisterRegions = std::unordered_map<std::size_t, std::vector<RegRegion>>;
ModuleRegisterRegions BuildRegisterRegions(const Module& Program);
std::uint32_t ExecuteRegisterRegion(const RegRegion& Region, Value* Locals, const bool& CollectionPending);

} // namespace Feather
