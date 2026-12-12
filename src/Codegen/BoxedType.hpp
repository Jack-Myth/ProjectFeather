#pragma once
#include "../Vm/VmValue.hpp"

namespace Feather::Codegen {
// NaN-boxed primitives occupy contiguous ranges. Unsigned subtraction reduces both bounds to one comparison.
// A zero limit denotes a type that needs module-dependent resolution.
struct BoxedTypeRange {
    uint64_t First, Limit;
    bool Contains(VmValue Value) const { return Value.Bits - First < Limit - First; }
};

inline bool IsOpenObjectContract(const Module& Owner, std::string_view Name) {
    return Name == "object" &&
           std::ranges::find(Owner.Classes, Name, &ClassLayout::Name) == Owner.Classes.end() &&
           std::ranges::find(Owner.Enums, Name, &EnumLayout::Name) == Owner.Enums.end();
}
// Zero denotes the unapplied Array contract. A nonzero mask is an exact,
// immutable element descriptor for these four distinct primitive types.
inline std::optional<uint8_t> ArrayContractMask(const Module& Owner, const TypeExpression& Type) {
    const auto Applied = Type.Kind == TypeKind::Apply;
    if (Applied && Type.Children.size() != 2) return {};
    const auto& Base = Applied ? Owner.Types[Type.Children[0]] : Type;
    if ((Base.Kind != TypeKind::DeclRef && Base.Kind != TypeKind::Primitive) || Base.Name != "Array" ||
        std::ranges::find(Owner.Classes, Base.Name, &ClassLayout::Name) != Owner.Classes.end() ||
        std::ranges::find(Owner.Enums, Base.Name, &EnumLayout::Name) != Owner.Enums.end()) return {};
    if (!Applied) return 0;
    const auto& Element = Owner.Types[Type.Children[1]];
    if (Element.Kind != TypeKind::Primitive || (Element.Name != "number" && Element.Name != "byte" &&
        Element.Name != "bool" && Element.Name != "string")) return {};
    return PrimitiveTypeMask(Element.Name);
}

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
