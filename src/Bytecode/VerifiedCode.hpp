#pragma once

#include <Feather/Runtime.hpp>
#include <bit>

namespace Feather {

struct VerifiedInstruction {
    Op Code;
    std::size_t Start, End;
    std::uint32_t Operand = 0;
    int Consumes = 0, Produces = 0;
    std::size_t Target() const {
        return static_cast<std::size_t>(static_cast<std::int64_t>(End) + std::bit_cast<std::int32_t>(Operand));
    }
};

// Heights are indexed by instruction, with -1 for unreachable code.
using LoopVisitor = std::function<void(std::size_t, std::span<const VerifiedInstruction>, std::span<const int>)>;
void ValidateModule(const Module& Program, const LoopVisitor& Visit);

} // namespace Feather
