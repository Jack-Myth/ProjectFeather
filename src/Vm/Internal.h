// 定义 VM 运行时内部数据结构：涵盖 ScriptObject 写屏障与数组内联操作、ObjectShape（hidden class）、
// FunctionRuntime、闭包对象、模块实例、紧凑调用帧（Frame / FrameStack）以及 ExecutionState。
#pragma once
#include "../Value/BuiltinMethod.h"

#include "VmValue.hpp"
#include "../Codegen/Sites.h"
#include "../Bytecode/Verifier.h"
#include "../Codegen/RuntimeAbi.h"
#if FEATHER_ENABLE_AOT
#include "../Aot/Format.h"
#endif
#include <algorithm>

#include <unordered_set>

// 跨编译器强制尾调用属性：支持 Clang / MSVC 14.50+ / GCC 15+；Debug 或不支持的编译器自动回退至 switch 分派。
#if defined(NDEBUG) && defined(__has_cpp_attribute)
#if defined(__clang__) && __has_cpp_attribute(clang::musttail)
#define FEATHER_MUSTTAIL [[clang::musttail]]
#define FEATHER_HAS_MUSTTAIL 1
#elif defined(_MSC_VER) && __has_cpp_attribute(msvc::musttail)
#define FEATHER_MUSTTAIL [[msvc::musttail]]
#define FEATHER_HAS_MUSTTAIL 1
#elif defined(__GNUC__) && __has_cpp_attribute(gnu::musttail)
#define FEATHER_MUSTTAIL [[gnu::musttail]]
#define FEATHER_HAS_MUSTTAIL 1
#endif
#endif
#ifndef FEATHER_HAS_MUSTTAIL
#define FEATHER_MUSTTAIL
#define FEATHER_HAS_MUSTTAIL 0
#endif

namespace Feather
{
bool AcceptsReflectionType(std::string_view Type, const Value& Input);

// 分代 GC 写屏障：当老年代（Old）对象写入指向脚本对象或字符串的引用时将其加入记忆集。
inline bool ScriptObject::NeedsWriteBarrier(VmValue Input) const noexcept
{
    return (Input.IsScriptObject() || Input.IsString()) && Age == ScriptAge::Old;
}

inline void ScriptObject::WriteBarrier(VmValue Input) noexcept
{
    if (NeedsWriteBarrier(Input)) [[unlikely]]
        Owner->Remember(this);
}

inline const TypeDescriptor* ScriptObject::ArrayElementType() const noexcept
{
    return InstanceType->Children[1];
}

inline bool ScriptObject::AcceptsElement(VmValue Input) const
{
    if (Input.IsRaised())
        return false;
    if (ElementMask)
        return ElementMask == UINT8_MAX || (ElementMask & TypeBit(Input.ValueTypeTag()));
    return Owner->Accepts(*ArrayElementType(), Vm::ExportValue(Input));
}

inline void ScriptObject::PrepareArrayWrite(VmValue Input)
{
    if (Elements().StoreMask != ElementMask && !(Elements().StoreMask & TypeBit(Input.ValueTypeTag())))
    {
        WidenArray();
        Elements().StoreMask = ElementMask;
    }
}

inline VmValue ScriptObject::SetArrayValue(std::size_t Index, VmValue Input)
{
    if (!AcceptsElement(Input))
        return Input.IsRaised() ? Input : Owner->ImportValue(Value::Error("invalid array element"));
    CommitArrayWrite(Index, Input);
    return Input;
}

inline bool ScriptObject::AppendArrayValue(VmValue Input)
{
    if (!AcceptsElement(Input))
        return false;
    CommitArrayAppend(Input);
    return true;
}

inline void ScriptObject::CommitArrayWrite(std::size_t Index, VmValue Input)
{
    PrepareArrayWrite(Input);
    Elements().Set(Index, Input);
    if (Elements().Kind == StorageKind::Boxed)
        WriteBarrier(Input);
}

inline void ScriptObject::CommitArrayAppend(VmValue Input)
{
    PrepareArrayWrite(Input);
    if (Elements().Size == Elements().Capacity)
        GrowArray();
    Elements().Set(Elements().Size, Input);
    ++Elements().Size;
    if (Elements().Kind == StorageKind::Boxed)
        WriteBarrier(Input);
}

inline std::optional<std::size_t> ScriptObject::GetArrayIndex(double Key) const
{
    // 有序区间比较在整数转换前即可自然过滤 NaN 与无穷大。
    if (!(Key >= 0 && Key < static_cast<double>(static_cast<std::ptrdiff_t>(Elements().Size))))
        return {};
    const auto Index = static_cast<std::ptrdiff_t>(Key);
    if (static_cast<double>(Index) != Key)
        return {};
    return Index;
}

// 对象的隐藏类（shape/hidden class），描述字段到槽位的映射及新增字段时的转移边；超限时对象退化为字典。
struct ObjectShape
{
    static constexpr std::size_t MaxFields = 64;
    static constexpr std::size_t MaxTransitions = 32;
    static constexpr std::size_t MaxVmShapes = 65536;

