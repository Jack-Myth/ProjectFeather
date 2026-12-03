#pragma once
#include "../Vm/VmValue.hpp"

namespace Feather::Codegen {
// NaN-boxed primitives occupy contiguous ranges. Unsigned subtraction reduces both bounds to one comparison.
// A zero limit denotes a type that needs module-dependent resolution.
struct BoxedTypeRange {
    uint64_t First, Limit;
};
inline BoxedTypeRange PrimitiveRange(std::string_view Name) {
    switch (PrimitiveTypeMask(Name)) {
    case UINT8_MAX: return {0, VmValue::RaisedTag};
    case TypeBit(ValueType::Number): return {0, VmValue::NullTag};
    case TypeBit(ValueType::Null): return {VmValue::NullTag, VmValue::NullTag + 1};
    case TypeBit(ValueType::Bool): return {VmValue::BoolTag, VmValue::BoolTag + 2};
    case TypeBit(ValueType::Byte): return {VmValue::ByteTag, VmValue::ByteTag + 256};
    case TypeBit(ValueType::String): return {VmValue::StringTag, VmValue::StringTag + VmValue::Payload + 1};
    default: return {};
    }
}
}
