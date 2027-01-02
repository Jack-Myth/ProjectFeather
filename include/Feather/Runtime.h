#pragma once
// 定义 Feather 运行时核心公共 API：公共值类型（Value）、脚本/原生对象体系、字节码与模块元数据（Module）、
// 调试钩子接口、分代 GC 根句柄（RootHandle）以及虚拟机主类（Vm）。
#include <map>
#include <set>
#include <any>
#include <Feather/Export.h>
#include <Feather/Detail/VmValue.hpp>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <iterator>
#include <memory>
#include <new>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Feather
{
namespace Protocol
{
struct ScriptJsonCodec;
}
namespace Bytecode
{
struct VerifiedFunction;
}

class Object;
class Module;
class Vm;
class ScriptObject;
class NativeObject;
class NativeObjectType;
class NativeClassBase;
class MessageValueArchive;
struct Frame;
struct ExecutionState;

namespace Foreign::Detail
{
class Callback;
}
struct ModuleInstance;
struct TypeBindings;

namespace Codegen
{
struct TypeGuard;
}
struct ObjectShape;
struct TypeDescriptor;
class ClosureObject;
class FunctionObject;

// 128 位原生模块全局唯一标识。
struct NativeModuleGuid
{
    std::array<std::uint8_t, 16> Bytes{};
    bool operator==(const NativeModuleGuid&) const = default;
};

// 原生类型唯一标识（由所属模块 GUID 与类型名组成）。
struct NativeTypeId
{
    NativeModuleGuid Module;
    std::string Name;
    bool operator==(const NativeTypeId&) const = default;
};

struct FEATHER_API NativeTypeIdHash
{
    std::size_t operator()(const NativeTypeId& Input) const noexcept;
};

// 跨 VM / 跨线程定位脚本顶层函数的不可变地址描述符。
struct ScriptFunctionAddress
{
    std::string ModuleId;
    std::uint32_t Constant;
    std::shared_ptr<const std::vector<std::uint8_t>> ModuleIdentity;
};

// 运行时对象子类别（脚本对象、函数、错误对象、宿主原生对象）。
enum class ObjectType
{
    Script,
    Function,
    Error,
    Host
};

// 面向宿主 C++ 代码的公共动态值容器。
// 注意：持有的 ScriptObject* 为弱借用引用，跨 GC 保留需使用 Vm::AddToRoot 返回的 RootHandle。
class FEATHER_API Value
{
public:
    Value();
    Value(const Value& Other);
    Value(Value&& Other) noexcept;
    Value& operator=(const Value& Other);
    Value& operator=(Value&& Other) noexcept;
    ~Value();

    static Value Bool(bool Input);
    static Value Number(double Input);
    // 带范围校验的字节构造：要求有限整数且在 [0, 255] 内，否则抛出 std::invalid_argument。
    static Value Byte(double Input);
    static Value Error(std::string Message);
    static Value String(std::string Input);
    static Value FromObject(std::shared_ptr<NativeObject> Input);
    // 借用存活的 VM 脚本对象；若需跨越 GC 保留，请使用 RootHandle。
    static Value FromScript(ScriptObject* Input);

    ValueType GetType() const
    {
        return Type;
    }

    bool IsScriptObject() const
    {
        return Type == ValueType::Object && ScriptReference;
    }

    bool AsBool() const;

    bool IsNumeric() const
    {
        return Type == ValueType::Number || Type == ValueType::Byte;
    }

    double AsNumber() const; // 同时支持无损将 byte 提升为 double。
    std::uint8_t AsByte() const;
    const std::string& AsString() const;
    Object* AsObject() const;
    ObjectType GetObjectType() const;
    bool IsError() const;
    ScriptObject* AsScriptObject() const;
    const std::shared_ptr<NativeObject>& AsNativeObject() const;
    bool IsTruthy() const;
    bool Equals(const Value& Other) const;

private:
    friend class Vm;
    explicit Value(ValueType NewType);
    void Destroy() noexcept;
    template <class T> void InitFrom(T&& Other) noexcept;
    ValueType Type = ValueType::Null;
    bool ScriptReference = false;
    bool Raised = false;

    union Storage
    {
        bool Boolean;
        double Numeric;
        std::uint8_t ByteValue;
        std::shared_ptr<const std::string> Text;
        std::shared_ptr<NativeObject> Reference;

        struct
        {
            ScriptObject* Pointer;
            std::size_t AllocationId;
        } Script;

        Storage()
        {
        }

        ~Storage()
        {
        }
    } Data;
};

// 模块导入回调签名：接收调用方模块 ID 与导入路径标识符，返回解析出的模块值或错误。
using ModuleImportCallback = std::function<Value(std::string_view CallerModuleId, std::string_view Specifier)>;

// 所有脚本对象与原生对象的公共抽象基类。
class FEATHER_API Object
{
public:
    enum class Flag : std::uint8_t
    {
        ScriptFunction = 1u << 0,
        Closure = 1u << 1,
        ReplayableCall = 1u << 2,
        NativeInstance = 1u << 3
    };

    virtual ~Object() = default;
    virtual ObjectType GetObjectType() const = 0;

    virtual bool HasFlag(Flag) const noexcept
    {
        return false;
    }
};

// 原生函数调用模式：Replayable 允许在未发布脚本栈帧时调用，要求不重入脚本、不检查调用方且重试无可见副作用。
enum class NativeCallMode
{
    Framed,
    Replayable
};

// 宿主自定义原生对象基类，支持成员读写、可调用协议以及向 GC 暴露引用的脚本对象成员。
class FEATHER_API NativeObject : public Object
{
public:
    NativeObject(const NativeObject&);
    NativeObject& operator=(const NativeObject&);
    NativeObject(NativeObject&&) noexcept;
    NativeObject& operator=(NativeObject&&) noexcept;

    bool HasFlag(Flag Bit) const noexcept final
    {
        return (Flags & static_cast<std::uint8_t>(Bit)) != 0;
    }

    NativeObjectType* GetNativeObjectType() const noexcept
    {
        return Type;
    }

    virtual NativeClassBase* GetRepresentedClass() const
    {
        return nullptr;
    }

    NativeClassBase* GetInstanceClass() const noexcept;

    virtual const FastNativeTarget* GetFastNativeTarget() const noexcept
    {
        return nullptr;
    }

    virtual RawNativeEntry GetRawNativeEntry() const noexcept
    {
        return nullptr;
    }

    virtual bool IsCallable() const
    {
        return false;
    }

    virtual Value Call(std::span<const Value> Arguments);
    virtual Value GetMember(const Value& Key);
    virtual Value SetMember(const Value& Key, const Value& Input);

    // 直接读取已有数据成员，不触发 getter 且不重入脚本执行。
    virtual const Value* FindDataMember(const std::string&) const noexcept
    {
        return nullptr;
    }

    // 注册/移除对 GC 可见的成员值，确保原生对象持有的脚本对象在 GC 期间被正确追踪。
    void SetGcVisibleMember(std::string Name, Value Input);
    void RemoveGcVisibleMember(const std::string& Name);

protected:
    const Value* FindGcVisibleMember(const std::string& Name) const
    {
        if (!GcVisibleMembers)
            return nullptr;
        auto It = GcVisibleMembers->find(Name);
        return It == GcVisibleMembers->end() ? nullptr : &It->second;
    }

    NativeObject() = default;

    explicit NativeObject(NativeObjectType& InputType, NativeCallMode Mode = NativeCallMode::Framed) : Type(&InputType)
    {
        if (Mode == NativeCallMode::Replayable)
            Flags |= static_cast<std::uint8_t>(Flag::ReplayableCall);
    }

    void SetFlag(Flag Bit) noexcept
    {
        Flags |= static_cast<std::uint8_t>(Bit);
    }

private:
    friend class Vm;
    friend class VmDebugContext;
    friend class MessageValueArchive;
    friend class FunctionObject;
    friend class ClosureObject;
    // Flags belong to the concrete callable and never transfer through base copies or moves.
    std::uint8_t Flags = 0;
    NativeObjectType* Type = nullptr;
    using GcMembers = std::unordered_map<std::string, Value>;
    std::unique_ptr<GcMembers> GcVisibleMembers;
};

// 原生对象类型工厂基类，归属特定 VM；创建的实例通过自定义 deleter 反向持有类型生命周期。
class FEATHER_API NativeObjectType : public std::enable_shared_from_this<NativeObjectType>
{
public:
    virtual ~NativeObjectType() = default;

    const NativeTypeId& GetId() const noexcept
    {
        return Id;
    }

    Vm& GetVm() const noexcept
    {
        return Machine;
    }

protected:
    NativeObjectType(Vm& Machine, NativeModuleGuid Module, std::string Name);

    template <class ObjectType, class... Arguments> std::shared_ptr<ObjectType> CreateObject(Arguments&&... Input)
    {
        static_assert(std::is_base_of_v<NativeObject, ObjectType>);
        auto Owner = shared_from_this();
        auto Result = std::shared_ptr<ObjectType>(new ObjectType(*this, std::forward<Arguments>(Input)...),
                                                  [Owner = std::move(Owner)](ObjectType* Object) mutable
                                                  {
                                                      Owner->Destroy(Object);
                                                      // weak_ptr 可能在对象销毁后继续保活
                                                      // deleter，此处主动释放对类型对象的强引用。
                                                      Owner.reset();
                                                  });
        RegisterObject(Result);
        return Result;
    }

    void RegisterObject(const std::shared_ptr<NativeObject>& Input);

    virtual void Destroy(NativeObject* Input) noexcept
    {
        delete Input;
    }

private:
    friend class Vm;
    Vm& Machine;
    NativeTypeId Id;
};

// 保证同一 VM 中最多存在一个存活实例的单例原生对象类型。
class FEATHER_API NativeSingletonType final : public NativeObjectType
{
public:
    NativeSingletonType(Vm& Machine, NativeModuleGuid Module, std::string Name)
        : NativeObjectType(Machine, Module, std::move(Name))
    {
    }

    template <class Object, class... Arguments> std::shared_ptr<Object> Create(Arguments&&... Input)
    {
        if (!Canonical.expired())
            throw std::logic_error("native singleton already exists");
        auto Result = CreateObject<Object>(std::forward<Arguments>(Input)...);
        Canonical = Result;
        return Result;
    }

private:
    std::weak_ptr<NativeObject> Canonical;
};

// 由 VM 分代 GC 管理的脚本对象（可表示为类实例、数组或动态字典）。
class FEATHER_API ScriptObject final : public Object
{
public:
    ~ScriptObject() override;

    ObjectType GetObjectType() const override
    {
        return ObjectType::Script;
    }

    std::optional<Value> GetRaw(const Value& Key) const;
    Value SetRaw(const Value& Key, const Value& Input);
    Value SetRawString(std::string_view Key, const Value& Input);
    void AppendArray(const Value& Input);
    void ReserveArray(std::size_t Capacity);
    void SetArrayLength(std::size_t Length, const std::optional<Value>& Fill = std::nullopt);
    bool RemoveArrayAt(std::size_t Index);
    void SwapArrayElements(std::size_t First, std::size_t Second);
    std::size_t GetArrayLength() const;

    bool IsArray() const noexcept
    {
        return (State & ScriptIndexed) != 0;
    }

    Value GetArrayElement(std::size_t Index) const;
    bool AppendArrayVmValue(VmValue Input);
    VmValue GetArrayVmValue(std::size_t Index) const noexcept;
    bool SetArrayVmValue(std::size_t Index, VmValue Input);
    void PopArrayVmValue() noexcept;
    void ClearArrayVmValues() noexcept;
    Value JoinArrayStrings(std::string_view Separator) const;
    std::vector<Value> ExportArrayElements() const;
    // 返回自有字段的无序浅拷贝快照；其中脚本对象引用遵循 Value::FromScript 生命周期规则。数组请改用
    // ExportArrayElements()。
    std::vector<std::pair<Value, Value>> GetOwnEntries() const;
    const std::shared_ptr<const Module>& GetClassOwner() const;

    const TypeDescriptor* GetTypeDescriptor() const
    {
        return InstanceType;
    }

    const Module* GetClassModule() const;
    std::uint32_t GetClassIndex() const;

private:
    friend class Vm;
    friend class VmDebugContext;
    friend class MessageValueArchive;
    friend struct ObjectShape;
    friend struct NativeObjectLayout;
    friend class Value;
    friend struct Protocol::ScriptJsonCodec;
    ScriptObject(Vm* Owner, const TypeDescriptor* Type, ObjectShape* Shape) noexcept;
    ScriptObject(const ScriptObject&) = delete;
    ScriptObject& operator=(const ScriptObject&) = delete;
    void ReserveSlots(std::size_t Count);
    void ReleaseSlots() noexcept;
    void TransitionToDictionary();

    struct Key
    {
        ValueType Type;
        std::string Text;
        double Number = 0;
        bool operator==(const Key& Other) const;

        bool operator==(std::string_view Other) const
        {
            return Type == ValueType::String && Text == Other;
        }

        bool operator==(const VmString& Other) const;
    };

    struct FEATHER_API KeyHash
    {
        using is_transparent = void;
        std::size_t operator()(const Key& Input) const;
        std::size_t operator()(std::string_view Text) const;
        std::size_t operator()(const VmString& Input) const;
    };

    // Borrows host or VM text for the duration of one lookup.
    struct LookupKey
    {
        explicit LookupKey(const Value& Input);
        explicit LookupKey(VmValue Input);

        explicit LookupKey(std::string_view Input) : Type(ValueType::String), Text(Input), Number(0)
        {
        }

        std::optional<Key> ToKey() const;
        ValueType Type;
        std::string_view Text;
        double Number;
        VmString* Box = nullptr;
        const Value* Public = nullptr;
    };
    class ArrayMethod;
    friend struct RuntimeBridge;
    void SetDictionaryField(const LookupKey& Key, VmValue Input);
    bool NeedsWriteBarrier(VmValue Input) const noexcept;
    void WriteBarrier(VmValue Input) noexcept;
    void ClearArray();
    bool AppendArrayValue(VmValue Input);
    bool InsertArrayValue(std::size_t Index, VmValue Input);
    bool AcceptsElement(VmValue Input) const;
    void PrepareArrayWrite(VmValue Input);
    void CommitArrayWrite(std::size_t Index, VmValue Input);
    void CommitArrayAppend(VmValue Input);
    void GrowArray();
    bool ResizeArray(std::size_t Length, std::optional<VmValue> Fill);
    void WidenArray();
    VmValue SetArrayValue(std::size_t Index, VmValue Input);
    std::optional<std::size_t> GetArrayIndex(double Key) const;
    std::optional<Value> GetArrayMethod(std::string_view Name) const;
    std::optional<VmValue> GetFieldValue(const LookupKey& Key) const;
    VmValue ReadSlot(unsigned Slot) const;
    VmValue ReadSlot(FieldLocation Field) const;
    void WriteSlot(unsigned Slot, VmValue Input);
    void WriteSlot(FieldLocation Field, VmValue Input);
    template <class Visit> void VisitReferences(Visit Visitor) const;
    VmValue StoreClassSlot(unsigned Slot, VmValue Input);
    VmValue SetFieldValue(const LookupKey& Key, VmValue Input);
    Vm* Owner;
    std::size_t AllocationId;
    const TypeDescriptor* InstanceType = nullptr;
    ObjectShape* Shape = nullptr;
    ScriptObject* RememberedNext = nullptr;
    static constexpr std::uint32_t InlineSlotCount = 4;
    std::uint32_t ExternalCapacity = 0; // Only open objects can grow beyond their inline payload.
    std::uint8_t State = 0;

    bool ClearMark() noexcept
    {
        const bool WasMarked = (State & ScriptMarked) != 0;
        State &= ~ScriptMarked;
        return WasMarked;
    }

    ScriptAge Age = ScriptAge::New;
    std::uint8_t ElementMask = 0;

    struct ArrayStorage
    {
        explicit ArrayStorage(const TypeDescriptor& Element) noexcept;
        ArrayStorage(const ArrayStorage&) = delete;
        ArrayStorage& operator=(const ArrayStorage&) = delete;

        void* Data = Inline;
        std::size_t Size = 0, Capacity;
        StorageKind Kind;
        std::uint8_t StoreMask = 0;

        // The payload is uninitialized beyond Size. Keep Data stable for
        // generated code until a resize or a storage widening.
        alignas(VmValue) std::byte Inline[InlineSlotCount * sizeof(VmValue)];

        bool IsInline() const noexcept
        {
            return Data == Inline;
        }

        std::size_t Stride() const
        {
            return StorageWidth(Kind);
        }

        std::size_t ExternalBytes() const
        {
            return IsInline() ? 0 : Capacity * Stride();
        }

        std::span<const VmValue> BoxedValues() const
        {
            if (Kind != StorageKind::Boxed)
                return {};
            return {static_cast<const VmValue*>(Data), Size};
        }

        VmValue Get(std::size_t Index) const
        {
            return ReadStorage(static_cast<const std::byte*>(Data) + Index * Stride(), Kind);
        }

        void Set(std::size_t Index, VmValue Input)
        {
            WriteStorage(static_cast<std::byte*>(Data) + Index * Stride(), Kind, Input);
        }

        void Erase(std::size_t Index);
    };
    struct MemberTable;
    using Dictionary = std::unique_ptr<MemberTable>;

    // The allocation continues after the header. Arrays carry ArrayStorage,
    // dictionaries own a table, and shaped objects store their fields here.
    // Only an open object that outgrows this space replaces it with a pointer.
    template <class T> T& Payload() noexcept
    {
        return *std::launder(reinterpret_cast<T*>(this + 1));
    }

    template <class T> const T& Payload() const noexcept
    {
        return *std::launder(reinterpret_cast<const T*>(this + 1));
    }

    MemberTable* Members() const noexcept
    {
        return Payload<Dictionary>().get();
    }

    ArrayStorage& Elements() noexcept
    {
        return Payload<ArrayStorage>();
    }

    const ArrayStorage& Elements() const noexcept
    {
        return Payload<ArrayStorage>();
    }

    VmValue* Slots() noexcept
    {
        return ExternalCapacity ? Payload<VmValue*>() : InlineFields();
    }

    const VmValue* Slots() const noexcept
    {
        return ExternalCapacity ? Payload<VmValue*>() : InlineFields();
    }

    VmValue* InlineFields() noexcept
    {
        return reinterpret_cast<VmValue*>(this + 1);
    }

    const VmValue* InlineFields() const noexcept
    {
        return const_cast<ScriptObject*>(this)->InlineFields();
    }

    std::size_t AllocationSize() const noexcept;

    bool IsDictionary() const noexcept
    {
        return !Shape && !IsArray();
    }

    const TypeDescriptor* ArrayElementType() const noexcept;
};

// 宿主持有的 GC 强根句柄（RAII 移动语义）；在析构或 Reset() 前阻止所引用脚本对象被 GC 回收。
class FEATHER_API RootHandle final
{
public:
    RootHandle() = default;
    RootHandle(const RootHandle&) = delete;
    RootHandle& operator=(const RootHandle&) = delete;
    RootHandle(RootHandle&& Other) noexcept;
    RootHandle& operator=(RootHandle&& Other) noexcept;
    ~RootHandle();
    Value Get() const;
    void Reset();

private:
    friend class Vm;
    RootHandle(Vm* Owner, std::weak_ptr<int> Lifetime, std::uint64_t Token);
    Vm* Owner = nullptr;
    std::weak_ptr<int> Lifetime;
    std::uint64_t Token = 0;
};

// VM 分代 GC 运行统计快照。
struct GcStatistics
{
    std::size_t ScriptObjectCount = 0;
    std::size_t ScriptMemberCount = 0;
    std::size_t EstimatedScriptBytes = 0; // 存活对象及其存储的估算字节数（含内存池尺寸分级对齐）。
    std::size_t CollectionCount = 0;
    std::size_t TotalAllocatedScriptObjects = 0;
    std::size_t TotalCollectedScriptObjects = 0;
    std::size_t NextCollectionObjectCount = 0;
    std::size_t NativeRegistryEntries = 0; // 含已过期但尚未清理的弱引用条目。
    std::size_t MinorCollectionCount = 0;
    std::size_t MajorCollectionCount = 0;
    std::size_t OldScriptObjectCount = 0;
    std::size_t RememberedObjectCount = 0;
};

// 源码位置信息（字节偏移、行列号及所属逻辑模块 ID）。
struct SourceLocation
{
    std::size_t ByteOffset = 0;
    std::size_t Line = 0;
    std::size_t Column = 0;
    // 主模块为空字符串；通过 LoadModule 载入的模块为宿主指定的逻辑 ID。
    std::string ModuleId;
};

// 单条字节码指令对应的源码位置与断点属性。
struct InstructionLocation
{
    std::size_t Pc = 0;
    SourceLocation Source;
    // 合成指令保留诊断位置但会被源码断点跳过，单步执行仍可能停靠其上。
    bool Breakable = true;
};

// 局部变量调试符号（名称、寄存器槽位及有效 PC 区间）。
struct LocalVariableInfo
{
    std::string Name;
    std::uint32_t Slot = 0;
    std::size_t StartPc = 0;
    std::size_t EndPc = 0;
};

// 调试器捕获运行时错误的来源类别。
enum class DebugErrorOrigin
{
    Operation,
    FunctionReturn
};

#if FEATHER_ENABLE_DEBUGGER
// 暂停状态下单个调用栈帧的只读视图。
struct DebugFrameView
{
    std::size_t FrameId = 0;
    std::uint32_t FunctionId = 0;
    std::string_view FunctionName;
    std::size_t Pc = 0;
    std::optional<SourceLocation> Source;
    bool Breakable = true;
    std::span<const Value> Locals;
    std::span<const LocalVariableInfo> LocalVariables;
};

struct DebugNamedValue
{
    std::string Name;
    Value Data;
};

struct DebugProperty
{
    Value Key;
    Value Data;
};

// 仅在调试回调期间有效的 VM 检查视图；默认只读，仅通过显式 Set*/Evaluate 方法执行调试期修改与求值。
class FEATHER_API VmDebugContext final
{
public:
    std::size_t GetFrameCount() const;
    DebugFrameView GetFrame(std::size_t FrameId, bool IncludeLocals = true) const;
    std::vector<DebugNamedValue> GetGlobals(std::size_t FrameId) const;
    std::vector<DebugProperty> GetProperties(const Value& Input) const;
    Value Evaluate(std::size_t FrameId, const std::shared_ptr<Module>& Program, std::uint32_t FunctionConstant,
                   const std::vector<Value>& Arguments) const;
    void SetLocal(std::size_t FrameId, std::size_t Slot, Value Input) const;
    void SetGlobal(std::size_t FrameId, std::string Name, Value Input) const;
    Value SetProperty(const Value& Target, const Value& Key, Value Input) const;

private:
    friend class Vm;

    VmDebugContext(Vm* Machine, ExecutionState* Execution, std::optional<std::size_t> TopFramePc = std::nullopt)
        : Machine(Machine), Execution(Execution), TopFramePc(TopFramePc)
    {
    }

    Vm* Machine;
    ExecutionState* Execution;
    std::optional<std::size_t> TopFramePc;
    mutable std::map<std::size_t, std::vector<Value>> LocalSnapshots;
};

// 供可嵌入调试器组件实现的底层 VM 调试回调接口。
class FEATHER_API VmDebugController
{
public:
    virtual ~VmDebugController() = default;
    virtual void OnSafePoint(const VmDebugContext& Context) = 0;
    virtual void OnError(const VmDebugContext& Context, const Value& Error, DebugErrorOrigin Origin) = 0;
    virtual void OnExecutionFinished(bool Faulted) = 0;
};
#endif

// 脚本与宿主共用的运行时错误对象，携带 UTF-8 错误消息。
class FEATHER_API ErrorObject final : public NativeObject
{
public:
    explicit ErrorObject(std::string Message) : Message(std::move(Message))
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Error;
    }

    const std::string& GetMessage() const
    {
        return Message;
    }

    Value GetMember(const Value& Key) override;

private:
    std::string Message;
};

