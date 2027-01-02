#pragma once
// 定义 VM 内部 64 位 NaN-boxing 值表示（VmValue）、GC 代际标记、原生标量快速调用 ABI 及字段物理存储布局。
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <cstring>
#include <string_view>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>

namespace Feather
{

// 脚本对象状态位标志（数组标记、GC 标记、块式新生代及外部资源标记）。
enum ScriptFlag : std::uint8_t
{
    ScriptIndexed = 1,
    ScriptMarked = 2,
    ScriptInBlock = 4,
    ScriptDead = 8,
    ScriptHasExternal = 16
};
// 分代 GC 对象年龄状态：将 Old 与 Remembered 区分开，便于原生写屏障通过单字节判断未记录的老年代对象。
enum class ScriptAge : std::uint8_t
{
    New,
    Survival,
    Old,
    Remembered
};
// Feather 公共值类型标签。
enum class ValueType
{
    Null,
    Bool,
    Number,
    String,
    Object,
    Byte
};
class ScriptObject;
class NativeObject;

// VM 内部字符串包装节点，缓存哈希、长度及延迟计算的 NUL 字节状态供 FFI 与哈希表快速访问。
struct VmString
{
    mutable std::size_t Hash = 0;
    const std::size_t Length;
    const char* Data;
    bool Marked = false;
    uint8_t Age = 0; // 0 = New, 1 = Survival, 2 = Old
    bool Interned = false;
    enum class NulState : uint8_t
    {
        Unknown,
        Absent,
        Present
    };
    mutable NulState Nul = NulState::Unknown;

    VmString(std::size_t Length, const char* Data, std::size_t Hash = 0) noexcept
        : Hash(Hash), Length(Length), Data(Data)
    {
    }

    static std::size_t ComputeHash(std::string_view Text) noexcept
    {
        std::uint64_t H = 14695981039346656037ULL ^ (Text.size() * 0x9e3779b97f4a7c15ULL);
        const auto* P = reinterpret_cast<const unsigned char*>(Text.data());
        std::size_t N = Text.size();
        while (N >= 8)
        {
            std::uint64_t W;
            std::memcpy(&W, P, 8);
            H = (H ^ W) * 0xbf58476d1ce4e5b9ULL;
            P += 8;
            N -= 8;
        }
        if (N >= 4)
        {
            std::uint32_t W;
            std::memcpy(&W, P, 4);
            H = (H ^ W) * 0xbf58476d1ce4e5b9ULL;
            P += 4;
            N -= 4;
        }
        while (N--)
            H = (H ^ *P++) * 1099511628211ULL;
        H ^= H >> 33;
        H *= 0xff51afd7ed558ccdULL;
        H ^= H >> 33;
        return H ? static_cast<std::size_t>(H) : 1;
    }

    static std::size_t AllocationBytes(std::size_t Length) noexcept
    {
        return sizeof(VmString) + Length + 1;
    }

    std::size_t AllocationBytes() const noexcept
    {
        return AllocationBytes(Length);
    }

    std::string_view View() const noexcept
    {
        return {Data, Length};
    }

    std::size_t EnsureHash() const noexcept
    {
        if (Hash == 0)
            Hash = ComputeHash(View());
        return Hash;
    }

    bool HasNul() const noexcept
    {
        if (Nul == NulState::Unknown)
            Nul = std::memchr(Data, '\0', Length) == nullptr ? NulState::Absent : NulState::Present;
        return Nul == NulState::Present;
    }
};
struct ByteBufferStorage;
struct FunctionRuntime;
struct VmValue;

namespace Codegen
{
struct SiteView;
}

// 原生标量快速调用（FastNative）的 16 位位掩码签名编码。
// 最高置位比特标志签名结束；第 0 位表示返回值类型，后续各位依次表示参数类型（0 = double，1 = bool）。
struct NativeScalarAbi
{
    static constexpr unsigned MaxArguments = 14;

    static constexpr uint16_t Encode(unsigned Count, unsigned BoolMask)
    {
        return static_cast<uint16_t>((2u << Count) | BoolMask);
    }

    static constexpr bool IsBool(unsigned Signature, unsigned Position)
    {
        return (Signature & (1u << Position)) != 0;
    }
};

// 不分配调用帧的原生标量函数快速入口描述符，供解释器与 JIT 直接派发。
struct FastNativeTarget
{
    using Pointer = void (*)() noexcept;
    Pointer Entry = nullptr;
    uint16_t Signature = 0;
    bool (*TryInvoke)(Pointer, const VmValue*, size_t, VmValue&) noexcept = nullptr;
};

// 可访问 VM 与原始 VmValue 的高性能原生调用入口（可能触发分配/GC，调用方须已发布 GC 根）。
// 返回 true 表示快路径完成；返回 false 时由 VM 无缝回退到常规 NativeCallFrame 慢路径。
using RawNativeEntry = bool (*)(class Vm&, const VmValue*, size_t, VmValue&) noexcept;

// VM 内部持有的原生对象包装盒，缓存快速调用目标、脚本闭包信息及缓冲区/外部指针直通视图。
struct VmNativeBox
{
    explicit VmNativeBox(std::shared_ptr<NativeObject> Target) noexcept : Object(std::move(Target))
    {
    }
    const struct TypeDescriptor* VerifiedSignature = nullptr;
    const FastNativeTarget* FastNative = nullptr;
    const FunctionRuntime* Script = nullptr;
    enum class MemoryKind : std::uint8_t
    {
        None,
        Buffer,
        ForeignPointer,
        RawNative
    };

