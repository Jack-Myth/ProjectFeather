// 提供解释器与 JIT 共用的数值位运算与取模辅助函数（遵循 ECMAScript ToUint32 语义）。
#pragma once
#include "VmValue.hpp"

namespace Feather
{
// ECMAScript 风格的 ToUint32：向零截断后对 2^32 取模（非有限值返回 0）。
inline uint32_t IntegerBits(double Value)
{
    if (Value >= -0x1p63 && Value < 0x1p63)
        return static_cast<uint32_t>(static_cast<int64_t>(Value));
    if (!std::isfinite(Value))
        return 0;
    double Reduced = std::fmod(std::trunc(Value), 4294967296.0);
    return static_cast<uint32_t>(Reduced < 0 ? Reduced + 4294967296.0 : Reduced);
}

// 执行取模或 32 位按位/移位运算，结果编码为 NaN-boxing 数值位；不支持的操作码返回 UINT64_MAX。
inline uint64_t IntegerOrModulo(double X, double Y, Op Opcode)
{
    if (static_cast<Op>(Opcode) == Op::Mod)
    {
        double Result = Y == 0 || !std::isfinite(X) ? std::numeric_limits<double>::quiet_NaN() : std::fmod(X, Y);
        return VmValue::FromNumber(Result).Bits;
    }
    uint32_t L = IntegerBits(X), R = IntegerBits(Y), Bits;
    switch (static_cast<Op>(Opcode))
    {
    case Op::BitAnd:
        Bits = L & R;
        break;
    case Op::BitOr:
        Bits = L | R;
        break;
    case Op::BitXor:
        Bits = L ^ R;
        break;
    case Op::ShiftLeft:
        Bits = L << (R & 31);
        break;
    case Op::ShiftRight:
        Bits = std::bit_cast<int32_t>(L) >> (R & 31);
        break;
    default:
        return UINT64_MAX;
    }
    return VmValue::FromNumber(std::bit_cast<int32_t>(Bits)).Bits;
}

// 供 JIT 运行时 ABI 调用的位级入口：操作数非数值时返回 UINT64_MAX 回退慢路径。
inline uint64_t NumericBinary(uint64_t Left, uint64_t Right, uint32_t Opcode)
{
    VmValue A{Left}, B{Right};
    if (!A.IsNumeric() || !B.IsNumeric())
        return UINT64_MAX;
    return IntegerOrModulo(A.NumericValue(), B.NumericValue(), static_cast<Op>(Opcode));
}
} // namespace Feather