    std::size_t AllocationBytes = sizeof(ScriptObject) + ScriptObject::InlineSlotCount * sizeof(VmValue);
    const FieldStorageLayout* Layout = nullptr;
    const FieldLocation* Locations = nullptr;
    // 指向 VM 稳定存储的 ClassLayouts 表项，生命周期覆盖所有类实例。
    const Vm::ClassLayout* Class = nullptr;
    // 方法内联缓存键：脚本类所有泛型实例化共享同一声明类身份，开放对象使用自身 Shape 指针。
    const void* MethodKey = this;
    // 静态冻结的虚方法表与接口方法表，供 JIT / AOT / 解释器做零哈希 O(1) 虚调用与超多态接口分发。
    const VmValue* VTable = nullptr;
    const Vm::InterfaceTableEntry* Interfaces = nullptr;
    std::uint32_t VTableSize = 0;
    std::uint32_t InterfaceCount = 0;
    std::unordered_map<ScriptObject::Key, std::uint32_t, ScriptObject::KeyHash, std::equal_to<>> FieldSlots;
    std::unordered_map<ScriptObject::Key, ObjectShape*, ScriptObject::KeyHash, std::equal_to<>> Transitions;
};

inline VmValue ScriptObject::ReadSlot(unsigned Slot) const
{
    return Shape->Locations ? ReadSlot(Shape->Locations[Slot]) : Slots()[Slot];
}

inline VmValue ScriptObject::ReadSlot(FieldLocation Field) const
{
    return ReadStorage(reinterpret_cast<const std::byte*>(InlineFields()) + Field.Offset, Field.Kind);
}

inline void ScriptObject::WriteSlot(unsigned Slot, VmValue Input)
{
    WriteSlot(Shape->Locations[Slot], Input);
}

inline void ScriptObject::WriteSlot(FieldLocation Field, VmValue Input)
{
    WriteStorage(reinterpret_cast<std::byte*>(InlineFields()) + Field.Offset, Field.Kind, Input);
    if (Field.Kind == StorageKind::Boxed)
        WriteBarrier(Input);
}

// 解释器与原生调用共享的参数寄存器窗口，包含方法调用的隐式 receiver。
struct ScriptCallWindow
{
    unsigned Base, First, Count;

