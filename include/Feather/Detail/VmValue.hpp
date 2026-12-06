#pragma once
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>

namespace Feather {

// The old states are distinct so a native store can test a single byte for an unremembered owner.
enum class ScriptAge : std::uint8_t { New, Survival, Old, Remembered };
enum class ValueType { Null, Bool, Number, String, Object, Byte };
class ScriptObject;
class NativeObject;
struct VmString {
    std::shared_ptr<const std::string> Text;
    const std::size_t Hash;
    const std::size_t Length = Text->size();
    bool Marked = false;
    enum class NulState : uint8_t { Unknown, Absent, Present };
    mutable NulState Nul = NulState::Unknown;
    const char* Data = Text->c_str();
    bool HasNul() const {
        if (Nul == NulState::Unknown)
            Nul = Text->find('\0') == std::string::npos ? NulState::Absent : NulState::Present;
        return Nul == NulState::Present;
    }
};
struct ByteBufferStorage;
struct FunctionRuntime;
struct VmNativeBox {
    std::shared_ptr<NativeObject> Object;
    const FunctionRuntime* Script = nullptr;
    const ByteBufferStorage* Buffer = nullptr;
    void* const* ForeignAddress = nullptr;
    bool PreparedArrayAdd = false;
    bool Marked = false;
};

// Private storage layout embedded in Vm and ScriptObject containers.
struct VmValue {
    static constexpr std::uint64_t NullTag   = 0xfff8'0000'0000'0000ULL;
    static constexpr std::uint64_t BoolTag   = 0xfff9'0000'0000'0000ULL;
    static constexpr std::uint64_t ByteTag   = 0xfffa'0000'0000'0000ULL;
    static constexpr std::uint64_t ScriptTag = 0xfffb'0000'0000'0000ULL;
    static constexpr std::uint64_t StringTag = 0xfffc'0000'0000'0000ULL;
    static constexpr std::uint64_t NativeTag = 0xfffd'0000'0000'0000ULL;
    static constexpr std::uint64_t RaisedTag = 0xfffe'0000'0000'0000ULL;
    static constexpr std::uint64_t Payload = 0x0000'ffff'ffff'ffffULL;

    std::uint64_t Bits = NullTag;
    static VmValue Null();
    static VmValue FromNumberRaw(double N);
    static VmValue FromNumber(double N);
    static VmValue FromBool(bool B);
    static VmValue FromByte(std::uint8_t B);
    static VmValue FromScript(ScriptObject* P);
    static VmValue FromString(VmString* P);
    static VmValue FromNative(VmNativeBox* P);
    static VmValue FromRaised(VmNativeBox* P);

    bool IsNumber() const;
    bool IsNull() const;
    bool IsBool() const;
    bool IsByte() const;
    bool IsNumeric() const;
    bool IsString() const;
    bool IsScriptObject() const;
    bool IsNativeObject() const;
    bool IsRaised() const;
    bool AsBool() const;
    std::uint8_t AsByte() const;
    double AsNumber() const;
    double NumericValue() const;
    ScriptObject* AsScriptObject() const;
    VmString* StringBox() const;
    VmNativeBox* NativeBox() const;
    const std::string& AsString() const;
    NativeObject* AsNativeObject() const;
    ValueType ValueTypeTag() const;
    bool IsTruthy() const;
    bool Equals(VmValue Other) const;
private:
    std::uint64_t Tag() const;
    static VmValue Pointer(std::uint64_t Tag, const void* P);
};
static_assert(sizeof(VmValue) == 8);
static_assert(std::is_trivially_copyable_v<VmValue>);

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