// Feather 寄存器式虚拟机字节码操作码集合。
enum class Op : std::uint8_t
{
    Move,
    LoadConst,
    LoadNull,
    LoadBool,
    GetGlobal,
    SetGlobal,
    Add,
    Sub,
    Mul,
    Div,
    Equal,
    NotEqual,
    Less,
    AddConst,
    SubConst,
    MulConst,
    Negate,
    ToByte,
    Jump,
    JumpIfFalse,
    JumpIfTrue,
    BranchLess,
    BranchLessConst,
    BranchEqual,
    BranchNotEqual,
    NewObject,
    NewInstance,
    GetField,
    SetField,
    GetIndex,
    SetIndex,
    ResolveMethod,
    Call,
    CallMethod,
    MethodRef,
    ClassValue,
    Return,
    LocalRef,
    ReadRef,
    WriteRef,
    CheckType,
    MakeCallback,
    ForeignFunction,
    CallForeign,
    Throw,
    MakeError,
    IncrementBranchLessConst,
    GetIndexOffset,
    MinAssign,
    ReturnNull,
    IsType,
    EnumValue,
    LessEqual,
    CallGlobal,
    Mod,
    BitAnd,
    BitOr,
    BitXor,
    ShiftLeft,
    ShiftRight,
    MakeClosure,
    PublishDef,
    NewTypedInstance,
    BindFactory,
    NewArray,
    NumBin,
    NumCmp,
    NumNeg,
    ByteToNum,
    CheckNonNull,
    LoadSlot,
    StoreSlot,
    CallDirect,
    CallVirtual,
    ArrayGet,
    ArraySet,
    ArrayLength,
    ArrayAppend,
    BindImport,
    LoadImport,
    StringLength,
    ByteBufferLength,
    CheckStringReceiver,
    IsBuiltinBuffer,
    ByteBufferGet,
    ByteBufferSet,
    CallStringMethod,
    CallBufferMethod,
    StringByteAt,
    ConcatStrings,
    Cast,
    ResolveNative,
    CallScalar,
    CallArrayMethod
};