    static ScriptCallWindow Decode(const Instruction& I, const VmValue* Registers)
    {
        if (I.Code == Op::CallScalar)
        {
            bool Field = Registers[I.A].IsNull();
            return {I.A, I.A + 1u + Field, I.BC.C + unsigned(!Field)};
        }
        if (I.Code == Op::CallGlobal || I.Code == Op::CallDirect || I.Code == Op::CallVirtual)
            return {I.A, I.A, I.BC.C + unsigned(I.Code == Op::CallVirtual)};
        const unsigned Base = I.BC.B;
        const bool Method = I.Code == Op::CallMethod;
        const bool Field = Method && Registers[Base].IsNull();
        return {Base, Base + 1 + Field, I.BC.C + unsigned(Method && !Field)};
    }
};

namespace Jit
{
struct NativeFunction;
using NativeEntry = uint32_t (*)(VmValue* Registers, FeatherNativeActivation* State, uint32_t Pc);
} // namespace Jit
class FunctionObject;

// 脚本函数的运行时执行描述符：按热/冷字段分层排布，承载字节码入口、JIT/AOT 入口与各类内联缓存。
struct FunctionRuntime
{
    FunctionRuntime(const FunctionObject* Function, const Module& Owner, const FunctionPrototype& Body, bool Rooted)
        : Code(Body.Code.data()),
          SimpleArity(Rooted && !Owner.Verification(Body).WritesParameters && !Body.CaptureCount ? Body.ParameterCount
                                                                                                 : SIZE_MAX),
          RegisterCount(Body.MaxRegisters), EntryClearEnd(Owner.Verification(Body).EntryClearEnd),
          ClearAfterCall(Owner.Verification(Body).ClearAfterCall),
          WritesParameters(Owner.Verification(Body).WritesParameters), CheckParameters(Body.NeedsParameterCheck()),
          Rooted(Rooted), Body(&Body), Verified(Owner.Verification(Body)), Function(Function)
    {
    }

    // 热入口、分发与内联缓存字段集中在前两个缓存行内。
    const Instruction* const Code;
    VmValue* Constants = nullptr;
#if FEATHER_ENABLE_CODEGEN
    mutable const Bytecode::VerifiedFunction::EntryKind* NativeEntries = nullptr;
#endif
#if FEATHER_ENABLE_AOT
    mutable FeatherAotEntry AotEntry = nullptr;
#endif
    const std::size_t SimpleArity; // 被调函数可直接借用调用方参数窗口时的精确参数个数（否则为 SIZE_MAX）。
    const std::uint32_t RegisterCount;
    const unsigned EntryClearEnd;
    const bool ClearAfterCall;
    const bool WritesParameters;
    const bool CheckParameters;
    bool Rooted;
    const FieldLocation* Fields = nullptr;
    Codegen::TypeGuard* TypeGuards = nullptr;
    const FunctionPrototype* const Body;
    const VmValue* Imports = nullptr;
    std::unordered_map<std::string, VmValue>* Globals = nullptr;
    ModuleInstance* Instance = nullptr;
    mutable std::vector<Codegen::ShapeSite> ShapeCache;
    mutable std::vector<Codegen::MethodSite> MethodCache;
    mutable std::vector<VmValue*> GlobalCache;
    mutable std::vector<const Vm::ClassLayout*> Allocations;
#if FEATHER_ENABLE_CODEGEN
    mutable std::vector<Codegen::AllocationSite> FastAllocations;
    mutable Codegen::SiteView Sites;
    void BindSsaSites() const;
#endif
    // 冷元数据、反射、FFI 回调与 AOT 所有权字段。
    const Bytecode::VerifiedFunction& Verified;
    const FunctionObject* const Function;
#if FEATHER_ENABLE_CODEGEN
    mutable const void* CallbackEntry = nullptr;
    mutable FeatherDirectContext CallbackContext{};
#endif
#if FEATHER_ENABLE_AOT
    mutable std::shared_ptr<void> AotBinding;
#endif
    std::vector<VmValue> StringDefaults;
    // 仅供原生签名守卫使用的带类型可调用原型见证。
    std::map<const TypeDescriptor*, VmValue> ClosurePrototypes;
    mutable std::vector<Codegen::ExportSite> ExportSites;
    Codegen::ForeignSite* ForeignSites = nullptr;
    std::vector<Codegen::TypeGuard*> ParameterGuards;
    void BindParameterGuards();
#if FEATHER_ENABLE_JIT
    mutable unsigned Heat = 0;
    mutable bool CompileAttempted = false;
#elif defined(FEATHER_CONFIG_JIT) && FEATHER_CONFIG_JIT
    mutable unsigned HeatReserved = 0;
    mutable bool CompileAttemptedReserved = false;
#endif
};

class FunctionObject : public NativeObject
{
public:
    FunctionObject(std::shared_ptr<const Module> Owner, std::uint32_t Constant, bool Rooted)
        : Runtime(this, *Owner, *Owner->Constants.at(Constant).Function, Rooted), Owner(std::move(Owner))
    {
        Flags |= static_cast<std::uint8_t>(Flag::ScriptFunction);
    }

