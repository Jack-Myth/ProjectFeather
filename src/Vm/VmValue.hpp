#pragma once

#include <Feather/Runtime.hpp>
#include <bit>
#include <cmath>

namespace Feather {

constexpr std::uint8_t TypeBit(ValueType Type) {
    return static_cast<std::uint8_t>(1u << static_cast<unsigned>(Type));
}

// Zero leaves the full module-dependent check to Module::Accepts.
inline std::uint8_t PrimitiveTypeMask(std::string_view Type) {
    if (Type.empty() || Type == "dynamic") return UINT8_MAX;
    if (Type == "number") return TypeBit(ValueType::Number);
    if (Type == "byte") return TypeBit(ValueType::Byte);
    if (Type == "bool") return TypeBit(ValueType::Bool);
    if (Type == "string") return TypeBit(ValueType::String);
    if (Type == "null" || Type == "void") return TypeBit(ValueType::Null);
    return 0;
}

struct VmString {
    std::shared_ptr<const std::string> Text;
    const std::size_t Hash;
    bool Marked = false;
};

// All doubles except negative quiet NaNs sort below NullTag as unsigned words.
inline VmValue VmValue::Null() { return {}; }
inline VmValue VmValue::FromNumberRaw(double N) { return {std::bit_cast<std::uint64_t>(N)}; }
inline VmValue VmValue::FromNumber(double N) {
    auto Value = FromNumberRaw(N);
    constexpr auto Magnitude = 0x7fff'ffff'ffff'ffffULL;
    constexpr auto Infinity = 0x7ff0'0000'0000'0000ULL;
    return (Value.Bits & Magnitude) > Infinity ? VmValue{0x7ff8'0000'0000'0000ULL} : Value;
}
inline VmValue VmValue::FromBool(bool B) { return {BoolTag | static_cast<std::uint64_t>(B)}; }
inline VmValue VmValue::FromByte(std::uint8_t B) { return {ByteTag | B}; }
inline VmValue VmValue::FromScript(ScriptObject* P) { return Pointer(ScriptTag, P); }
inline VmValue VmValue::FromString(VmString* P) { return Pointer(StringTag, P); }
inline VmValue VmValue::FromNative(VmNativeBox* P) { return Pointer(NativeTag, P); }
inline VmValue VmValue::FromRaised(VmNativeBox* P) { return Pointer(RaisedTag, P); }

inline bool VmValue::IsNumber() const { return Bits < NullTag; }
inline bool VmValue::IsNull() const { return Bits == NullTag; }
inline bool VmValue::IsBool() const { return Tag() == BoolTag; }
inline bool VmValue::IsByte() const { return Tag() == ByteTag; }
inline bool VmValue::IsNumeric() const { return IsNumber() || IsByte(); }
inline bool VmValue::IsString() const { return Tag() == StringTag; }
inline bool VmValue::IsScriptObject() const { return Tag() == ScriptTag; }
inline bool VmValue::IsNativeObject() const { return Bits >= NativeTag; }
inline bool VmValue::IsRaised() const { return Bits >= RaisedTag; }
inline bool VmValue::AsBool() const { return Bits == (BoolTag | 1); }
inline std::uint8_t VmValue::AsByte() const { return static_cast<std::uint8_t>(Bits); }
inline double VmValue::AsNumber() const { return std::bit_cast<double>(Bits); }
inline double VmValue::NumericValue() const { return IsNumber() ? AsNumber() : AsByte(); }
inline ScriptObject* VmValue::AsScriptObject() const { return reinterpret_cast<ScriptObject*>(Bits & Payload); }
inline VmString* VmValue::StringBox() const { return reinterpret_cast<VmString*>(Bits & Payload); }
inline VmNativeBox* VmValue::NativeBox() const { return reinterpret_cast<VmNativeBox*>(Bits & Payload); }
inline const std::string& VmValue::AsString() const { return *StringBox()->Text; }
inline NativeObject* VmValue::AsNativeObject() const { return NativeBox()->Object.get(); }
inline ValueType VmValue::ValueTypeTag() const {
    if (IsNumber()) return ValueType::Number;
    if (IsBool()) return ValueType::Bool;
    if (IsNull()) return ValueType::Null;
    if (IsByte()) return ValueType::Byte;
    if (IsString()) return ValueType::String;
    return ValueType::Object;
}
inline bool VmValue::IsTruthy() const {
    if (IsNumber()) return AsNumber() != 0;
    if (IsString()) return !AsString().empty();
    return !IsNull() && Bits != BoolTag && Bits != ByteTag;
}
inline bool VmValue::Equals(VmValue Other) const {
    if (IsNumeric() && Other.IsNumeric()) return NumericValue() == Other.NumericValue();
    if (IsString() && Other.IsString()) return AsString() == Other.AsString();
    if (IsNativeObject() && Other.IsNativeObject()) return AsNativeObject() == Other.AsNativeObject();
    return Bits == Other.Bits;
}
inline std::uint64_t VmValue::Tag() const { return Bits & ~Payload; }
inline VmValue VmValue::Pointer(std::uint64_t Tag, const void* P) {
    auto Address = reinterpret_cast<std::uintptr_t>(P);
    if (Address > (Payload >> 1) || !Address)
        throw std::logic_error("pointer outside VM address range");
    return {Tag | Address};
}

static_assert(sizeof(void*) == 8 && std::numeric_limits<double>::is_iec559);

} // namespace Feather