// 定长 64 位字节码指令编码（支持 ABC / ABx / AsBx 三种操作数格式及指令标志位）。
struct Instruction
{
    Op Code;
    std::uint8_t Flags;
    std::uint16_t A;

    struct Pair
    {
        std::uint16_t B, C;
    };

    union
    {
        Pair BC;
        std::uint32_t Bx;
        std::int32_t sBx;
    };

    enum Flag : std::uint8_t
    {
        ArgumentsProven = 16,
        Proven = 1,
        CheckReceiver = 2,
        Invert = 1,
        Inclusive = 2,
        Discard = 1,
        Tail = 2,
        VirtualOnly = 1
    };
};

static_assert(sizeof(Op) == 1 && sizeof(Instruction) == 8);
static_assert(offsetof(Instruction, A) == 2 && offsetof(Instruction, BC) == 4);
static_assert(std::is_trivially_copyable_v<Instruction>);

// 函数内的异常捕获区间（[Start, End) 对应的 CatchPc 与异常变量槽位）。
struct HandlerRegion
{
    std::uint32_t Start, End, CatchPc;
    std::uint16_t CatchLocal;
    std::uint16_t LiveTemporaries = 0;
};

enum class TypeKind : std::uint8_t
{
    Dynamic,
    Primitive,
    DeclRef,
    Apply,
    TypeParam,
    FunctionSignature,
    Qualified
};
using TypeId = std::uint16_t;

// 模块类型表中的静态类型表达式节点（序列化与验证使用）。
struct TypeExpression
{
    TypeKind Kind;
    std::string Name;             // 声明名、限定符或类型参数所属名。
    std::vector<TypeId> Children; // 泛型应用时基类型在首；函数签名时返回类型在末。
    std::uint16_t Parameter = 0;

