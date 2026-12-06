#pragma once
#include "VmValue.hpp"

namespace Feather {
// ECMAScript-style ToUint32: truncate, then reduce modulo 2^32.
inline uint32_t IntegerBits(double Value) {
    if (Value >= -0x1p63 && Value < 0x1p63) return static_cast<uint32_t>(static_cast<int64_t>(Value));
    if (!std::isfinite(Value)) return 0;
    double Reduced = std::fmod(std::trunc(Value), 4294967296.0);
    return static_cast<uint32_t>(Reduced < 0 ? Reduced + 4294967296.0 : Reduced);
}
inline uint64_t IntegerOrModulo(double X, double Y, Op Opcode) {
    if (static_cast<Op>(Opcode) == Op::Mod) {
        double Result = Y == 0 || !std::isfinite(X) ? std::numeric_limits<double>::quiet_NaN() : std::fmod(X, Y);
        return VmValue::FromNumber(Result).Bits;
    }
    uint32_t L = IntegerBits(X), R = IntegerBits(Y), Bits;
    switch (static_cast<Op>(Opcode)) {
    case Op::BitAnd: Bits = L & R; break;
    case Op::BitOr: Bits = L | R; break;
    case Op::BitXor: Bits = L ^ R; break;
    case Op::ShiftLeft: Bits = L << (R & 31); break;
    case Op::ShiftRight: Bits = std::bit_cast<int32_t>(L) >> (R & 31); break;
    default: return UINT64_MAX;
    }
    return VmValue::FromNumber(std::bit_cast<int32_t>(Bits)).Bits;
}
inline uint64_t NumericBinary(uint64_t Left, uint64_t Right, uint32_t Opcode) {
    VmValue A{Left}, B{Right};
    if (!A.IsNumeric() || !B.IsNumeric()) return UINT64_MAX;
    return IntegerOrModulo(A.NumericValue(), B.NumericValue(), static_cast<Op>(Opcode));
}
} // namespace Feather
