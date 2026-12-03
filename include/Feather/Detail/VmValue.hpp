#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>

namespace Feather {

// The old states are distinct so a native store can test a single byte for an unremembered owner.
enum class ScriptAge : std::uint8_t { New, Survival, Old, Remembered };
enum class ValueType;
class ScriptObject;
class NativeObject;
struct VmString;
struct FunctionRuntime;
struct VmNativeBox {
    std::shared_ptr<NativeObject> Object;
    const FunctionRuntime* Script = nullptr;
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

} // namespace Feather