    bool IsScalarContract() const
    {
        return Kind == TypeKind::Primitive || Kind == TypeKind::Dynamic;
    }

    auto operator<=>(const TypeExpression&) const = default;
};

// VM 内已解析并驻留（interned）的运行时类型描述符，可按指针唯一标识具体类型。
struct TypeDescriptor
{
    TypeKind Kind;
    std::string Name;
    const Module* Owner = nullptr;
    const NativeObjectType* Native = nullptr;
    std::vector<const TypeDescriptor*> Children;
    // 在声明模块中解析得到的类索引；泛型应用指向其基类索引。
    std::uint32_t ClassIndex = UINT32_MAX;
    // 驻留后指向 Children.data() 与 Children.size() 的只读标准布局视图，供 JIT/AOT 无缓存读取泛型实参。
    mutable const TypeDescriptor* const* ChildData = nullptr;
    mutable std::uint32_t ChildCount = 0;

    auto operator<=>(const TypeDescriptor& Other) const
    {
        return std::tie(Kind, Name, Owner, Native, Children, ClassIndex) <=>
               std::tie(Other.Kind, Other.Name, Other.Owner, Other.Native, Other.Children, Other.ClassIndex);
    }

    bool operator==(const TypeDescriptor& Other) const
    {
        return std::tie(Kind, Name, Owner, Native, Children, ClassIndex) ==
               std::tie(Other.Kind, Other.Name, Other.Owner, Other.Native, Other.Children, Other.ClassIndex);
    }

    FEATHER_API std::string Text() const;

    const TypeDescriptor& Base() const
    {
        return Kind == TypeKind::Apply ? *Children.front() : *this;
    }
};

// 无字节码 .fnc 模块保存的原生导出绑定元数据，供运行时免扫描字节码恢复 ExportSites。
struct ExportBindingInfo
{
    std::uint32_t Pc = 0;
    std::uint32_t AliasConst = 0;
    std::uint32_t MemberConst = 0;
    std::uint32_t ScalarSig = UINT32_MAX;
};

// 单个编译后函数的字节码原型、寄存器预算、异常表、类型契约及可选调试符号。
struct FunctionPrototype
{
    static constexpr std::uint8_t SiteGlobal = 1u << 0;
    static constexpr std::uint8_t SiteShape = 1u << 1;
    static constexpr std::uint8_t SiteMethod = 1u << 2;
    static constexpr std::uint8_t SiteAlloc = 1u << 3;
    static constexpr std::uint8_t SiteExport = 1u << 4;
    static constexpr std::uint8_t SiteForeign = 1u << 5;
    static constexpr std::uint8_t VerifiedWritesParameters = 1u << 0;
    static constexpr std::uint8_t VerifiedClearAfterCall = 1u << 1;

    std::optional<TypeId> DeclaredType, DeclaredRest;
    bool ProvenResult = false; // 为 true 时表示所有可达返回路径均已在编译期证明满足封闭返回类型。
    FEATHER_API bool NeedsParameterCheck() const;
    std::vector<Instruction> Code;
    std::uint32_t MaxRegisters = 0;
    std::vector<HandlerRegion> Handlers;
    // 无字节码 .fnc 保留的轻量元数据（Code 为空时有效）。
    std::uint32_t OriginalInstructionCount = 0;
    std::uint32_t EntryClearEnd = 0;
    std::uint8_t VerifiedFlags = 0;
    std::uint8_t SiteMask = 0;
    std::vector<ExportBindingInfo> ExportBindings;

    std::uint32_t InstructionCount() const
    {
        return Code.empty() ? OriginalInstructionCount : static_cast<std::uint32_t>(Code.size());
    }

    // 可选调试信息；.fbc 文件省略此部分，可由匹配的 .fbs 符号文件补充。
    std::vector<InstructionLocation> Locations;
    std::string DebugName;
    std::vector<LocalVariableInfo> LocalVariables;
    std::vector<std::string> ParameterTypes;
    std::string ReturnType;
    std::string RestType;
    std::uint32_t CaptureCount = 0;
    std::uint32_t ParameterCount = 0;
    std::uint32_t LocalCount = 0;
    std::vector<std::optional<Value>> Defaults;
};

// 模块常量池条目（数值、字节、字符串、函数原型或导入方法引用）。
struct FEATHER_API Constant
{
    enum class Kind
    {
        Number,
        String,
        Function,
        Byte,
        ImportedMethod
    } Type;
    double Numeric = 0;
    std::uint8_t ByteValue = 0;
    std::string Text;
    std::shared_ptr<const FunctionPrototype> Function;
    FunctionPrototype& EditFunction();
    static Constant Number(double Input);
    static Constant Byte(double Input);
    static Constant String(std::string Input);
    static Constant FunctionRef(std::shared_ptr<FunctionPrototype> Input);
};

enum class FieldDefault : std::uint8_t
{
    Literal,
    Implicit,
    EmptyArray
};

struct ClassField
{
    std::string Name;
    std::string Type;
    Value Default;
    TypeId Contract;
    FieldDefault Initializer = FieldDefault::Literal;
};

struct EnumEntry
{
    std::string Name;
    std::int32_t Value;
};

struct EnumLayout
{
    std::string Name;
    std::vector<EnumEntry> Entries;
    std::string ImportAlias, ImportName, DefinitionPath, DefinitionName;
    std::uint64_t ImportFingerprint = 0;
};
enum class Visibility : std::uint8_t
{
    Public,
    Protected,
    Private
};

struct MemberAccess
{
    Visibility Level;
    std::string Owner;
};

struct ClassSignature
{
    struct Method
    {
        std::vector<std::string> Parameters;
        std::string Result, Rest;
        // Native members have a declaration and no script function target.
        bool Static = false;
        std::vector<std::optional<Value>> Defaults;
    };

    std::vector<std::string> Parameters, Supertypes;
    std::map<std::string, std::string> Fields;
    std::map<std::string, Method> Methods;
};

struct MethodDeclaration
{
    std::string Name;
    bool Override = false;
};

struct ClassLayout
{
    std::string Name;
    bool Interface = false;
    std::vector<std::string> Supertypes;
    std::string ImportAlias, ImportName;
    std::string DefinitionPath, DefinitionName;
    std::optional<NativeModuleGuid> NativeModule;
    std::uint64_t ImportFingerprint = 0;
    std::vector<ClassField> Fields;
    std::uint64_t DefinitionFingerprint = 0;
    bool PartialImport = false; // Runtime projection, outside this module's declaration API.
    std::map<std::string, std::uint32_t> Methods;
    std::map<std::string, std::uint32_t> StaticMethods, MethodReferences;
    std::optional<std::uint32_t> Constructor;
    std::optional<ClassSignature> Signature;
    std::vector<TypeId> BaseContracts;
    std::map<std::string, TypeId, std::less<>> MemberContracts; // Field type or method signature.
    std::map<std::string, MemberAccess> Access;
    std::string DirectParent;
    std::vector<MethodDeclaration> DeclaredMethods;
    std::uint32_t InheritedFields = 0; // Fields after the prefix are in declaration order.
};

struct MemberReference
{
    std::uint16_t Owner;
    std::string Name;
    std::optional<TypeId> Application;
    bool operator==(const MemberReference&) const = default;
};

struct ImportedFunctionRef
{
    std::string Alias;
    std::uint16_t Name, Target;
    std::uint64_t Fingerprint;
    TypeId Signature;
    std::optional<TypeId> Rest;
    std::uint16_t Required;
    bool ProvenResult;
};

struct FieldStorageLayout
{
    std::vector<FieldLocation> Locations;
    std::vector<unsigned> TracedOffsets;
    unsigned StorageBytes = 0;
    bool DependsOnType = false;

    void Append(StorageKind Kind)
    {
        auto Width = StorageWidth(Kind);
        auto Offset = (StorageBytes + Width - 1) & ~(Width - 1);
        // The first open field's own alignment already depends on its type.
        DependsOnType |= Kind == StorageKind::Runtime;
        Locations.push_back({DependsOnType ? UINT32_MAX : Offset, Kind});
        if (Kind == StorageKind::Boxed)
            TracedOffsets.push_back(Offset);
        StorageBytes = Offset + Width;
    }
};

struct BoundClassLayout : FieldStorageLayout
{
    std::map<std::string, std::uint32_t, std::less<>> FieldSlots, MethodSlots;
    std::vector<std::uint32_t> Targets;
    std::map<unsigned, std::vector<unsigned>> Interfaces;
};

enum class BindingKind : std::uint8_t
{
    Def,
    Var,
    Import,
    Type
};

struct DeclarationBinding
{
    BindingKind Kind;
    std::uint16_t Target = 0; // Def: function constant. Var and Type: type expression. Import: zero.
};

// 模块级字节码与类型声明容器，包含常量池、类/枚举布局、导入表及验证后元数据。
class FEATHER_API Module final
{
public:
    std::map<std::string, DeclarationBinding, std::less<>> Bindings;
    std::vector<TypeExpression> Types;

    const Bytecode::VerifiedFunction& Verification(const FunctionPrototype& Body) const
    {
        return *Verified.at(&Body);
    }