    FunctionRuntime Runtime;
    bool RegisteredForGc = false;
    FunctionObject(const FunctionObject&) = delete;
    FunctionObject& operator=(const FunctionObject&) = delete;

    static FunctionObject* FromObject(Object* Input) noexcept
    {
        return Input->HasFlag(Flag::ScriptFunction) ? static_cast<FunctionObject*>(Input) : nullptr;
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Function;
    }

    bool IsCallable() const override
    {
        return true;
    }

    const FunctionPrototype& GetBody() const
    {
        return *Runtime.Body;
    }

    const std::shared_ptr<const Module>& GetOwner() const
    {
        return Owner;
    }

private:
    std::shared_ptr<const Module> Owner;
};

class ClosureObject final : public NativeObject
{
public:
    ClosureObject(std::shared_ptr<FunctionObject> Function, std::span<const VmValue> Values,
                  const TypeDescriptor* Environment = nullptr);

    ObjectType GetObjectType() const override
    {
        return ObjectType::Function;
    }

    bool IsCallable() const override
    {
        return true;
    }

    static const ClosureObject* FromObject(const Object* Object) noexcept
    {
        return Object->HasFlag(Object::Flag::Closure) ? static_cast<const ClosureObject*>(Object) : nullptr;
    }

    const std::shared_ptr<FunctionObject> Function;
    const TypeDescriptor* const Environment;
    ~ClosureObject() override;
    ClosureObject(const ClosureObject&) = delete;
    ClosureObject& operator=(const ClosureObject&) = delete;

    std::span<const VmValue> Captures() const noexcept
    {
        const auto Count = Function->GetBody().CaptureCount;
        if (Count > 1)
            return {Many.get(), Count};
        return Count ? std::span<const VmValue>(&Single, 1) : std::span<const VmValue>{};
    }

private:
    // 冻结的函数原型在闭包整个生命周期内固定了捕获数量：单捕获内联存放，多捕获堆分配。
    union
    {
        VmValue Single;
        std::unique_ptr<VmValue[]> Many;
    };
};

static_assert(sizeof(void*) != 8 || sizeof(ClosureObject) <= 64);

inline FunctionObject* CallablePrototype(Object* Input)
{
    if (auto* Closure = ClosureObject::FromObject(Input))
        return Closure->Function.get();
    return FunctionObject::FromObject(Input);
}

class HostFunctionObjectType final : public NativeObjectType
{
public:
    HostFunctionObjectType(Vm& Machine, NativeModuleGuid Id) : NativeObjectType(Machine, Id, "HostFunction")
    {
    }
};

class DeclaredHostFunction final : public TypedNativeCallable
{
public:
    DeclaredHostFunction(NativeObjectType& Type, std::shared_ptr<const Module> Owner, TypeId Contract,
                         std::shared_ptr<NativeObject> Target)
        : TypedNativeCallable(Type), Owner(std::move(Owner)), Contract(Contract), Target(std::move(Target))
    {
    }

    Value Call(std::span<const Value> Args) override;

    const TypeDescriptor* Signature() const
    {
        return SignatureVm()->BindType(*Owner, Contract);
    }

    bool Matches(const TypeDescriptor& Expected) const override
    {
        return Signature() == &Expected;
    }

private:
    std::shared_ptr<const Module> Owner;
    TypeId Contract;
    std::shared_ptr<NativeObject> Target;
};

// 支持按运行时字符串名称动态索引类方法，无需即时生成代码即可暴露与编译期方法引用一致的可调用签名。
class ScriptMemberInvoker final : public NativeObject
{
public:
    ScriptMemberInvoker(NativeObjectType& Type, std::shared_ptr<const Module> Owner, unsigned Index, std::string Name);

    ObjectType GetObjectType() const override
    {
        return ObjectType::Function;
    }

