#pragma once
#include "../../Codegen/Ir.h"
#include <map>
#include <set>

namespace Feather::Jit::X64 {
using namespace Codegen;

enum class Bank { Gp, Xmm, Stack, Temporary, Literal, Argument };
struct Location {
    Bank Kind;
    unsigned Index;
    auto operator<=>(const Location&) const = default;
};
struct Copy {
    Location To, From;
};
FEATHER_API std::vector<Copy> ResolveMoves(std::vector<Copy> Moves);

// A value can occupy different locations on opposite sides of a control-flow
// edge. Block-local intervals cover the full transitive live-in/live-out sets.
struct Segment {
    unsigned First, Last;
    Location Place;
};
struct Allocation {
    FEATHER_API explicit Allocation(const FunctionIR&, bool DirectEntry = false);
    std::vector<std::map<ValueId, Segment>> Blocks;
    std::vector<std::set<ValueId>> LiveIn;
    unsigned SpillWords = 0;
    uint32_t GpMask = 0, XmmMask = 0;
};
#ifdef _WIN32
inline constexpr uint32_t PreservedGp = 0xf0e8, PreservedXmm = 0xffc0;
#else
inline constexpr uint32_t PreservedGp = 0xf028, PreservedXmm = 0;
#endif
} // namespace Feather::Jit::X64