    TypeId InternType(TypeExpression Type);
    TypeId AddType(std::string_view Text, std::string_view Scope = {});
    std::string TypeName(TypeId Id) const;
    bool IsClosedType(TypeId Id) const;
    std::optional<std::uint32_t> DeclarationInitializer;
    void DeclareBinding(std::string Name, BindingKind Kind, std::uint32_t Target = UINT32_MAX);
    void RequireWritable(std::string_view Name) const;
    std::vector<MemberReference> FieldRefs, MethodRefs;
    std::vector<ImportedFunctionRef> ImportedFunctions;
    std::vector<EnumLayout> Enums;
    std::vector<ClassLayout> Classes;
    // Additional import paths to a canonical class, with the immediate dependency fingerprint.
    std::map<std::string, std::pair<std::string, std::uint64_t>, std::less<>> ClassAliases;
    std::optional<std::uint64_t> SourceIdentity;
    bool BytecodeStripped = false;
    std::uint32_t OriginalProgramSize = 0;
    std::uint64_t OriginalProgramFingerprint = 0;

    const auto& GetTypeLinks(bool Enum) const
    {
        return Enum ? LinkedEnums : LinkedTypes;
    }

    std::vector<Constant> Constants;
    std::uint32_t AddNumber(double Input);
    std::uint32_t AddByte(double Input);
    std::uint32_t AddString(std::string Input);
    std::uint32_t AddFunction(std::shared_ptr<FunctionPrototype> Input);
    void Validate() const;
    std::shared_ptr<const Module> FreezeModule() const;

    FieldLocation FieldStorage(unsigned Ref) const
    {
        return FieldLocations.at(Ref);
    }

    unsigned FieldSlot(unsigned Ref) const
    {
        return FieldSlots.at(Ref);
    }

    unsigned MethodSlot(unsigned Ref) const
    {
        return MethodSlots.at(Ref);
    }

    static std::uint64_t Fingerprint(std::span<const std::uint8_t> Bytes);
    bool Accepts(std::string_view Type, const Value& Input) const;

private:
    friend class Vm;
    friend class NativeModuleBuilder;
    std::map<const FunctionPrototype*, std::shared_ptr<const Bytecode::VerifiedFunction>> Verified;
    mutable std::vector<VmValue> FunctionImports;
    std::vector<BoundClassLayout> BoundClasses;
    std::vector<FieldLocation> FieldLocations;
    std::vector<std::uint32_t> FieldSlots, MethodSlots;
    void Validate(Module* Snapshot) const;
    bool Accepts(std::string_view Type, const Value& Input, bool ResolveImports) const;
    // Import initialization binds identities without changing published declarations.
    mutable std::unordered_map<std::string, std::pair<std::weak_ptr<const Module>, std::uint32_t>> LinkedTypes,
        LinkedEnums;
};

// 用于手动拼接字节码指令序列及回填跳转偏移的辅助构建器。
class FEATHER_API Builder final
{
public:
    std::size_t ABC(Op Code, std::uint16_t A = 0, std::uint16_t B = 0, std::uint16_t C = 0, std::uint8_t Flags = 0);
    std::size_t ABx(Op Code, std::uint16_t A, std::uint32_t Bx);
    std::size_t AsBx(Op Code, std::uint16_t A = 0, std::int32_t Delta = 0);
    void PatchJump(std::size_t Pc, std::size_t Target);

    std::size_t Offset() const
    {
        return Code.size();
    }

    std::vector<Instruction> Finish() &&
    {
        return std::move(Code);
    }

private:
    std::vector<Instruction> Code;
};

// 空闲钩子注册令牌：保持对象存活即维持注册，释放或重置时自动注销。
class FEATHER_API IdleRegistration final
{
    friend class Vm;

    explicit IdleRegistration(std::function<Value(double)> Hook) : Hook(std::move(Hook))
    {
    }

    std::function<Value(double)> Hook;
};

// 包装在 Vm::Idle 回调期间抛出的宿主异常。
class IdleCallbackFault final : public std::exception
{
public:
    FEATHER_API explicit IdleCallbackFault(std::exception_ptr Cause);

    const char* what() const noexcept override
    {
        return Message.c_str();
    }

    std::exception_ptr GetCause() const noexcept
    {
        return Cause;
    }

private:
    std::exception_ptr Cause;
    std::string Message;
};

// JIT 编译策略（关闭、按热点自动编译、急切编译）。
enum class JitMode
{
    Off,
    Auto,
    Eager
};

namespace Aot
{
struct NativeImage;
}
struct VmLifetime;

// Feather 虚拟机核心执行实例（不可拷贝/移动，非线程安全，需在单一拥有线程上操作）。
// 管理模块生命周期、字节码解释与 JIT/AOT 执行、分代 GC 堆、原生类型注册及调试控制器。
class FEATHER_API Vm final
{
public:
    explicit Vm(std::shared_ptr<Module> Program, std::size_t MaxScriptObjects = std::numeric_limits<std::size_t>::max(),
                std::size_t MaxInstructionsPerInvocation = std::numeric_limits<std::size_t>::max());
    ~Vm();
    void SetScriptArgs(std::vector<std::string> Arguments);
    const std::vector<std::string>& GetScriptArgs() const;
    void SetExitCode(int Code);
    int GetExitCode() const;
    void SetJitMode(JitMode Mode);
    JitMode GetJitMode() const;
    std::size_t GetJitCompiledFunctionCount() const;
    Vm(const Vm&) = delete;
    Vm& operator=(const Vm&) = delete;
    Vm(Vm&&) = delete;
    Vm& operator=(Vm&&) = delete;
    // 执行主模块指定常量索引对应的函数并返回结果或错误值。
    Value Run(std::uint32_t FunctionConstant, const std::vector<Value>& Arguments = {});
    bool IsCallable(const Value& Target) const;
    ScriptFunctionAddress GetFunctionAddress(const Value& Function) const;
    // 按脚本可调用对象及元调用（metacall）规则调用目标值，并受当前指令预算约束。
    Value Call(Value Target, std::vector<Value> Arguments = {});
    // 序列化跨线程传递的实参列表；本调用必须在所属 VM 线程执行，仅序列化后的字节流可跨线程传递。
    std::vector<std::uint8_t> SerializeArguments(std::span<const Value> Arguments) const;
    // 反序列化跨线程实参列表；若需跨 GC 保留返回的脚本对象，请使用 AddToRoot 固定。
    std::vector<Value> DeserializeArguments(std::span<const std::uint8_t> Bytes);
    Value GetFunctionConstant(const Module& Owner, std::uint32_t Index) const;

    Value GetTypeModule() const
    {
        return ExportValue(BuiltinTypeModule);
    }

    Value GetVmModule() const
    {
        return ExportValue(BuiltinVmModule);
    }

    const std::vector<std::string>& GetModulePaths() const;
    void SetModulePaths(std::vector<std::string> Paths);
    // 注册空闲轮询钩子：Hook 返回 bool（是否完成工作）或 Error，单次调用应执行有界且非阻塞的工作。
    std::shared_ptr<IdleRegistration> RegisterIdleHook(std::function<Value(double)> Hook);
    // 在指定秒数内驱动已注册的空闲钩子循环，用于异步/事件集成。
    Value Idle(double Seconds, std::function<double()> Monotonic = {}, std::function<void(double)> Wait = {});
    void LoadModule(std::string Id, std::shared_ptr<Module> Source, std::vector<std::string> Exports = {},
                    std::span<const std::uint8_t> Identity = {});
    bool IsModuleBuiltFrom(std::string_view Id, const std::shared_ptr<Module>& Source,
                           std::span<const std::uint8_t> Identity = {}) const;
    Value RunModule(std::string_view Id, std::uint32_t FunctionConstant, const std::vector<Value>& Arguments = {});
    Value InitializeModule(std::string_view Id, std::uint32_t Initializer);
    Value CreateEnumNamespace(std::shared_ptr<const Module> Owner, std::uint32_t Index);
    Value GetModuleGlobal(std::string_view Id, const std::string& Name) const;
    void SetModuleGlobal(std::string_view Id, std::string Name, Value Input);
    Value GetModuleNamespace(std::string_view Id) const;
    std::string GetActiveModuleId() const;
    NativeObjectType* FindNativeObjectType(const NativeTypeId& Id) const;

    std::any& ModuleState(const NativeModuleGuid& Id)
    {
        return NativeStates[Id.Bytes];
    }

    template <class Type, class... Arguments> Type& CreateNativeObjectType(Arguments&&... Input)
    {
        static_assert(std::is_base_of_v<NativeObjectType, Type>);
        auto Owned = std::make_shared<Type>(*this, std::forward<Arguments>(Input)...);
        auto* Result = Owned.get();
        RegisterNativeObjectType(std::move(Owned));
        return *Result;
    }

    bool IsBuiltFrom(const std::shared_ptr<Module>& Source) const
    {
        return SourceProgram == Source;
    }

    ScriptObject* CreateScriptObject();
    ScriptObject* CreateInstance(const std::shared_ptr<const Module>& Owner, std::uint32_t Index,
                                 const TypeDescriptor* InstanceType = nullptr);
    const TypeDescriptor* BindType(const Module& Owner, TypeId Id, const TypeDescriptor* Environment = nullptr);
    bool Accepts(const TypeDescriptor& Type, const Value& Input);
    const TypeDescriptor* NativeInstanceEnvironment(const NativeObject& Input) const;
    const TypeDescriptor* TypeOfInstance(const Value& Input) const;
    const TypeDescriptor* NativeMemberType(const TypeDescriptor& Environment, std::string_view Member);