    bool IsCallable() const override
    {
        return true;
    }

    Value Call(std::span<const Value> Args) override;
    const std::shared_ptr<const Module> Owner;
    const unsigned Index;
    const std::string Name;
    const FunctionPrototype& Signature() const;

private:
    FunctionPrototype InterfaceSignature;
};

struct TypeBindings
{
    std::vector<Codegen::TypeGuard> Guards;
    std::vector<const TypeDescriptor*> MethodInterfaces;
    std::set<std::pair<const TypeDescriptor*, const TypeDescriptor*>> InstanceProofs;
    std::map<std::pair<TypeId, const TypeDescriptor*>, const TypeDescriptor*> Substitutions;
    void Reset();
};

bool MatchesGuard(Codegen::TypeGuard& Guard, VmValue Value, const TypeDescriptor* Environment);
std::uint32_t MatchesIsType(Codegen::TypeGuard& Guard, VmValue Value, const TypeDescriptor* Environment);

// 已加载模块的运行时实例：持有常量池、全局变量表、导出表、类型守卫缓存及初始化状态机。
struct ModuleInstance
{
    TypeBindings Types;
    std::vector<Codegen::ForeignSite> ForeignSites;
    std::unordered_map<std::string, VmValue> NativeNamespaces;
    enum class State
    {
        Loaded,
        Initializing,
        Initialized,
        Failed
    };
    std::string Id;
    std::shared_ptr<Module> Source;
    std::shared_ptr<const std::vector<std::uint8_t>> Identity;
    std::shared_ptr<const Module> Program;
    std::vector<VmValue> ConstantValues;
    std::unordered_map<std::string, VmValue> Globals;
    std::unordered_set<std::string> Exports;
    VmValue Namespace;
    State Initialization = State::Loaded;
    VmValue InitializationError;
};

class ModuleNamespace final : public NativeObject
{
public:
    explicit ModuleNamespace(std::weak_ptr<ModuleInstance> Owner) : Owner(std::move(Owner))
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    Value GetMember(const Value& Key) override;
    Value SetMember(const Value& Key, const Value& Input) override;
    std::string GetModuleId() const;

private:
    std::weak_ptr<ModuleInstance> Owner;
};

// 脚本调用帧：x64 下常规热路径保持 32 字节紧凑布局，低频状态（泛型环境、借用表、续体等）延迟分配到 Cold。
struct Frame
{
    enum Flag : std::uint8_t
    {
        DiscardResult = 1,
        HasContinuation = 2,
        HasSetterInput = 4,
        HasOwnedFunction = 8,
        HasLifetime = 16,
        HasArguments = 32,
        HasTypeEnvironment = 64
    };

    static constexpr unsigned SlowReturnMask =
        HasContinuation | HasSetterInput | HasOwnedFunction | HasLifetime | HasArguments | HasTypeEnvironment;
    enum class Continuation : std::uint8_t
    {
        Result = 0,
        Discard = DiscardResult,
        MethodField = HasContinuation,
        IndexSetter = HasSetterInput
    };

    struct Extras
    {
        const TypeDescriptor* Environment = nullptr;
        std::vector<VmValue> Arguments;

        // 局部变量在重复借用与寄存器数组重定位过程中保持同一引用身份。
        struct Borrow
        {
            unsigned Slot;
            const TypeDescriptor* Contract;
            VmValue Reference;
        };

        std::vector<Borrow> Borrows;
        std::shared_ptr<bool> ReferenceLifetime;
        std::shared_ptr<NativeObject> OwnedFunction;
        VmValue SetterInput;
    };

    // 保持 x64 常见调用帧为 32 字节，可选状态统一存放于 Cold。
    const FunctionRuntime* Runtime = nullptr;
    std::unique_ptr<Extras> Cold;
    const Instruction* SavedIp = nullptr; // 返回后直接从此指令继续；SitePc() 据此反推调用点 PC 供 GC 与异常处理器使用。
    std::uint32_t LocalsBase = 0;         // 最多 1024 个深度窗口 × 65536 寄存器。
    std::uint16_t ResultRegister = 0;
    std::uint8_t HeaderSlots = 0; // 位于参数窗口之前的可调用对象及可选字段调用哨兵槽位数。
    std::uint8_t Flags = 0;