    union
    {
        const ByteBufferStorage* Buffer = nullptr;
        void* const* ForeignAddress;
        RawNativeEntry RawNative;
    };

    const ByteBufferStorage* GetBuffer() const noexcept
    {
        return Memory == MemoryKind::Buffer ? Buffer : nullptr;
    }

    void* const* GetForeignAddress() const noexcept
    {
        return Memory == MemoryKind::ForeignPointer ? ForeignAddress : nullptr;
    }

    RawNativeEntry GetRawNative() const noexcept
    {
        return Memory == MemoryKind::RawNative ? RawNative : nullptr;
    }

    void BindRawNative(RawNativeEntry Entry) noexcept
    {
        RawNative = Entry;
        Memory = MemoryKind::RawNative;
    }

    void BindForeignAddress(void* const* Slot) noexcept
    {
        ForeignAddress = Slot;
        Memory = MemoryKind::ForeignPointer;
    }

    // 仅普通脚本可调用对象拥有调用点视图；捕获槽位归当前包装盒对应的闭包对象所有。
    const Codegen::SiteView* CallableSites = nullptr;
    const VmValue* Captures = nullptr;
    const struct TypeDescriptor* ClosureEnvironment = nullptr;
    MemoryKind Memory = MemoryKind::None;
    bool PreparedArrayAdd = false;
    bool Marked = false;
    // 在包装盒存活期间持有不可变的底层原生对象实例。
    std::shared_ptr<NativeObject> Object;
};

// 嵌入于 VM 寄存器与 ScriptObject 容器中的 64 位 NaN-boxing 内部值。
// 除负安静 NaN 外的所有 IEEE-754 double 按无符号整数排序均小于 NullTag。
struct VmValue
{
    static constexpr std::uint64_t NullTag = 0xfff8'0000'0000'0000ULL;
    static constexpr std::uint64_t BoolTag = 0xfff9'0000'0000'0000ULL;
    static constexpr std::uint64_t ByteTag = 0xfffa'0000'0000'0000ULL;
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
    std::string_view AsString() const;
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

// 所有有效 double（规范化 NaN 后）作为无符号 64 位整数均小于 NullTag。
inline VmValue VmValue::Null()
{
    return {};
}

inline VmValue VmValue::FromNumberRaw(double N)
{
    return {std::bit_cast<std::uint64_t>(N)};
}

inline VmValue VmValue::FromNumber(double N)
{
    auto Value = FromNumberRaw(N);
    constexpr auto Magnitude = 0x7fff'ffff'ffff'ffffULL;
    constexpr auto Infinity = 0x7ff0'0000'0000'0000ULL;
    return (Value.Bits & Magnitude) > Infinity ? VmValue{0x7ff8'0000'0000'0000ULL} : Value;
}

inline VmValue VmValue::FromBool(bool B)
{
    return {BoolTag | static_cast<std::uint64_t>(B)};
}

inline VmValue VmValue::FromByte(std::uint8_t B)
{
    return {ByteTag | B};
}

inline VmValue VmValue::FromScript(ScriptObject* P)
{
    return Pointer(ScriptTag, P);
}

inline VmValue VmValue::FromString(VmString* P)
{
    return Pointer(StringTag, P);
}

inline VmValue VmValue::FromNative(VmNativeBox* P)
{
    return Pointer(NativeTag, P);
}

inline VmValue VmValue::FromRaised(VmNativeBox* P)
{
    return Pointer(RaisedTag, P);
}

inline bool VmValue::IsNumber() const
{
    return Bits < NullTag;
}

inline bool VmValue::IsNull() const
{
    return Bits == NullTag;
}

inline bool VmValue::IsBool() const
{
    return Tag() == BoolTag;
}

inline bool VmValue::IsByte() const
{
    return Tag() == ByteTag;
}

inline bool VmValue::IsNumeric() const
{
    return IsNumber() || IsByte();
}

inline bool VmValue::IsString() const
{
    return Tag() == StringTag;
}

inline bool VmValue::IsScriptObject() const
{
    return Tag() == ScriptTag;
}

inline bool VmValue::IsNativeObject() const
{
    return Bits >= NativeTag;
}

inline bool VmValue::IsRaised() const
{
    return Bits >= RaisedTag;
}

inline bool VmValue::AsBool() const
{
    return Bits == (BoolTag | 1);
}

inline std::uint8_t VmValue::AsByte() const
{
    return static_cast<std::uint8_t>(Bits);
}

inline double VmValue::AsNumber() const
{
    return std::bit_cast<double>(Bits);
}

inline double VmValue::NumericValue() const
{
    return IsNumber() ? AsNumber() : AsByte();
}

inline ScriptObject* VmValue::AsScriptObject() const
{
    return reinterpret_cast<ScriptObject*>(static_cast<std::uintptr_t>(Bits & Payload));
}

inline VmString* VmValue::StringBox() const
{
    return reinterpret_cast<VmString*>(static_cast<std::uintptr_t>(Bits & Payload));
}

inline VmNativeBox* VmValue::NativeBox() const
{
    return reinterpret_cast<VmNativeBox*>(static_cast<std::uintptr_t>(Bits & Payload));
}

inline std::string_view VmValue::AsString() const
{
    return StringBox()->View();
}

inline NativeObject* VmValue::AsNativeObject() const
{
    return NativeBox()->Object.get();
}

inline ValueType VmValue::ValueTypeTag() const
{
    if (IsNumber())
        return ValueType::Number;
    if (IsBool())
        return ValueType::Bool;
    if (IsNull())
        return ValueType::Null;
    if (IsByte())
        return ValueType::Byte;
    if (IsString())
        return ValueType::String;
    return ValueType::Object;
}

inline bool VmValue::IsTruthy() const
{
    if (IsNumber())
        return AsNumber() != 0;
    if (IsString())
        return !AsString().empty();
    return !IsNull() && Bits != BoolTag && Bits != ByteTag;
}

inline bool VmValue::Equals(VmValue Other) const
{
    if (IsNumeric() && Other.IsNumeric())
        return NumericValue() == Other.NumericValue();
    if (IsString() && Other.IsString())
    {
        if (Bits == Other.Bits)
            return true;
        auto* L = StringBox();
        auto* R = Other.StringBox();
        if (L->Length != R->Length)
            return false;
        if (L->Hash && R->Hash && L->Hash != R->Hash)
            return false;
        return std::memcmp(L->Data, R->Data, L->Length) == 0;
    }
    if (IsNativeObject() && Other.IsNativeObject())
        return AsNativeObject() == Other.AsNativeObject();
    return Bits == Other.Bits;
}

inline std::uint64_t VmValue::Tag() const
{
    return Bits & ~Payload;
}

inline VmValue VmValue::Pointer(std::uint64_t Tag, const void* P)
{
    auto Address = reinterpret_cast<std::uintptr_t>(P);
    if constexpr (sizeof(void*) > 4)
    {
        if (Address > (Payload >> 1))
            throw std::logic_error("pointer outside VM address range");
    }
    if (!Address)
        throw std::logic_error("pointer outside VM address range");
    return {Tag | Address};
}

static_assert((sizeof(void*) == 4 || sizeof(void*) == 8) && std::numeric_limits<double>::is_iec559);

// 字段与数组的物理存储种类，依据编译期已验证的非空原语契约选择拆箱或装箱布局。
enum class StorageKind : uint8_t
{
    Boxed,
    Bool8,
    Byte8,
    Float64,
    Runtime
};

constexpr StorageKind PrimitiveStorage(std::string_view Name)
{
    if (Name == "number")
        return StorageKind::Float64;
    if (Name == "bool")
        return StorageKind::Bool8;
    if (Name == "byte")
        return StorageKind::Byte8;
    return StorageKind::Boxed;
}

constexpr unsigned StorageWidth(StorageKind Kind)
{
    return Kind == StorageKind::Bool8 || Kind == StorageKind::Byte8 ? 1 : sizeof(VmValue);
}

inline VmValue ReadStorage(const std::byte* Address, StorageKind Kind)
{
    if (Kind == StorageKind::Bool8)
        return VmValue::FromBool(*Address != std::byte{});
    if (Kind == StorageKind::Byte8)
        return VmValue::FromByte(static_cast<uint8_t>(*Address));
    VmValue Word;
    std::memcpy(&Word, Address, sizeof(Word));
    return Kind == StorageKind::Float64 ? VmValue::FromNumber(Word.AsNumber()) : Word;
}

inline void WriteStorage(std::byte* Address, StorageKind Kind, VmValue Value)
{
    if (StorageWidth(Kind) == 1)
        *Address = static_cast<std::byte>(Value.AsByte());
    else
        std::memcpy(Address, &Value, sizeof(Value));
}

// 描述字段在对象内联/存储区中的字节偏移与物理存储种类。
struct FieldLocation
{
    uint32_t Offset;
    StorageKind Kind;
};
} // namespace Feather