    const TypeDescriptor* GetNativeTypeEnvironment() const
    {
        return NativeEnvironment;
    }

    Value CallFactory(Value Target, std::vector<Value> Arguments, const TypeDescriptor& Environment);
    ScriptObject* CreateArray(const TypeDescriptor* Element = nullptr);
    const TypeDescriptor* PrimitiveDescriptor(ValueType Type);
    const TypeDescriptor* NativeDescriptor(const NativeTypeId& Type);
    VmValue ImportValue(const Value& Input);
    static Value ExportValue(VmValue Input);
    Value GetGlobal(const std::string& Name) const;
    std::optional<SourceLocation> GetErrorLocation(const Value& Input) const;

    // 返回最近一次未捕获执行故障的源码位置；新一轮外层执行开始时重置。
    std::optional<SourceLocation> GetFaultLocation() const
    {
        return FaultLocation;
    }
#if FEATHER_ENABLE_DEBUGGER
    // 调试控制器在 VM 执行线程上回调；仅可在 VM 空闲时替换。
    void SetDebugController(std::shared_ptr<VmDebugController> Input);

    std::shared_ptr<VmDebugController> GetDebugController() const
    {
        return DebugController;
    }
#endif

    void SetGlobal(std::string Name, Value Input);
    void RegisterNativeFunction(std::string Name, std::shared_ptr<NativeObject> Input);
    // 将值固定到宿主 GC 根表并返回 RAII 句柄，防止关联脚本对象被回收。
    RootHandle AddToRoot(Value Input);
    void RegisterNativeObject(const std::shared_ptr<NativeObject>& Input);
    // 在 VM 空闲时强制执行一次完整 GC（Major）；运行期间达到阈值时也会在安全指令边界自动触发。
    std::size_t CollectGarbage();
    // 供宿主事件循环（如 window.Run）在每帧回调结束且 C++ 栈无未 Root 的 ScriptObject 时触发挂起 GC。
    std::size_t CollectGarbageAtHostSafepoint();
    GcStatistics GetGcStatistics() const;
    void AdjustExternalMemory(std::int64_t Delta) noexcept;

    std::size_t GetYoungObjectCount() const noexcept
    {
        return YoungScriptHeap.size() + Nursery.AllocatedObjects + SurvivalBlockObjectCount;
    }

    std::size_t GetOldObjectCount() const noexcept
    {
        return OldScriptHeap.size() + OldBlockObjectCount;
    }

    std::size_t GetScriptObjectCount() const
    {
        return GetYoungObjectCount() + GetOldObjectCount();
    }

    // 可选的宿主侧浅层归属校验，确认脚本对象、函数及带类型原生对象属于当前 VM。
    void ValidateOwnedValue(const Value& Input) const;

    std::uint32_t GetNativeCallDepth() const
    {
        return ActiveNativeCalls;
    }

private:
    friend struct RuntimeBridge;
    friend struct FunctionRuntime;
    friend class RootHandle;
    friend class ByteBufferLibrary;
    friend class NativeObjectType;
    friend class ScriptObject;
    friend struct ObjectShape;
    friend class VmDebugContext;
    friend class MessageValueArchive;
    friend struct Protocol::ScriptJsonCodec;
    VmValue MakeClosure(std::shared_ptr<FunctionObject>, std::span<const VmValue>, const TypeDescriptor* = nullptr);
    ScriptObject* AllocateScriptObject(const TypeDescriptor* Type, ObjectShape* Shape);
    static constexpr std::size_t ShortStringLength = 32;
    static constexpr std::size_t ShortStringCapacity = 4096;
    VmString* AllocateString(std::size_t Length, std::size_t Hash = 0);
    VmValue BoxString(std::string_view Text);
    VmValue FindShortString(std::string_view Text) const noexcept;
    VmValue FindShortString(std::string_view Text, std::size_t Hash) const noexcept;
    VmValue NewString(std::string_view Text, std::size_t Hash = 0);
    template <class Word> VmValue ConcatStrings(const Word* Parts, size_t Count);
    template <bool Allocate> VmValue ConcatStrings(VmString* Left, VmString* Right);
    VmNativeBox* BoxNative(const std::shared_ptr<NativeObject>& Native, ModuleInstance* Instance = nullptr);
    void BindImport(const Module& Importer, const std::string& Alias, VmValue Value);
    void BindConstants(const std::shared_ptr<const Module>& Owner, bool Rooted, ModuleInstance* Instance = nullptr);

    void MaybeCollectGarbage()
    {
        if (CollectionPending)
            CollectGarbageIfSafe();
    }

    void CollectGarbageIfSafe();
    bool CanCollectDuringRun() const;
    bool MajorCollectionDue() const;
    void RefreshCollectionPending();

    void CheckWrapperPressure()
    {
        if (!GcSuppressionDepth && OldStringHeap.size() + NativeHeap.size() >= NextWrapperSweep)
        {
            CollectionPending = true;
            SyncYoungFastLimit();
        }
    }

    void CheckStringPressure()
    {
        if (!GcSuppressionDepth && YoungStringHeap.size() >= NextYoungStringSweep)
        {
            CollectionPending = true;
            SyncYoungFastLimit();
        }
    }

    void SyncYoungFastLimit() noexcept
    {
        const auto Young = GetYoungObjectCount();
        const auto Total = GetScriptObjectCount();
        if (CollectionPending || !Nursery.Current || Young >= NextMinorCollectionCount || Total >= ScriptObjectLimit)
            Nursery.FastLimit = nullptr;
        else
        {
            const std::size_t RemYoung = NextMinorCollectionCount - Young;
            const std::size_t RemLimit = ScriptObjectLimit - Total;
            const std::size_t Rem = std::min(RemYoung, RemLimit);
            const std::size_t MaxObjectsInBlock = NurseryBlock::BlockBytes / sizeof(ScriptObject);
            if (Rem > MaxObjectsInBlock)
                Nursery.FastLimit = Nursery.ActiveEnd;
            else
                Nursery.FastLimit = std::min(Nursery.ActiveEnd, Nursery.Cursor + Rem * sizeof(ScriptObject));
        }
        if (CollectionPending || NextMinorCollectionCount == 0)
            YoungScriptHeap.FastLimit = YoungScriptHeap.Data;
        else
        {
            const std::size_t Cap = static_cast<std::size_t>(YoungScriptHeap.Limit - YoungScriptHeap.Data);
            const std::size_t MaxBeforeTrigger = NextMinorCollectionCount - 1;
            YoungScriptHeap.FastLimit = YoungScriptHeap.Data + std::min(Cap, MaxBeforeTrigger);
        }
    }

    Value RunGcSuppressed(const Value& Callable);
    Value CollectMemoryStatsValue();
    Value CollectHeapSummaryValue(std::size_t Limit);
    void MaybeIdleCollect(double RemainingSeconds);
    Value CallNative(NativeObject& Target, std::span<const Value> Arguments);
    enum class Collection
    {
        Minor,
        Major
    };
    std::size_t CollectGarbageImpl(Collection Kind);
    std::size_t Sweep(Collection Kind, std::size_t Promotions, std::span<ScriptObject* const> NextRemembered);
    void UpdateCollectionThresholds(Collection Kind);
    void Remember(ScriptObject* Object) noexcept;
    void RemoveFromRoot(std::uint64_t Token);
    void RegisterNativeObjectType(std::shared_ptr<NativeObjectType> Input);
    bool OwnsScript(const Value& Input) const;
#if FEATHER_ENABLE_DEBUGGER
    Value EvaluateDebugExpression(ExecutionState& PausedExecution, std::size_t FrameId,
                                  const std::shared_ptr<Module>& EvaluationProgram, std::uint32_t FunctionConstant,
                                  const std::vector<Value>& Arguments);
#endif

    struct Dispatch;
    friend class Foreign::Detail::Callback;
    Value CallVmValues(ExecutionState& State, const FunctionRuntime& Target, std::span<const VmValue> Arguments);
    Value Execute(ExecutionState& Execution, bool CheckedCallback = false);
#if FEATHER_ENABLE_DEBUGGER
    void ReachDebugSafePoint(ExecutionState& Execution);
    void ReachDebugError(ExecutionState& Execution, const Value& Error, DebugErrorOrigin Origin,
                         std::size_t InstructionPc);
    void NotifyDebugExecutionFinished(bool Faulted);
#endif

    std::map<std::array<std::uint8_t, 16>, std::any> NativeStates;
    NativeObjectType* BuiltinBufferType = nullptr;
    std::vector<std::shared_ptr<NativeObjectType>> OwnedNativeTypes;
    std::unordered_map<NativeTypeId, NativeObjectType*, NativeTypeIdHash> NativeTypes;
    std::shared_ptr<const Module> Program;
    std::shared_ptr<Module> SourceProgram;
#if FEATHER_ENABLE_AOT
    friend struct Aot::NativeImage;
    void ActivateAot();
#endif
    std::vector<VmValue> ConstantValues;
    std::vector<std::unique_ptr<ObjectShape>> Shapes;

    struct InterfaceTableEntry
    {
        const TypeDescriptor* Interface = nullptr;
        const VmValue* Methods = nullptr;
    };