    std::uint32_t SitePc() const
    {
        return (Runtime && Runtime->Code && SavedIp) ? static_cast<std::uint32_t>(SavedIp - Runtime->Code - 1)
                                                     : UINT32_MAX;
    }

    std::size_t Extent() const
    {
        return LocalsBase + Runtime->RegisterCount;
    }

    std::size_t ReturnBase() const
    {
        return LocalsBase - HeaderSlots;
    }

    Extras& EnsureExtras()
    {
        if (!Cold)
            Cold = std::make_unique<Extras>();
        return *Cold;
    }

    std::span<const VmValue> OriginalArguments(std::span<const VmValue> Values) const
    {
        if (Flags & HasArguments)
            return Cold->Arguments;
        return Values.subspan(LocalsBase + Runtime->Body->CaptureCount, Runtime->Body->ParameterCount);
    }

    void SaveArguments(std::span<const VmValue> Args)
    {
        EnsureExtras().Arguments.assign(Args.begin(), Args.end());
        Flags |= HasArguments;
    }
};

// 仅活跃前缀 [0, Depth) 对调试器与 GC 可见；已返回的帧保留受限容量以供后续调用复用。
class FrameStack
{
public:
    static constexpr size_t Limit = 1024;
    FrameStack() = default;
    FrameStack(FrameStack&&) = default;
    FrameStack& operator=(FrameStack&&) = default;
    FrameStack(const FrameStack&) = delete;
    FrameStack& operator=(const FrameStack&) = delete;

    std::size_t size() const
    {
        return Depth;
    }

    bool empty() const
    {
        return Depth == 0;
    }

    Frame& back()
    {
        return Slots[Depth - 1];
    }

    const Frame& back() const
    {
        return Slots[Depth - 1];
    }

    Frame& operator[](std::size_t Index)
    {
        return Slots[Index];
    }

    const Frame& operator[](std::size_t Index) const
    {
        return Slots[Index];
    }

    Frame& Enter()
    {
        if (Depth == Slots.size())
            Grow();
        // 扩容可能导致包括旧栈顶在内的所有 Frame 发生地址重定位。
        return Slots[Depth++];
    }

    static void Clear(std::vector<VmValue>& Values, std::size_t First, std::size_t End)
    {
        if (First < End)
            std::fill(Values.begin() + First, Values.begin() + End, VmValue::Null());
    }

    void Pop()
    {
        --Depth;
    }

private:
    void Grow();
    std::vector<Frame> Slots;
    std::size_t Depth = 0;
};

struct NativeContext
{
    Vm& Machine;
    ExecutionState& Execution;
};

// 单次 VM 执行上下文：持有扁平寄存器栈、调用帧栈、JIT/AOT 根集以及重入回调的父执行链。
struct ExecutionState
{
    ExecutionState()
    {
        Values.reserve(512);
    }

    std::vector<VmValue> Values;
    FrameStack Frames;
#if FEATHER_ENABLE_CODEGEN
    const FeatherRootSpan* NativeRoots = nullptr;
#endif
    // VM 托管回调与调用方共享同一执行与安全点，因此双方寄存器文件在 GC 期间均处于存活状态。
    ExecutionState* GcParent = nullptr;
    std::vector<VmValue> CallArguments;
#if FEATHER_ENABLE_CODEGEN
    std::exception_ptr AllocationException;

    struct DirectFrame
    {
        const FunctionRuntime* Target;
        uint32_t Pc, Arguments;
        const ClosureObject* Closure;
        std::size_t Offset;
    };

    std::vector<DirectFrame> DirectFrames;
    // 通过存储偏移量而非指针，使去优化/退出记录在向量扩容后仍有效，并跨退出复用容量。
    std::vector<uint64_t> DirectValues;
    std::exception_ptr NativeException;
    uint32_t NativeDepth = 0;
    uint32_t NativeEntryBudget = 0;
#endif
};

} // namespace Feather