    struct ClassLayout
    {
        const TypeDescriptor* Type;
        std::unique_ptr<ObjectShape> Shape;
        std::vector<VmValue> Defaults;
        std::vector<unsigned> ArrayDefaults;
        std::shared_ptr<const Module> Owner;
        std::uint32_t Index;
        std::unique_ptr<FieldStorageLayout> ResolvedStorage;
        std::vector<const TypeDescriptor*> Fields;
        std::map<const TypeDescriptor*, std::vector<unsigned>> Interfaces;
        std::vector<VmValue> VTable;
        std::vector<VmValue> InterfaceMethodPool;
        std::vector<InterfaceTableEntry> InterfaceTable;
    };

    ScriptObject* AllocateArray(const TypeDescriptor& Application);
    ScriptObject* AllocateInstance(const ClassLayout& Layout, bool WarmOnly = false);
    std::unordered_map<const TypeDescriptor*, ClassLayout> ClassLayouts;
    ScriptObject* AllocateTyped(Op Opcode, Codegen::TypeGuard& Guard, bool WarmOnly);
    TypeBindings* BindingsFor(const Module& Owner);
    void PrebindTypes(const Module& Owner);
    void InvalidateTypeBindings();
    const TypeDescriptor* ResolveType(const Module& Owner, TypeId Id, const TypeDescriptor* Environment);
    const TypeDescriptor* InternDescriptor(TypeDescriptor Input)
    {
        auto [It, Inserted] = Descriptors.insert(std::move(Input));
        if (Inserted)
        {
            It->ChildData = It->Children.data();
            It->ChildCount = static_cast<std::uint32_t>(It->Children.size());
        }
        return &*It;
    }
    std::set<TypeDescriptor> Descriptors;
    std::unordered_map<const Module*, std::shared_ptr<const Module>> TypeOwners;
    using NativeTypeEntry = std::pair<std::weak_ptr<NativeObject>, const TypeDescriptor*>;
    std::unordered_map<const NativeObject*, NativeTypeEntry> NativeInstanceTypes;
    const TypeDescriptor* DeclarationType(const Module& Owner, std::string_view Name);
    Value CallInEnvironment(Value Target, std::vector<Value> Arguments, const TypeDescriptor* Environment,
                            ExecutionState* GcParent = nullptr);
    struct NativeMemberKey
    {
        const TypeDescriptor* Environment;
        std::string Member;
    };
    struct NativeMemberKeyView
    {
        const TypeDescriptor* Environment;
        std::string_view Member;
    };
    struct NativeMemberKeyHash
    {
        using is_transparent = void;
        std::size_t operator()(const NativeMemberKey& K) const noexcept
        {
            return std::hash<const void*>{}(K.Environment) ^ (std::hash<std::string_view>{}(K.Member) * 1099511628211ULL);
        }
        std::size_t operator()(const NativeMemberKeyView& K) const noexcept
        {
            return std::hash<const void*>{}(K.Environment) ^ (std::hash<std::string_view>{}(K.Member) * 1099511628211ULL);
        }
    };
    struct NativeMemberKeyEqual
    {
        using is_transparent = void;
        bool operator()(const NativeMemberKey& A, const NativeMemberKey& B) const noexcept
        {
            return A.Environment == B.Environment && A.Member == B.Member;
        }
        bool operator()(const NativeMemberKey& A, const NativeMemberKeyView& B) const noexcept
        {
            return A.Environment == B.Environment && A.Member == B.Member;
        }
        bool operator()(const NativeMemberKeyView& A, const NativeMemberKey& B) const noexcept
        {
            return A.Environment == B.Environment && A.Member == B.Member;
        }
    };
    std::unordered_map<const NativeObjectType*, std::pair<const Module*, std::uint32_t>> NativeDeclarations;
    std::unordered_map<NativeMemberKey, const TypeDescriptor*, NativeMemberKeyHash, NativeMemberKeyEqual>
        NativeMemberTypeCache;
    const TypeDescriptor* NativeEnvironment = nullptr;
    const TypeDescriptor* ProjectType(const TypeDescriptor& Actual, const TypeDescriptor& Base);
    ObjectShape* RootShape = nullptr;

    // Exact word-sized bins serve objects and growable payloads. The pool
    // outlives both heaps, including during exception unwinding.
    struct StoragePool
    {
        struct Link
        {
            Link* Next;
        };

        static constexpr std::size_t Unit = sizeof(VmValue);
        static constexpr std::size_t MaxBytes = 512;
        static std::size_t AllocationSize(std::size_t Bytes) noexcept;
        void* Allocate(std::size_t Bytes);
        void Release(void* Data, std::size_t Bytes) noexcept;
        std::array<Link*, MaxBytes / Unit> Free{};
        std::vector<std::unique_ptr<std::byte[]>> Slabs;
    } Pool;

    struct RecycleObject
    {
        void operator()(ScriptObject* Object) const noexcept;
    };

    // 标准布局新生代指针表：暴露 End / FastLimit 供 AOT 分配快路径做单次指针比较与直接写入。
    struct YoungHeap
    {
        ScriptObject** Data = nullptr;
        ScriptObject** End = nullptr;
        ScriptObject** Limit = nullptr;
        ScriptObject** FastLimit = nullptr;

        YoungHeap() = default;
        YoungHeap(const YoungHeap&) = delete;
        YoungHeap& operator=(const YoungHeap&) = delete;
        ~YoungHeap();

        std::size_t size() const noexcept
        {
            return static_cast<std::size_t>(End - Data);
        }
        bool empty() const noexcept
        {
            return End == Data;
        }
        ScriptObject** begin() noexcept
        {
            return Data;
        }
        ScriptObject** end() noexcept
        {
            return End;
        }
        ScriptObject* const* begin() const noexcept
        {
            return Data;
        }
        ScriptObject* const* end() const noexcept
        {
            return End;
        }
        ScriptObject* back() const noexcept
        {
            return *(End - 1);
        }
        ScriptObject* operator[](std::size_t Index) const noexcept
        {
            return Data[Index];
        }
        void push_back(ScriptObject* Object);
        void truncate(ScriptObject** NewEnd) noexcept
        {
            End = NewEnd;
        }
    };

    // 16KB 对齐的块式非移动内存块：支持线性 bump-pointer 分配、位运算 O(1) 块定位、全死块 O(1) 批量回收与块内死洞复用。
    struct alignas(64) NurseryBlock
    {
        static constexpr std::size_t BlockBytes = 16384;
        static constexpr std::size_t Mask = ~(BlockBytes - 1);
        static constexpr std::size_t HeaderBytes = 128;
        static constexpr std::size_t MaxObjectBytes = 4096;
        static constexpr std::size_t MinHoleBytes = 256;
        static constexpr std::size_t MinRecyclableBytes = 4096;

        struct Hole
        {
            std::byte* Start;
            std::byte* End;
        };

        std::byte* Cursor = nullptr;
        std::byte* End = nullptr;
        std::uint32_t LiveCount = 0;
        std::uint32_t FreeBytes = 0;
        std::uint8_t Generation = 0; // 0 = Young, 1 = Survival, 2 = Old
        bool HasYoung = false;
        bool InRecyclableList = false;
        std::size_t ActiveHoleIndex = 0;
        std::vector<ScriptObject*> Externals;
        std::vector<Hole> Holes;

        std::byte* Start() noexcept
        {
            return reinterpret_cast<std::byte*>(this) + HeaderBytes;
        }

        const std::byte* Start() const noexcept
        {
            return reinterpret_cast<const std::byte*>(this) + HeaderBytes;
        }

        void Reset() noexcept
        {
            Cursor = Start();
            End = reinterpret_cast<std::byte*>(this) + BlockBytes;
            LiveCount = 0;
            FreeBytes = 0;
            Generation = 0;
            HasYoung = false;
            InRecyclableList = false;
            ActiveHoleIndex = 0;
            Externals.clear();
            Holes.clear();
        }

        void CommitActiveHole(std::byte* ActiveCursor) noexcept
        {
            if (ActiveHoleIndex < Holes.size())
            {
                Holes[ActiveHoleIndex].Start = ActiveCursor;
                ActiveHoleIndex = Holes.size();
            }
        }

        template <class Fn> void ForEachObject(std::byte* ActiveCursor, Fn&& Visitor)
        {
            const std::byte* const Limit = ActiveCursor && Generation != 2 ? ActiveCursor : Cursor;
            std::size_t HoleIdx = 0;
            const std::size_t HoleCount = Holes.size();
            std::byte* P = Start();
            while (P < Limit)
            {
                if (HoleIdx < HoleCount)
                {
                    const auto& H = Holes[HoleIdx];
                    const std::byte* GapStart =
                        (ActiveCursor && Generation == 2 && HoleIdx == ActiveHoleIndex) ? ActiveCursor : H.Start;
                    if (P >= GapStart)
                    {
                        P = H.End;
                        ++HoleIdx;
                        continue;
                    }
                }
                auto* Obj = reinterpret_cast<ScriptObject*>(P);
                const auto Step = (Obj->AllocationSize() + 7u) & ~std::size_t(7);
                Visitor(Obj);
                P += Step;
            }
        }

        template <class Fn> void ForEachObject(const std::byte* ActiveCursor, Fn&& Visitor) const
        {
            const std::byte* const Limit = ActiveCursor && Generation != 2 ? ActiveCursor : Cursor;
            std::size_t HoleIdx = 0;
            const std::size_t HoleCount = Holes.size();
            const std::byte* P = Start();
            while (P < Limit)
            {
                if (HoleIdx < HoleCount)
                {
                    const auto& H = Holes[HoleIdx];
                    const std::byte* GapStart =
                        (ActiveCursor && Generation == 2 && HoleIdx == ActiveHoleIndex) ? ActiveCursor : H.Start;
                    if (P >= GapStart)
                    {
                        P = H.End;
                        ++HoleIdx;
                        continue;
                    }
                }
                const auto* Obj = reinterpret_cast<const ScriptObject*>(P);
                const auto Step = (Obj->AllocationSize() + 7u) & ~std::size_t(7);
                Visitor(Obj);
                P += Step;
            }
        }

        static NurseryBlock* FromObject(ScriptObject* Object) noexcept
        {
            return reinterpret_cast<NurseryBlock*>(reinterpret_cast<std::uintptr_t>(Object) & Mask);
        }

        static const NurseryBlock* FromObject(const ScriptObject* Object) noexcept
        {
            return reinterpret_cast<const NurseryBlock*>(reinterpret_cast<std::uintptr_t>(Object) & Mask);
        }

        void RegisterExternal(ScriptObject* Object)
        {
            if (!(Object->State & ScriptHasExternal))
            {
                Object->State |= ScriptHasExternal;
                Externals.push_back(Object);
            }
        }
    };

    // 标准布局块式新生代线性分配器：暴露 Cursor / FastLimit / AllocatedObjects 供 AOT 单次比较分配。
    struct NurseryAllocator
    {
        std::byte* Cursor = nullptr;
        std::byte* FastLimit = nullptr;
        NurseryBlock* Current = nullptr;
        std::size_t AllocatedObjects = 0;
        std::byte* ActiveEnd = nullptr;
    };

    NurseryBlock* AcquireNurseryBlock();
    void AcquireNurserySpace(std::size_t AlignedBytes);
    static void DestroyNurseryBlock(NurseryBlock* Block) noexcept;
    void ReleaseBlockObjectExternal(ScriptObject* Object) noexcept;

    using GenerationHeap = std::vector<std::unique_ptr<ScriptObject, RecycleObject>>;
    NurseryAllocator Nursery;
    YoungHeap YoungScriptHeap;
    GenerationHeap OldScriptHeap;
    std::vector<NurseryBlock*> YoungBlocks;
    std::vector<NurseryBlock*> SurvivalBlocks;
    std::vector<NurseryBlock*> OldBlocks;
    std::vector<NurseryBlock*> RecyclableBlocks;
    std::vector<NurseryBlock*> ActiveRecycledBlocks;
    std::vector<NurseryBlock*> FreeBlocks;
    std::unordered_set<const NurseryBlock*> BlockRegistry;
    std::size_t SurvivalBlockObjectCount = 0;
    std::size_t OldBlockObjectCount = 0;
    friend struct NativeObjectLayout;
    void* ScriptObjectVptr = nullptr;
    ScriptObject* RememberedHead = nullptr;
    // Hot allocation, GC and dispatch state packed right after RememberedHead.
    bool CollectionPending = false, MajorOnNurseryFull = false;
    std::uint32_t GcSuppressionDepth = 0;
    std::uint32_t ActiveRuns = 0;
    std::uint32_t ActiveNativeCalls = 0;
    ExecutionState* ActiveExecution = nullptr;
    std::size_t TotalAllocatedScriptObjects = 0;
    std::size_t NextMinorCollectionCount = 0;
    std::size_t ScriptObjectLimit;
    std::size_t InstructionsRemaining = 0;
    std::vector<VmString*> YoungStringHeap;
    std::vector<VmString*> OldStringHeap;
    std::size_t NextYoungStringSweep = 4096;
    // Both intern tables are weak. Single bytes need no hashing or string comparison.
    std::array<VmString*, 256> ByteStrings{};

    struct FlatStringTable
    {
        static constexpr std::size_t Buckets = 8192;
        static constexpr std::size_t Mask = Buckets - 1;

        struct Slot
        {
            std::size_t Hash = 0;
            VmString* Box = nullptr;
        };

        std::unique_ptr<Slot[]> Slots = std::make_unique<Slot[]>(Buckets);
        std::size_t Count = 0;

        std::size_t size() const noexcept
        {
            return Count;
        }

        VmString* Find(std::string_view Text, std::size_t Hash) const noexcept
        {
            auto I = Hash & Mask;
            while (auto* Box = Slots[I].Box)
            {
                if (Slots[I].Hash == Hash && Box->Length == Text.size() &&
                    (Text.empty() || std::memcmp(Box->Data, Text.data(), Text.size()) == 0))
                    return Box;
                I = (I + 1) & Mask;
            }
            return nullptr;
        }

        bool Insert(VmString* Box, std::size_t Hash) noexcept
        {
            if (Count >= ShortStringCapacity)
                return false;
            auto I = Hash & Mask;
            while (Slots[I].Box)
            {
                if (Slots[I].Box == Box)
                    return false;
                I = (I + 1) & Mask;
            }
            Slots[I] = {Hash, Box};
            ++Count;
            return true;
        }

        void Erase(VmString* Box) noexcept
        {
            auto I = Box->Hash & Mask;
            while (auto* Current = Slots[I].Box)
            {
                if (Current == Box)
                {
                    --Count;
                    auto Gap = I;
                    while (true)
                    {
                        I = (I + 1) & Mask;
                        auto* Next = Slots[I].Box;
                        if (!Next)
                        {
                            Slots[Gap] = {};
                            return;
                        }
                        const auto Home = Slots[I].Hash & Mask;
                        if (((I - Home) & Mask) >= ((I - Gap) & Mask))
                        {
                            Slots[Gap] = Slots[I];
                            Gap = I;
                        }
                    }
                }
                I = (I + 1) & Mask;
            }
        }
    } ShortStrings;

    struct ConcatEntry
    {
        VmString *Left, *Right, *Result;
    };

    std::array<ConcatEntry, 512> ShortConcats{};
    std::unordered_map<const NativeObject*, VmNativeBox> NativeHeap;
    std::size_t NextWrapperSweep = 1024;
    NativeObjectType* HostFunctionType;
    VmValue BuiltinImport;
    VmValue BuiltinTypeModule;
    const VmValue* FindScriptMethod(const ScriptObject& Object, const std::string& Name,
                                    std::uint32_t* FunctionConstant = nullptr) const;
    const VmValue* FindSiteMethod(const Frame& Current, std::size_t Pc, const ScriptObject& Receiver,
                                  const std::string& Name);
    VmValue BuiltinArray;
    VmValue BuiltinByteBuffer; // Fixed-length writable storage, also used by native modules.
    VmValue BuiltinVmModule;
    std::unordered_map<std::string, VmValue> Globals;
    std::unordered_map<std::string, std::shared_ptr<ModuleInstance>> LoadedModules;
    std::unordered_map<const Module*, std::shared_ptr<ModuleInstance>> ModuleByProgram;

    struct ErrorOrigin
    {
        std::weak_ptr<Object> Lifetime;
        SourceLocation Source;
    };

    std::unordered_map<const ErrorObject*, ErrorOrigin> ErrorLocations;
    std::optional<SourceLocation> FaultLocation;
    std::exception_ptr FaultException;
    const std::exception* FaultObject = nullptr;
#if FEATHER_ENABLE_DEBUGGER
    std::shared_ptr<VmDebugController> DebugController;
    std::uint32_t DebugCallbackSuppression = 0;

    bool HasDebugger() const
    {
        return static_cast<bool>(DebugController);
    }
#else
#if defined(FEATHER_CONFIG_DEBUGGER) && FEATHER_CONFIG_DEBUGGER
    std::shared_ptr<void> DebugControllerReserved;
    std::uint32_t DebugCallbackSuppressionReserved = 0;
#endif
    static constexpr bool HasDebugger()
    {
        return false;
    }
#endif
    std::unordered_map<std::uint64_t, Value> HostRoots;
    std::vector<std::weak_ptr<NativeObject>> NativeRegistry;
    std::vector<std::weak_ptr<NativeObject>> GeneralNativeObjects;
    std::vector<ClosureObject*> YoungClosures;
    std::vector<VmString*> YoungConstantStrings;
    std::size_t NextNativeRegistrySweep = 0;
    std::shared_ptr<VmLifetime> Lifetime;
    std::uint64_t NextRootToken = 1;
    friend FEATHER_API void RegisterModuleImport(Vm&, ModuleImportCallback);
    std::shared_ptr<ModuleImportCallback> ImportCallback;
    std::vector<std::string> ScriptArgs;
    int ExitCode = 0;
    std::size_t NurseryAllowance = 1024;
    std::size_t NextMajorCollectionCount = 0;
    std::size_t MinorCollectionCount = 0, MajorCollectionCount = 0;
    std::size_t TotalCollectedScriptObjects = 0;
    std::size_t ExternalMemoryBytes = 0;
    std::size_t NextExternalMemorySweep = 16 * 1024 * 1024;
    std::size_t LastMajorOldCount = 0;
    std::size_t LastMajorNativeCount = 0;
    std::int64_t LastMajorCollectionNs = 0;
    bool IdleMajorCollectionDue = false;
    std::size_t InstructionLimit;
    std::vector<std::weak_ptr<IdleRegistration>> IdleHooks;
    std::size_t NextIdleHook = 0;
    bool IdleDispatching = false;
    std::shared_ptr<NativeObject> GcCollect, GcRunSuppressed;
};

} // namespace Feather
