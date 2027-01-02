// 实现 ProjectFeather 虚拟机核心（Vm）：包含字节码解释器主分发循环（Vm::Dispatch）、
// 内置模块与类/枚举对象、跨模块导入链接、JIT/AOT 原生执行桥接（RuntimeBridge）、帧重建与异常处理。
#include "../FunctionType.hpp"
#include "../Identifier.hpp"
#include "../TypeParameters.hpp"
#include "../Bytecode/Verifier.h"
#include <Feather/Config.h>
#ifdef FEATHER_ENABLE_FFI
#include "../ForeignRuntime.h"
#include "../ForeignAbi.hpp"
#endif
#include <Feather/NativeModule.h>
#include "../Embed/NativeEnum.hpp"
#include <Feather/ByteBuffer.h>
#include <Feather/Runtime.h>
#include <Feather/Utf8.hpp>
#include "Internal.h"
#include "../Object/MemberTable.hpp"
#include "NumericBinary.hpp"
#include "../Codegen/BoxedType.hpp"
#include "../Codegen/RuntimeAbi.h"
#if FEATHER_ENABLE_CODEGEN
#include "../Codegen/FallbackStats.hpp"
#include "../Codegen/RuntimeBridge.h"
#endif
#if FEATHER_ENABLE_JIT
#include "../Codegen/CodegenHooks.h"
#include "../Jit/Backend.h"
#include "../Jit/Callback.h"
#endif
#include "LocalReference.hpp"
#include "../Bytecode/Instruction.h"
#include <cstdlib>
#include "../Value/StringMembers.h"
#include "../Value/BufferMembers.h"
#include "../Value/ArrayMembers.h"
#include "../Value/ReflectionTypes.hpp"
#include "../Value/TextConversions.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <functional>
#include <limits>
#include <new>
#include <unordered_set>
#include <utility>

namespace Feather
{
// 与 Vm 共享生命周期的辅助状态：保存类型绑定表、FFI 站点数、JIT 引擎实例与回调预算。
struct VmLifetime
{
    TypeBindings Types;
    std::vector<Codegen::ForeignSite> ForeignSites;
    std::unordered_map<std::string, VmValue> NativeNamespaces;
#if FEATHER_ENABLE_AOT
    bool HasAot = false;
#endif
    int RootAnchor = 0;
#if FEATHER_ENABLE_JIT
    uint32_t CallbackBudget = 0;

    struct JitHandle
    {
        const Codegen::CodegenHooks* Hooks = &Codegen::GetCodegenHooks();
        void* Engine = nullptr;
        JitMode FallbackMode = JitMode::Off;

        JitHandle()
        {
            if (Hooks->CreateJitEngine && Hooks->DestroyJitEngine)
                Engine = Hooks->CreateJitEngine();
        }

        ~JitHandle()
        {
            if (Engine && Hooks->DestroyJitEngine)
                Hooks->DestroyJitEngine(Engine);
        }

        JitHandle(const JitHandle&) = delete;
        JitHandle& operator=(const JitHandle&) = delete;

        bool HasEngine() const noexcept
        {
            return Engine != nullptr;
        }

        JitMode* ModeSlot() noexcept
        {
            return Engine && Hooks->JitModePtr ? Hooks->JitModePtr(Engine) : &FallbackMode;
        }

        JitMode CurrentMode() const noexcept
        {
            return Engine && Hooks->JitModePtr ? *Hooks->JitModePtr(Engine) : JitMode::Off;
        }

        std::size_t Count() const noexcept
        {
            return Engine && Hooks->JitCompiledCount ? Hooks->JitCompiledCount(Engine) : 0;
        }

        const Jit::NativeFunction* Warm(const FunctionRuntime& Fn, const bool* CollectionPending)
        {
            return Engine && Hooks->JitWarm ? Hooks->JitWarm(Engine, Fn, CollectionPending) : nullptr;
        }
    } Jit;
#endif
};

ClosureObject::ClosureObject(std::shared_ptr<FunctionObject> Target, std::span<const VmValue> Values,
                             const TypeDescriptor* Type)
    : Function(std::move(Target)), Environment(Type)
{
    if (Values.size() != Function->GetBody().CaptureCount)
        throw std::invalid_argument("closure capture count mismatch");
    if (Values.size() > 1)
    {
        auto Storage = std::make_unique<VmValue[]>(Values.size());
        std::ranges::copy(Values, Storage.get());
        std::construct_at(&Many, std::move(Storage));
    }
    else if (!Values.empty())
    {
        std::construct_at(&Single, Values.front());
    }
    Flags |= static_cast<uint8_t>(Flag::Closure);
}

ClosureObject::~ClosureObject()
{
    if (Function->GetBody().CaptureCount > 1)
        std::destroy_at(&Many);
}

namespace
{
// 为新进入的调用帧准备寄存器窗口：处理闭包捕获槽位搬移、清零未证明寄存器并填充默认参数。
void PrepareRegisters(Vm& Machine, Frame& Next, std::vector<VmValue>& Values, std::size_t Count,
                      const ClosureObject* Closure, bool Restoring = false)
{
    const auto& Body = *Next.Runtime->Body;
    const auto Extent = Next.Extent();
    if (Extent > 65536ull * 1024)
        throw std::runtime_error("VM register limit exceeded");
    const auto Supplied = std::min<std::size_t>(Count, Body.ParameterCount);
    // 未经验证器证明的字节码可能读取复用寄存器；缺失的实参始终以 null 初始化。
    if (Values.size() < Extent)
        Values.resize(Extent);
    auto Parameters = Next.LocalsBase + Body.CaptureCount;
    if (Body.CaptureCount)
    {
        if (!Closure && !Restoring)
            throw std::invalid_argument("capturing function requires a closure");
        auto First = Values.begin() + Next.LocalsBase;
        std::move_backward(First, First + Supplied, First + Body.CaptureCount + Supplied);
        // 重建内联帧时会立即从 SSA 状态写回所有捕获槽位，允许 Closure 为空。
        if (Closure)
            std::ranges::copy(Closure->Captures(), First);
    }
    FrameStack::Clear(Values, Parameters + Supplied, Next.LocalsBase + Next.Runtime->EntryClearEnd);
    for (auto I = Supplied; I < Body.ParameterCount; ++I)
        if (Body.Defaults[I])
            Values[Parameters + I] = Machine.ImportValue(*Body.Defaults[I]);
}

bool ParameterProven(const FunctionRuntime& Callee, size_t Index, VmValue Arg, const TypeDescriptor* Environment)
{
    if (Index >= Callee.ParameterGuards.size())
        return false;
    auto* Guard = Callee.ParameterGuards[Index];
    if (!Guard || Arg.IsRaised())
        return false;
    if (Guard->Open)
        return MatchesGuard(*Guard, Arg, Environment);
    if (!Guard->Expected)
        return false;
    if (Guard->Scalars.Contains(Arg))
        return true;
    if (Arg.IsScriptObject())
    {
        auto* Actual = Arg.AsScriptObject()->GetTypeDescriptor();
        if (Actual && (Actual == Guard->Expected || Actual == Guard->AcceptedInstance))
            return true;
    }
    if (Arg.IsNativeObject())
    {
        if (Arg.NativeBox()->VerifiedSignature == Guard->Expected)
            return true;
        if (Guard->Expected->Kind != TypeKind::FunctionSignature)
            return false;
    }
    else if (!Arg.IsScriptObject() && !Arg.IsNull())
        return false;
    return MatchesGuard(*Guard, Arg, nullptr);
}

// 参数类型校验慢路径：处理 byref 借用解引用、函数签名、FFI ABI 类型及脚本类/基础类型掩码。
Value CheckArgumentSlow(Vm& Machine, const FunctionRuntime& Callee, size_t I, VmValue Arg,
                        const TypeDescriptor* Environment)
{
    const auto& Body = *Callee.Body;
    const auto& Owner = *Callee.Function->GetOwner();
    std::string_view Type = I < Body.ParameterCount ? Body.ParameterTypes[I] : Body.RestType;
    std::optional<TypeId> Declared;
    if (I >= Body.ParameterCount)
        Declared = Body.DeclaredRest;
    else if (Body.DeclaredType)
        Declared = Owner.Types[*Body.DeclaredType].Children[I];
    if (Type.empty() || Type == "dynamic")
        return {};
    const bool AbiType = Type.starts_with("ffi ");
    if (AbiType)
        Type.remove_prefix(4);
    if (Type.starts_with("byref "))
    {
        Type.remove_prefix(6);
        auto* Ref = LocalReference::Resolve(Arg);
        if (!Ref)
            return Value::Error("expected live reference");
        Arg = Ref->Load(Machine);
        if (Declared && Owner.Types[*Declared].Kind == TypeKind::Qualified)
            Declared = Owner.Types[*Declared].Children.front();
    }
    if (!AbiType && Declared && Owner.Types[*Declared].Kind == TypeKind::FunctionSignature)
    {
        auto* Expected = Machine.BindType(Owner, *Declared, Environment);
        if (Machine.Accepts(*Expected, Machine.ExportValue(Arg)))
            return {};
        return Value::Error("expected argument " + std::to_string(I + 1) + " of type " + Expected->Text());
    }
    if (AbiType)
    {
#ifdef FEATHER_ENABLE_FFI
        if (const auto* Abi = Foreign::Lookup(Type))
        {
            if (Arg.IsNull() && (Abi->Base == Foreign::Kind::Utf8 || Abi->Base == Foreign::Kind::Utf16))
                return {};
            Type = Abi->Script;
        }
        else if (!Foreign::IsCallback(Type))
            return Value::Error("invalid FFI parameter type");
#else
        return Value::Error("FFI is disabled");
#endif
    }
    if (Arg.IsScriptObject())
    {
        auto* Object = Arg.AsScriptObject();
        if (Object->GetClassModule() == &Owner && Owner.Classes[Object->GetClassIndex()].Name == Type)
            return {};
    }
    auto Mask = PrimitiveTypeMask(Type);
    if (Mask ? !(Mask & TypeBit(Arg.ValueTypeTag())) : !Owner.Accepts(Type, Machine.ExportValue(Arg)))
        return Value::Error("expected argument " + std::to_string(I + 1) + " of type " + std::string(Type));
    return {};
}

Value CheckArguments(Vm& Machine, const FunctionRuntime& Callee, std::span<const VmValue> Args,
                     const TypeDescriptor* Environment)
{
    if (!Environment && !Args.empty() && Args.front().IsScriptObject())
        Environment = Args.front().AsScriptObject()->GetTypeDescriptor();
    const auto& Body = *Callee.Body;
    const auto Count =
        Body.RestType.empty() ? Body.ParameterTypes.size() : std::max(Args.size(), size_t(Body.ParameterCount));
    for (size_t I = 0; I < Count; ++I)
    {
        VmValue Arg{};
        if (I < Args.size())
            Arg = Args[I];
        else if (Body.Defaults[I])
            Arg = Machine.ImportValue(*Body.Defaults[I]);
        if (ParameterProven(Callee, I, Arg, Environment))
            continue;
        auto Result = CheckArgumentSlow(Machine, Callee, I, Arg, Environment);
        if (Result.IsError())
            return Result;
    }
    return {};
}

void InitializeFrame(Vm& Machine, ExecutionState& Execution, VmValue Target, const std::vector<Value>& Args,
                     const ClosureObject* Closure = nullptr)
{
    auto& Next = Execution.Frames.Enter();
    Next.Runtime = Target.NativeBox()->Script;
    if (Closure && Closure->Environment)
    {
        Next.Flags |= Frame::HasTypeEnvironment;
        Next.EnsureExtras().Environment = Closure->Environment;
    }
    Next.SavedIp = Next.Runtime->Code ? Next.Runtime->Code + 1 : nullptr;
    auto& Values = Execution.Values;
    const auto Count = std::min<std::size_t>(Args.size(), Next.Runtime->Body->ParameterCount);
    for (std::size_t I = 0; I < Count; ++I)
        Values.push_back(Machine.ImportValue(Args[I]));
    if (Next.Runtime->WritesParameters || Args.size() != Next.Runtime->Body->ParameterCount)
    {
        Next.SaveArguments(Values);
        for (auto I = Count; I < Args.size(); ++I)
            Next.Cold->Arguments.push_back(Machine.ImportValue(Args[I]));
    }
    PrepareRegisters(Machine, Next, Values, Args.size(), Closure);
}

struct ActiveRunGuard
{
    explicit ActiveRunGuard(std::uint32_t& Count, std::function<void()> Finish = {})
        : Count(Count), Finish(std::move(Finish))
    {
        ++Count;
    }

    ~ActiveRunGuard()
    {
        --Count;
        if (Finish)
            Finish();
    }

    std::uint32_t& Count;
    std::function<void()> Finish;
};

// 小容量栈上内联 Value 缓冲区，常规原生调用参数（<= 8 个）可免去堆分配，超限时自动溢出到 std::vector。
template <std::size_t InlineCapacity = 8> class InlineValueBuffer final
{
public:
    explicit InlineValueBuffer(std::size_t Capacity = 0)
    {
        if (Capacity > InlineCapacity)
        {
            UseOverflow = true;
            Overflow.reserve(Capacity);
        }
    }

    InlineValueBuffer(const InlineValueBuffer&) = delete;
    InlineValueBuffer& operator=(const InlineValueBuffer&) = delete;

    ~InlineValueBuffer()
    {
        std::destroy_n(InlineData(), InlineCount);
    }

    void Push(Value Input)
    {
        if (UseOverflow)
        {
            Overflow.push_back(std::move(Input));
            return;
        }
        if (InlineCount < InlineCapacity)
        {
            std::construct_at(InlineData() + InlineCount, std::move(Input));
            ++InlineCount;
            return;
        }
        UseOverflow = true;
        Overflow.reserve(InlineCount + 1);
        for (std::size_t I = 0; I < InlineCount; ++I)
            Overflow.push_back(std::move(InlineData()[I]));
        std::destroy_n(InlineData(), InlineCount);
        InlineCount = 0;
        Overflow.push_back(std::move(Input));
    }

    std::span<const Value> Span() const noexcept
    {
        return UseOverflow ? std::span<const Value>(Overflow) : std::span<const Value>(InlineData(), InlineCount);
    }

    const Value& Back() const noexcept
    {
        return UseOverflow ? Overflow.back() : InlineData()[InlineCount - 1];
    }

private:
    Value* InlineData() noexcept
    {
        return std::launder(reinterpret_cast<Value*>(Storage));
    }

    const Value* InlineData() const noexcept
    {
        return std::launder(reinterpret_cast<const Value*>(Storage));
    }

    alignas(Value) std::byte Storage[InlineCapacity * sizeof(Value)];
    std::size_t InlineCount = 0;
    bool UseOverflow = false;
    std::vector<Value> Overflow;
};

// Core builtin type identities belong to this VM.
constexpr NativeModuleGuid CoreBuiltinsGuid{
    {0x46, 0x65, 0x61, 0x74, 0x68, 0x65, 0x72, 0x00, 0xb1, 0x17, 0x49, 0x81, 0x96, 0x27, 0xa5, 0x01}};

class ByteBufferConstructor final : public NativeObject
{
public:
    ByteBufferConstructor(NativeObjectType& Type, Vm& Machine) : NativeObject(Type), Buffers(Machine)
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    bool IsCallable() const override
    {
        return true;
    }

    Value Call(std::span<const Value> Args) override
    {
        if (Args.size() != 1 || !Args[0].IsNumeric())
            return Value::Error("ByteBuffer expects a byte count");
        double Size = Args[0].AsNumber();
        if (!(Size >= 0 && Size <= UINT32_MAX && std::trunc(Size) == Size))
            return Value::Error("ByteBuffer length must be a non-negative integer");
        return Buffers.Create(std::string(static_cast<size_t>(Size), '\0'));
    }

private:
    ByteBufferLibrary Buffers;
};

class ArrayFunction final : public NativeObject
{
public:
    ArrayFunction(NativeObjectType& Type, Vm& Machine) : NativeObject(Type), Machine(Machine)
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    bool IsCallable() const override
    {
        return true;
    }

    Value Call(std::span<const Value> Arguments) override
    {
        if (!Arguments.empty())
            return Value::Error("array expects no arguments");
        return Value::FromScript(Machine.CreateArray());
    }

private:
    Vm& Machine;
};

class GenericFactory final : public NativeObject
{
public:
    GenericFactory(Vm& Machine, Value Target, const TypeDescriptor& Type)
        : NativeObject(*Machine.GetVmModule().AsNativeObject()->GetNativeObjectType()), Machine(Machine), Type(Type)
    {
        SetGcVisibleMember("target", std::move(Target));
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    bool IsCallable() const override
    {
        return true;
    }

    const Value& Target() const
    {
        return *FindGcVisibleMember("target");
    }

    const TypeDescriptor& Environment() const
    {
        return Type;
    }

    Value Call(std::span<const Value> Args) override
    {
        return Machine.CallFactory(Target(), std::vector<Value>(Args.begin(), Args.end()), Type);
    }

private:
    Vm& Machine;
    const TypeDescriptor& Type;
};

Value BindFactory(Vm& Machine, Value Target, const TypeDescriptor& Type)
{
    if (!Machine.IsCallable(Target))
        return Value::Error("expected generic factory");
    if (!Target.IsScriptObject())
    {
        auto* Object = Target.AsObject();
        auto* Closure = ClosureObject::FromObject(Object);
        if (Closure || FunctionObject::FromObject(Object))
        {
            auto Function =
                Closure ? Closure->Function : std::static_pointer_cast<FunctionObject>(Target.AsNativeObject());
            auto Captures = Closure ? Closure->Captures() : std::span<const VmValue>{};
            auto Bound = std::make_shared<ClosureObject>(std::move(Function), Captures, &Type);
            Machine.RegisterNativeObject(Bound);
            return Value::FromObject(std::move(Bound));
        }
    }
    return Value::FromObject(std::make_shared<GenericFactory>(Machine, std::move(Target), Type));
}

class MethodReference final : public NativeObject
{
public:
    explicit MethodReference(Value Function) : Function(std::move(Function))
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    Value GetMember(const Value& Key) override
    {
        if (Key.GetType() == ValueType::String && Key.AsString() == "Invoke")
            return Function;
        return Value::Error("member method requires Invoke");
    }

private:
    Value Function;
};

Value ConstructClass(Vm& Machine, const std::shared_ptr<const Module>& Owner, std::uint32_t Index,
                     std::span<const Value> Args)
{
    const auto& Type = Owner->Classes[Index];
    if (Type.Interface || Type.NativeModule || Type.Access.contains("#ctor") || (!Type.Constructor && !Args.empty()))
        return Value::Error("invalid class construction");
    auto Self = Value::FromScript(Machine.CreateInstance(Owner, Index));
    if (Type.Constructor)
    {
        std::vector<Value> Parameters{Self};
        Parameters.insert(Parameters.end(), Args.begin(), Args.end());
        auto Result = Machine.Call(Machine.GetFunctionConstant(*Owner, *Type.Constructor), std::move(Parameters));
        if (Result.IsError())
            return Result;
    }
    return Self;
}

Value InvokeScriptMember(Vm& Machine, const Module& Owner, const ClassLayout& Decl, const std::string& Name,
                         std::span<const Value> Args)
{
    if (Args.empty() || !Args.front().IsScriptObject() || !Owner.Accepts(Decl.Name, Args.front()))
        return Value::Error("invalid method receiver");
    const Module* Target = &Owner;
    const ClassLayout* Class = &Decl;
    auto Access = Decl.Access.find(Name);
    if (Access == Decl.Access.end() || Access->second.Level != Visibility::Private)
    {
        auto* Object = Args.front().AsScriptObject();
        Target = Object->GetClassModule();
        Class = &Target->Classes.at(Object->GetClassIndex());
    }
    return Machine.Call(Machine.GetFunctionConstant(*Target, Class->Methods.at(Name)),
                        std::vector<Value>(Args.begin(), Args.end()));
}

class ScriptClassValue final : public NativeObject
{
public:
    ScriptClassValue(NativeObjectType& Type, std::shared_ptr<const Module> Owner, std::uint32_t Index)
        : NativeObject(Type), Owner(std::move(Owner)), Index(Index)
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    bool IsCallable() const override
    {
        return !Owner->Classes[Index].Interface;
    }

    Value Call(std::span<const Value> Args) override
    {
        return ConstructClass(GetNativeObjectType()->GetVm(), Owner, Index, Args);
    }

    Value GetMember(const Value& Key) override
    {
        if (Key.GetType() == ValueType::String)
        {
            if (auto It = Members.find(Key.AsString()); It != Members.end())
                return It->second;
            const auto& C = Owner->Classes[Index];
            if (auto It = C.StaticMethods.find(Key.AsString()); It != C.StaticMethods.end())
                return GetNativeObjectType()->GetVm().GetFunctionConstant(*Owner, It->second);
            if (C.Methods.contains(Key.AsString()) ||
                (C.Interface && C.Signature && C.Signature->Methods.contains(Key.AsString())))
            {
                auto Wrapper = C.MethodReferences.find(Key.AsString());
                auto Target = Wrapper == C.MethodReferences.end()
                                  ? Value::FromObject(std::make_shared<ScriptMemberInvoker>(
                                        *GetNativeObjectType(), Owner, Index, Key.AsString()))
                                  : GetNativeObjectType()->GetVm().GetFunctionConstant(*Owner, Wrapper->second);
                auto Ref = Value::FromObject(std::make_shared<MethodReference>(std::move(Target)));
                return Members.emplace(Key.AsString(), std::move(Ref)).first->second;
            }
            if (auto* Nested = FindGcVisibleMember(Key.AsString()))
                return *Nested;
        }
        return Value::Error("unknown class member");
    }

    const std::shared_ptr<const Module>& GetOwner() const
    {
        return Owner;
    }

    std::uint32_t GetIndex() const
    {
        return Index;
    }

private:
    std::shared_ptr<const Module> Owner;
    std::uint32_t Index;
    std::unordered_map<std::string, Value> Members;
};

class EnumNamespace final : public NativeObject
{
public:
    EnumNamespace(NativeObjectType& Type, std::shared_ptr<const Module> Owner, std::uint32_t Index)
        : NativeObject(Type), Owner(std::move(Owner)), Index(Index)
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    Value GetMember(const Value& Key) override
    {
        if (Key.GetType() == ValueType::String)
        {
            for (const auto& E : Owner->Enums[Index].Entries)
            {
                if (E.Name == Key.AsString())
                {
                    return Value::Number(E.Value);
                }
            }
        }
        return Value::Error("unknown enum member");
    }

    std::shared_ptr<const Module> Owner;
    std::uint32_t Index;
};

class ImportFunction final : public NativeObject
{
public:
    ImportFunction(NativeObjectType& Type, Vm& Machine, const std::shared_ptr<ModuleImportCallback>& Resolver)
        : NativeObject(Type), Machine(Machine), Resolver(Resolver)
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    bool IsCallable() const override
    {
        return true;
    }

    Value Call(std::span<const Value> Arguments) override
    {
        if (Arguments.size() != 1 || Arguments.front().GetType() != ValueType::String)
            return Value::Error("module import expects one module name");
        auto Callback = Resolver;
        if (!Callback)
            return Value::Error("no module import callback registered");
        auto Result = (*Callback)(Machine.GetActiveModuleId(), Arguments.front().AsString());
        Machine.ValidateOwnedValue(Result);
        return Result;
    }

private:
    Vm& Machine;
    const std::shared_ptr<ModuleImportCallback>& Resolver;
};

#include "Reflection.inc"

class ModulePathsFunction final : public NativeObject
{
public:
    ModulePathsFunction(NativeObjectType& Type, Vm& Machine, bool Write)
        : NativeObject(Type), Machine(Machine), Write(Write)
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    bool IsCallable() const override
    {
        return true;
    }

    Value Call(std::span<const Value> Arguments) override
    {
        if (!Write)
        {
            if (!Arguments.empty())
                return Value::Error("GetModulePaths expects no arguments");
            const auto& Paths = Machine.GetModulePaths();
            auto* List = Machine.CreateArray();
            for (const auto& Path : Paths)
                List->AppendArray(Value::String(Path));
            return Value::FromScript(List);
        }
        if (Arguments.size() != 1 || !Arguments[0].IsScriptObject())
            return Value::Error("SetModulePaths expects a list of strings");
        const auto* List = Arguments[0].AsScriptObject();
        if (!List->IsArray())
            return Value::Error("SetModulePaths expects an array of strings");
        const auto Count = List->GetArrayLength();
        if (Count > 65536)
            return Value::Error("too many module paths");
        std::vector<std::string> Paths;
        Paths.reserve(Count);
        for (std::size_t I = 0; I < Count; ++I)
        {
            auto Entry = List->GetArrayElement(I);
            if (Entry.GetType() != ValueType::String)
                return Value::Error("module path array entries must be strings");
            Paths.push_back(Entry.AsString());
        }
        try
        {
            Machine.SetModulePaths(std::move(Paths));
        }
        catch (const std::invalid_argument& Failure)
        {
            return Value::Error(Failure.what());
        }
        return Value::Bool(true);
    }

private:
    Vm& Machine;
    bool Write;
};

class FunctionArgumentsFunction final : public NativeObject
{
public:
    FunctionArgumentsFunction(NativeObjectType& Type, ExecutionState* const& Execution, bool Count)
        : NativeObject(Type), Execution(Execution), Count(Count)
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    bool IsCallable() const override
    {
        return true;
    }

    Value Call(std::span<const Value> Arguments) override
    {
        if (!Execution || Execution->Frames.empty())
            return Value::Error("no active Feather function");
        const auto Values = Execution->Frames.back().OriginalArguments(Execution->Values);
        if (Count)
        {
            if (!Arguments.empty())
                return Value::Error("GetArgumentCount expects no arguments");
            return Value::Number(static_cast<double>(Values.size()));
        }
        if (Arguments.size() != 1 || !Arguments[0].IsNumeric())
            return Value::Error("GetArgument expects one numeric index");
        const auto Index = Arguments[0].AsNumber();
        if (!std::isfinite(Index) || Index < 0 || std::trunc(Index) != Index ||
            Index >= static_cast<double>(Values.size()))
            return Value::Error("function argument index out of range");
        const auto& Argument = Values[static_cast<std::size_t>(Index)];
        if (auto* Ref = LocalReference::Resolve(Argument))
            return Ref->Get();
        return Vm::ExportValue(Argument);
    }

private:
    ExecutionState* const& Execution;
    bool Count;
};

class InvokeFunction final : public NativeObject
{
public:
    InvokeFunction(NativeObjectType& Type, Vm& Machine) : NativeObject(Type), Machine(Machine)
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    bool IsCallable() const override
    {
        return true;
    }

    Value Call(std::span<const Value> Arguments) override
    {
        Value Target;
        std::vector<Value> Expanded;
        if (auto Failure = Expand(Arguments, Target, Expanded); Failure.IsError())
            return Failure;
        return Machine.Call(std::move(Target), std::move(Expanded));
    }

    static Value Expand(std::span<const Value> Arguments, Value& Target, std::vector<Value>& Expanded)
    {
        if (Arguments.size() != 2 || !Arguments[1].IsScriptObject() || !Arguments[1].AsScriptObject()->IsArray())
            return Value::Error("Invoke expects a callable and an array");
        auto Elements = Arguments[1].AsScriptObject()->ExportArrayElements();
        Target = Arguments[0];
        // Snapshot the values before replacing Arguments, which may alias Expanded.
        Expanded = std::move(Elements);
        return {};
    }

private:
    Vm& Machine;
};

class BoundFunction final : public NativeObject
{
public:
    BoundFunction(NativeObjectType& Type, Value Function, Value Receiver, Value Context)
        : NativeObject(Type), Function(std::move(Function)), Receiver(std::move(Receiver)), Context(std::move(Context))
    {
        SetGcVisibleMember("function", this->Function);
        SetGcVisibleMember("receiver", this->Receiver);
        SetGcVisibleMember("context", this->Context);
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    bool IsCallable() const override
    {
        return true;
    }

    Value Expand(std::vector<Value>& Args) const
    {
        if (Context.GetType() != ValueType::Null)
            Args.insert(Args.begin(), Context);
        Args.insert(Args.begin(), Receiver);
        return Function;
    }

    VmValue Expand(Vm& Machine, std::vector<VmValue>& Args) const
    {
        if (Context.GetType() != ValueType::Null)
            Args.insert(Args.begin(), Machine.ImportValue(Context));
        Args.insert(Args.begin(), Machine.ImportValue(Receiver));
        return Machine.ImportValue(Function);
    }

    Value Call(std::span<const Value> Args) override
    {
        std::vector<Value> Expanded(Args.begin(), Args.end());
        auto Target = Expand(Expanded);
        return GetNativeObjectType()->GetVm().Call(std::move(Target), std::move(Expanded));
    }

private:
    Value Function, Receiver, Context;
};

class BindFunction final : public NativeObject
{
public:
    explicit BindFunction(NativeObjectType& Type) : NativeObject(Type)
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    bool IsCallable() const override
    {
        return true;
    }

    Value Call(std::span<const Value> Args) override
    {
        if (Args.size() != 3 || !GetNativeObjectType()->GetVm().IsCallable(Args[0]))
            return Value::Error("Bind expects a callable, receiver and context");
        return Value::FromObject(std::make_shared<BoundFunction>(*GetNativeObjectType(), Args[0], Args[1], Args[2]));
    }
};

class RawSetFunction final : public NativeObject
{
public:
    explicit RawSetFunction(NativeObjectType& Type) : NativeObject(Type)
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    bool IsCallable() const override
    {
        return true;
    }

    Value Call(std::span<const Value> Arguments) override
    {
        if (Arguments.size() != 3 || !Arguments[0].IsScriptObject())
            return Value::Error("RawSet expects a script object, key and value");
        return Arguments[0].AsScriptObject()->SetRaw(Arguments[1], Arguments[2]);
    }
};

class VmModule final : public NativeObject
{
public:
    VmModule(NativeObjectType& Type, Value SetPaths, Value GetPaths, Value GetArgc, Value GetArgv, Value Invoke,
             Value Bind, Value RawSet, Value Gc)
        : NativeObject(Type), SetPaths(std::move(SetPaths)), GetPaths(std::move(GetPaths)), GetArgc(std::move(GetArgc)),
          GetArgv(std::move(GetArgv)), Invoke(std::move(Invoke)), Bind(std::move(Bind)), RawSet(std::move(RawSet)),
          Gc(std::move(Gc))
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    Value GetMember(const Value& Key) override
    {
        if (Key.GetType() == ValueType::String)
        {
            if (Key.AsString() == "SetModulePaths")
                return SetPaths;
            if (Key.AsString() == "GetModulePaths")
                return GetPaths;
            if (Key.AsString() == "GetArgumentCount")
                return GetArgc;
            if (Key.AsString() == "GetArgument")
                return GetArgv;
            if (Key.AsString() == "Invoke")
                return Invoke;
            if (Key.AsString() == "Bind")
                return Bind;
            if (Key.AsString() == "RawSet")
                return RawSet;
            if (Key.AsString() == "GC")
                return Gc;
        }
        return Value::Error("unknown vm module member");
    }

    std::vector<std::string> Paths;

private:
    Value SetPaths;
    Value GetPaths;
    Value GetArgc;
    Value GetArgv;
    Value Invoke;
    Value Bind;
    Value RawSet;
    Value Gc;
};

const InstructionLocation* LocationEntryAt(const FunctionPrototype& Body, std::size_t Pc)
{
    return Pc < Body.Locations.size() ? &Body.Locations[Pc] : nullptr;
}

std::optional<SourceLocation> LocationAt(const FunctionPrototype& Body, std::size_t Pc)
{
    auto* Found = LocationEntryAt(Body, Pc);
    return Found ? std::optional<SourceLocation>(Found->Source) : std::nullopt;
}

} // namespace

ScriptMemberInvoker::ScriptMemberInvoker(NativeObjectType& Type, std::shared_ptr<const Module> Owner, unsigned Index,
                                         std::string Name)
    : NativeObject(Type), Owner(std::move(Owner)), Index(Index), Name(std::move(Name))
{
    if (this->Owner->Classes[Index].Interface)
        MethodPrototype(*this->Owner, this->Owner->Classes[Index], this->Name, InterfaceSignature);
}

const FunctionPrototype& ScriptMemberInvoker::Signature() const
{
    const auto& C = Owner->Classes[Index];
    return C.Interface ? InterfaceSignature : *Owner->Constants.at(C.Methods.at(Name)).Function;
}

Value ScriptMemberInvoker::Call(std::span<const Value> Args)
{
    return InvokeScriptMember(GetNativeObjectType()->GetVm(), *Owner, Owner->Classes[Index], Name, Args);
}

bool AcceptsReflectionType(std::string_view Type, const Value& Input)
{
    if (Input.GetType() == ValueType::Null)
        return true;
    if (Input.GetType() != ValueType::Object || Input.GetObjectType() != ObjectType::Host)
        return false;
    auto* R = dynamic_cast<ReflectionRecord*>(Input.AsObject());
    if (!R)
        return false;
    if (Type == "descriptor:Descriptor")
        return dynamic_cast<ReflectedType*>(R) != nullptr;
    if (!Type.starts_with("descriptor:"))
        return R->StaticType == Type;
    return Type.substr(std::string_view("descriptor:").size()) == R->StaticType;
}

static Value ImplicitDefault(const TypeDescriptor& Type)
{
    if (Type.Name == "number")
        return Value::Number(0);
    if (Type.Name == "byte")
        return Value::Byte(0);
    if (Type.Name == "bool")
        return Value::Bool(false);
    if (Type.Name == "string")
        return Value::String("");
    if (Type.Owner && Type.ClassIndex == UINT32_MAX)
    {
        auto E = std::ranges::find(Type.Owner->Enums, Type.Name, &EnumLayout::Name);
        if (E != Type.Owner->Enums.end())
            return Value::Number(E->Entries.front().Value);
    }
    return {};
}

void ScriptObject::SetArrayLength(std::size_t Length, const std::optional<Value>& Fill)
{
    if (!IsArray())
        throw std::logic_error("SetArrayLength requires an array");
    if (!ResizeArray(Length, Fill ? std::optional(Owner->ImportValue(*Fill)) : std::nullopt))
        throw std::invalid_argument("invalid array element");
}

bool ScriptObject::ResizeArray(std::size_t Length, std::optional<VmValue> Fill)
{
    auto& E = Elements();
    // Declared scalar layouts all have an all-zero default. A narrowed
    // dynamic array still defaults to null and must widen before filling.
    const bool Zero = !Fill && ElementMask != UINT8_MAX && E.Kind != StorageKind::Boxed;
    if (Length > E.Size && !Fill && !Zero)
        Fill = ElementMask == UINT8_MAX ? VmValue{} : Owner->ImportValue(ImplicitDefault(*ArrayElementType()));
    if (Fill && !AcceptsElement(*Fill))
        return false;
    if (Length > E.Size)
    {
        if (Fill)
            PrepareArrayWrite(*Fill);
        if (Length > E.Capacity)
            ReserveArray(std::max(Length, E.Capacity * 2));
        if (Zero || E.Stride() == 1)
        {
            auto* Start = static_cast<std::byte*>(E.Data) + E.Size * E.Stride();
            std::memset(Start, Zero ? 0 : Fill->AsByte(), (Length - E.Size) * E.Stride());
        }
        else
        {
            std::fill_n(static_cast<VmValue*>(E.Data) + E.Size, Length - E.Size, *Fill);
            if (E.Kind == StorageKind::Boxed)
                WriteBarrier(*Fill);
        }
    }
    E.Size = Length;
    return true;
}

class ScriptObject::ArrayMethod final : public TypedNativeCallable
{
public:
    using Operation = ArrayMembers::Operation;

    ArrayMethod(ScriptObject& Receiver, const ArrayMembers::Method& Method)
        : Receiver(Value::FromScript(&Receiver)), Machine(Receiver.Owner), Lifetime(Machine->Lifetime), Method(Method)
    {
        // Bound methods trace their receiver only while the method is reachable.
        SetGcVisibleMember("receiver", this->Receiver);
    }

    Vm* SignatureVm() const override
    {
        return Lifetime.expired() ? nullptr : Machine;
    }

    bool Matches(const TypeDescriptor& T) const override
    {
        return SignatureVm() && Machine->OwnsScript(Receiver) &&
               MatchesBuiltin(Method, T, Receiver.AsScriptObject()->GetTypeDescriptor());
    }

    Value Call(std::span<const Value> Arguments) override
    {
        if (!Method.AcceptsCount(Arguments.size()))
            return ArityError(Method);
        if (Lifetime.expired() || !Machine->OwnsScript(Receiver))
            return Value::Error("array receiver is no longer available");

        VmValue Window[2];
        for (size_t I = 0; I < Arguments.size(); ++I)
            Window[I] = Machine->ImportValue(Arguments[I]);
        return Vm::ExportValue(Invoke(*Receiver.AsScriptObject(), Method, {Window, Arguments.size()}));
    }

    // ResolveMethod supplies self in the call window. This callable can be
    // cached at the site independently of any particular array.
    class Prepared final : public NativeObject
    {
    public:
        Prepared(Vm& Owner, const ArrayMembers::Method& Method)
            : Machine(Owner), Lifetime(Owner.Lifetime), Method(Method)
        {
        }

        ObjectType GetObjectType() const override
        {
            return ObjectType::Host;
        }

        bool IsCallable() const override
        {
            return true;
        }

        Value Call(std::span<const Value> Args) override
        {
            if (Args.empty() || Args.size() > 3)
                return ArityError(Method);
            if (Lifetime.expired())
                return Value::Error("array receiver is no longer available");
            VmValue Window[3];
            for (size_t I = 0; I < Args.size(); ++I)
                Window[I] = Machine.ImportValue(Args[I]);
            return CallWindow({Window, Args.size()});
        }

        Value CallWindow(std::span<const VmValue> Args) const
        {
            if (Args.empty() || !Method.AcceptsCount(Args.size() - 1))
                return ArityError(Method);
            if (Lifetime.expired() || !Args[0].IsScriptObject() || Args[0].AsScriptObject()->Owner != &Machine)
                return Value::Error("array receiver is no longer available");
            auto& Self = *Args[0].AsScriptObject();
            if (!Self.IsArray())
                return Value::Error("invalid array receiver");
            return Vm::ExportValue(Invoke(Self, Method, Args.subspan(1)));
        }

    private:
        Vm& Machine;
        std::weak_ptr<void> Lifetime;
        const ArrayMembers::Method& Method;
    };

    static bool TryPreparedAdd(Vm& Machine, const VmValue* Window, unsigned ArgumentCount)
    {
        if (ArgumentCount != 1 || !Window[0].IsNativeObject() || !Window[0].NativeBox()->PreparedArrayAdd ||
            !Window[1].IsScriptObject())
            return false;
        auto& Receiver = *Window[1].AsScriptObject();
        if (Receiver.Owner != &Machine || !Receiver.IsArray())
            return false;
        return Receiver.AppendArrayValue(Window[2]);
    }

    static Value ArityError(const ArrayMembers::Method& Method)
    {
        if (Method.Count == 1)
            return Value::Error("array method expects exactly one argument");
        return Value::Error("wrong argument count for Array." + std::string(Method.Name));
    }

    // CallArrayMethod windows are verified on load. Bound and dynamic calls
    // validate arity at their respective entry points.
    static VmValue Invoke(ScriptObject& Receiver, const ArrayMembers::Method& Method, std::span<const VmValue> Args)
    {
        const auto Action = Method.Action;
        auto Error = [&](const char* Message)
        {
            return Receiver.Owner->ImportValue(Value::Error(Message));
        };
        const auto& Elements = Receiver.Elements();
        if (Action == Operation::Pop)
        {
            if (!Elements.Size)
                return Error("cannot pop an empty array");
            auto Result = Elements.Get(Elements.Size - 1);
            Receiver.RemoveArrayAt(Elements.Size - 1);
            return Result;
        }
        if (Action == Operation::Clear)
        {
            Receiver.ClearArray();
            return {};
        }
        if (Action == Operation::Join)
        {
            std::string_view Sep;
            if (!Args.empty())
            {
                if (!Args[0].IsString())
                    return Error("expected string separator");
                Sep = Args[0].StringBox()->View();
            }
            return Receiver.Owner->ImportValue(Receiver.JoinArrayStrings(Sep));
        }
        auto Input = Args.front();
        if (Action == Operation::Reserve || Action == Operation::SetLength)
        {
            if (!Input.IsNumeric())
                return Error("invalid array size");
            const double Size = Input.NumericValue();
            if (!(Size >= 0 && Size < static_cast<double>(PTRDIFF_MAX / sizeof(VmValue))) || Size != std::trunc(Size))
                return Error("invalid array size");
            const auto Count = static_cast<size_t>(Size);
            if (Action == Operation::Reserve)
                Receiver.ReserveArray(Count);
            else if (!Receiver.ResizeArray(Count, Args.size() == 2 ? std::optional(Args[1]) : std::nullopt))
                return Error("invalid array element");
            return {};
        }
        if (Action == Operation::Insert || Action == Operation::Slice)
        {
            auto Bound = [](VmValue V, size_t Max) -> std::optional<size_t>
            {
                if (!V.IsNumeric())
                    return {};
                auto N = V.NumericValue();
                if (!(N >= 0 && N <= static_cast<double>(Max)) || N != std::trunc(N))
                    return {};
                return static_cast<size_t>(N);
            };
            auto Start = Bound(Input, Elements.Size);
            if (!Start)
                return Error("invalid array index");
            if (Action == Operation::Insert)
            {
                if (!Receiver.InsertArrayValue(*Start, Args[1]))
                    return Error("invalid array element");
                return VmValue::FromBool(true);
            }
            auto Remaining = Elements.Size - *Start;
            auto Count = Args.size() == 1 ? std::optional(Remaining) : Bound(Args[1], Remaining);
            if (!Count)
                return Error("invalid array slice count");
            // The fresh young array has the same contract. Preserve the physical
            // layout too, including the widening mask of compact dynamic arrays.
            auto* Result = Receiver.Owner->AllocateArray(*Receiver.InstanceType);
            auto& Copy = Result->Elements();
            Copy.Kind = Elements.Kind;
            Copy.StoreMask = Elements.StoreMask;
            if (*Count)
            {
                Result->ReserveArray(*Count);
                const auto Stride = Elements.Stride();
                std::memcpy(Copy.Data, static_cast<const std::byte*>(Elements.Data) + *Start * Stride, *Count * Stride);
                Copy.Size = *Count;
            }
            return VmValue::FromScript(Result);
        }
        if (Action == Operation::Add)
        {
            if (!Receiver.AppendArrayValue(Input))
                return Error("invalid array element");
            return VmValue::FromBool(true);
        }
        if (Action == Operation::RemoveAt)
        {
            auto Index = Input.IsNumeric() ? Receiver.GetArrayIndex(Input.NumericValue()) : std::nullopt;
            if (!Index || !Receiver.RemoveArrayAt(*Index))
                return Error("invalid array index");
            return VmValue::FromBool(true);
        }
        size_t Found = 0;
        while (Found < Elements.Size && !Elements.Get(Found).Equals(Input))
            ++Found;
        if (Action == Operation::Contains)
            return VmValue::FromBool(Found < Elements.Size);
        if (Action == Operation::IndexOf)
            return VmValue::FromNumber(Found == Elements.Size ? -1.0 : static_cast<double>(Found));
        if (Found == Elements.Size)
            return VmValue::FromBool(false);
        Receiver.RemoveArrayAt(Found);
        return VmValue::FromBool(true);
    }

private:
    Value Receiver;
    Vm* Machine;
    std::weak_ptr<void> Lifetime;
    const ArrayMembers::Method& Method;
};

std::optional<Value> ScriptObject::GetArrayMethod(std::string_view Name) const
{
    auto Method = ArrayMembers::Find(Name);
    if (!Method)
        return std::nullopt;
    return Value::FromObject(std::make_shared<ArrayMethod>(*const_cast<ScriptObject*>(this), *Method));
}

Value ModuleNamespace::GetMember(const Value& Key)
{
    auto Instance = Owner.lock();
    if (!Instance)
        throw std::logic_error("module namespace has expired");
    if (Instance->Initialization != ModuleInstance::State::Initialized)
        return Instance->Initialization == ModuleInstance::State::Failed
                   ? Vm::ExportValue(Instance->InitializationError)
                   : Value::Error("module is not initialized");
    if (Key.GetType() != ValueType::String || !Instance->Exports.contains(Key.AsString()))
        return Value::Error("unknown module export");
    auto Found = Instance->Globals.find(Key.AsString());
    return Found == Instance->Globals.end() ? Value::Error("module export is not initialized")
                                            : Vm::ExportValue(Found->second);
}

Value ModuleNamespace::SetMember(const Value&, const Value&)
{
    return Value::Error("module exports are read-only");
}

std::string ModuleNamespace::GetModuleId() const
{
    auto Instance = Owner.lock();
    if (!Instance)
        throw std::logic_error("module namespace has expired");
    return Instance->Id;
}

// 绑定导入模块的函数、类与枚举链接，严格核对导出签名、必填参数数、返回证明及跨模块类型身份一致性。
void Vm::BindImport(const Module& Importer, const std::string& Alias, VmValue Value)
{
    auto* Namespace = Value.IsNativeObject() ? dynamic_cast<ModuleNamespace*>(Value.AsNativeObject()) : nullptr;
    std::vector<std::pair<unsigned, VmValue>> Functions;
    auto Bind = [&](unsigned Slot, VmValue Target, auto Qualify)
    {
        const auto& Ref = Importer.ImportedFunctions[Slot];
        const auto& Name = Importer.Constants[Ref.Name].Text;
        auto Mismatch = [&]
        {
            throw std::runtime_error("incompatible imported function " + Alias + "." + Name);
        };
        if (!Target.IsNativeObject() || Target.IsRaised())
            Mismatch();
        const auto& Params = Importer.Types[Ref.Signature].Children;
        if (auto* Fn = Target.NativeBox()->Script)
        {
            const auto& Body = *Fn->Body;
            const auto& Owner = *Fn->Function->GetOwner();
            auto Required = Body.Defaults.size();
            while (Required && Body.Defaults[Required - 1])
                --Required;
            if (Body.CaptureCount || !Body.DeclaredType || Body.ParameterCount + 1 != Params.size() ||
                Required != Ref.Required || (Ref.ProvenResult && !Body.ProvenResult) ||
                Importer.TypeName(Ref.Signature) != Qualify(Owner.TypeName(*Body.DeclaredType)) ||
                Ref.Rest.has_value() != Body.DeclaredRest.has_value() ||
                (Ref.Rest && Importer.TypeName(*Ref.Rest) != Qualify(Owner.TypeName(*Body.DeclaredRest))))
                Mismatch();
            // 代理对象没有模块指纹，仅凭拼写一致无法确立来自其他模块的类型身份，必须比对绑定后的 TypeDescriptor。
            if (!Namespace && &Owner != &Importer &&
                (BindType(Importer, Ref.Signature) != BindType(Owner, *Body.DeclaredType) ||
                 (Ref.Rest && BindType(Importer, *Ref.Rest) != BindType(Owner, *Body.DeclaredRest))))
                Mismatch();
            // 仅当被调函数的可执行参数类型与声明一致（含反序列化后）时，字节码才可安全省略基础类型入口检查。
            for (unsigned J = 0; J < Body.ParameterCount; ++J)
            {
                const auto& T = Importer.Types[Params[J]];
                if (T.Kind == TypeKind::Primitive && Body.ParameterTypes[J] != T.Name)
                    Mismatch();
            }
        }
        else
        {
            // This wrapper enforces the declared return contract at the C++ boundary.
            auto* Host = dynamic_cast<DeclaredHostFunction*>(Target.AsNativeObject());
            if (!Host || Ref.Rest || Ref.Required + 1u != Params.size() ||
                !Host->Matches(*BindType(Importer, Ref.Signature)))
                Mismatch();
        }
        if (!Importer.FunctionImports[Slot].IsNull() && Importer.FunctionImports[Slot].Bits != Target.Bits)
            throw std::runtime_error("cannot rebind imported function " + Alias + "." + Name);
        Functions.emplace_back(Slot, Target);
    };
    if (!Namespace)
    {
        for (unsigned I = 0; I < Importer.ImportedFunctions.size(); ++I)
        {
            const auto& Ref = Importer.ImportedFunctions[I];
            if (Ref.Alias != Alias)
                continue;
            if (!Value.IsScriptObject() || Value.AsScriptObject()->IsArray() ||
                Value.AsScriptObject()->GetClassModule())
                throw std::runtime_error("expected module object for " + Alias);
            const auto& Name = Importer.Constants[Ref.Name].Text;
            auto Target = Value.AsScriptObject()->GetFieldValue(ScriptObject::LookupKey(Name));
            if (!Target)
                throw std::runtime_error("missing imported function " + Alias + "." + Name);
            Bind(I, *Target, std::identity{});
        }
        if (!Functions.empty())
        {
            // Move out of the mutable shape cache before publishing fixed keys.
            auto* Object = Value.AsScriptObject();
            if (!Object->IsDictionary())
                Object->TransitionToDictionary();
            auto& Table = *Object->Members();
            for (auto [Slot, Target] : Functions)
            {
                const auto& Name = Importer.Constants[Importer.ImportedFunctions[Slot].Name].Text;
                if (!Table.Fixed(Name))
                    Table.FixedExports.push_back(Name);
                Importer.FunctionImports[Slot] = Target;
            }
        }
        if (!Value.IsNativeObject())
            return;
        if (std::ranges::any_of(Importer.Enums, [&](const auto& E) { return E.ImportAlias == Alias; }))
        {
            InvalidateTypeBindings();
            NativeModuleBuilder::LinkEnums(*Value.AsNativeObject(), Importer, Alias);
        }
        if (NativeModuleBuilder::IsNamespace(*Value.AsNativeObject()))
        {
            PrebindTypes(Importer);
            ModuleInstance* Inst = (&Importer == Program.get()) ? nullptr : ModuleByProgram.at(&Importer).get();
            (Inst ? Inst->NativeNamespaces : Lifetime->NativeNamespaces)[Alias] = Value;
            auto BindExports = [&](FunctionRuntime& Runtime)
            {
                auto It = Importer.Bindings.find(Alias);
                if (It == Importer.Bindings.end() || It->second.Kind != BindingKind::Import)
                    return;
                const auto& Code = Runtime.Body->Code;
                auto BindOne = [&](unsigned Pc, const std::string& MemberName, uint32_t ScalarSig)
                {
                    if (auto* Member = Value.AsNativeObject()->FindDataMember(MemberName))
                    {
                        auto Target = ImportValue(*Member);
                        if (!Target.IsRaised())
                        {
                            auto& Site = Runtime.ExportSites[Pc];
                            Site.Namespace = Value;
                            Site.Callable = Target;
                            if (Target.IsNativeObject() && Target.NativeBox()->FastNative)
                            {
                                const auto* Fast = Target.NativeBox()->FastNative;
                                if (ScalarSig != UINT32_MAX && Fast->Signature == ScalarSig)
                                    Site.FastEntry = reinterpret_cast<void*>(Fast->Entry);
                            }
                        }
                    }
                };
                if (Code.empty())
                {
                    for (const auto& B : Runtime.Body->ExportBindings)
                        if (Importer.Constants[B.AliasConst].Text == Alias)
                            BindOne(B.Pc, Importer.Constants[B.MemberConst].Text, B.ScalarSig);
                    return;
                }
                std::vector<bool> IsAlias(Runtime.Body->MaxRegisters);
                for (unsigned Pc = 0; Pc < Code.size(); ++Pc)
                {
                    const auto& I = Code[Pc];
                    const auto& D = Bytecode::Describe(I.Code);
                    if (I.Code == Op::GetGlobal)
                    {
                        IsAlias[I.A] = Importer.Constants[I.Bx].Text == Alias;
                        continue;
                    }
                    if (I.Code == Op::ResolveNative && IsAlias[I.BC.B])
                    {
                        uint32_t ScalarSig = UINT32_MAX;
                        for (unsigned Next = Pc + 1; Next < Code.size(); ++Next)
                        {
                            const auto& N = Code[Next];
                            if (N.Code == Op::CallScalar && N.A == I.A)
                            {
                                ScalarSig = N.BC.B;
                                break;
                            }
                            if (Bytecode::Describe(N.Code).Control != Bytecode::Flow::Next)
                                break;
                        }
                        BindOne(Pc, Importer.Constants[I.BC.C].Text, ScalarSig);
                    }
                    if (D.Control != Bytecode::Flow::Next)
                        std::fill(IsAlias.begin(), IsAlias.end(), false);
                    else if (D.A == Bytecode::Role::Destination)
                        IsAlias[I.A] = false;
                    else if (D.A == Bytecode::Role::PairDestination)
                    {
                        IsAlias[I.A] = false;
                        if (I.A + 1u < IsAlias.size())
                            IsAlias[I.A + 1u] = false;
                    }
                }
            };
            for (VmValue CVal : (Inst ? Inst->ConstantValues : ConstantValues))
                if (CVal.IsNativeObject())
                    if (auto* Fn = FunctionObject::FromObject(CVal.AsNativeObject());
                        Fn && Fn->GetOwner().get() == &Importer && !Fn->Runtime.ExportSites.empty())
                        BindExports(Fn->Runtime);
        }
        return;
    }
    auto Found = LoadedModules.find(Namespace->GetModuleId());
    if (Found == LoadedModules.end() || Found->second->Namespace.Bits != Value.Bits)
        throw std::runtime_error("module namespace belongs to another VM");
    const auto& Dependency = *Found->second;
    const auto& Source = *Dependency.Program;
    std::optional<std::uint64_t> Fingerprint;
    auto Match = [&](uint64_t Expected)
    {
        if (!Fingerprint)
        {
            if (Dependency.Program->BytecodeStripped)
                Fingerprint = Dependency.Program->OriginalProgramFingerprint;
            else if (Dependency.Identity)
                Fingerprint = Module::Fingerprint(*Dependency.Identity);
        }
        if (!Fingerprint || *Fingerprint != Expected)
            throw std::runtime_error("module changed since compilation: " + Dependency.Id);
    };
    auto Qualify = [&](const std::string& Text)
    {
        return MapTypeNames(Text,
                            [&](const std::string& Part)
                            {
                                if (std::ranges::find(Source.Classes, Part, &Feather::ClassLayout::Name) ==
                                        Source.Classes.end() &&
                                    std::ranges::find(Source.Enums, Part, &EnumLayout::Name) == Source.Enums.end())
                                    return Part;
                                auto Path = Alias + "." + Part;
                                auto Route = Importer.ClassAliases.find(Path);
                                return Route == Importer.ClassAliases.end() ? Path : Route->second.first;
                            });
    };
    decltype(Module::LinkedTypes) Types, Enums;
    std::vector<std::pair<unsigned, VmValue>> Methods;
    for (const auto& [Path, Route] : Importer.ClassAliases)
    {
        if (!Path.starts_with(Alias + "."))
            continue;
        Match(Route.second);
        auto Name = Path.substr(Alias.size() + 1);
        if (auto It = Source.ClassAliases.find(Name); It != Source.ClassAliases.end())
            Name = It->second.first;
        auto It = std::ranges::find(Source.Classes, Name, &Feather::ClassLayout::Name);
        if (It == Source.Classes.end())
            throw std::runtime_error("missing imported class " + Path);
        auto Canonical = std::ranges::find(Importer.Classes, Route.first, &Feather::ClassLayout::Name);
        auto Origin = It->ImportAlias.empty() ? *Fingerprint : It->DefinitionFingerprint;
        if (Canonical == Importer.Classes.end() || Canonical->NativeModule != It->NativeModule ||
            Canonical->DefinitionName != (It->DefinitionName.empty() ? It->Name : It->DefinitionName) ||
            (!It->NativeModule && Canonical->DefinitionFingerprint != Origin))
            throw std::runtime_error("imported class identity mismatch: " + Path);
    }
    for (unsigned I = 0; I < Importer.ImportedFunctions.size(); ++I)
    {
        const auto& Ref = Importer.ImportedFunctions[I];
        if (Ref.Alias != Alias)
            continue;
        Match(Ref.Fingerprint);
        const auto& Name = Importer.Constants[Ref.Name].Text;
        auto It = Source.Bindings.find(Name);
        if (!Dependency.Exports.contains(Name) || It == Source.Bindings.end() || It->second.Kind != BindingKind::Def ||
            It->second.Target != Ref.Target)
            throw std::runtime_error("invalid imported function " + Name);
        if (Dependency.Initialization != ModuleInstance::State::Initialized)
            throw std::runtime_error("module is not initialized: " + Alias);
        Bind(I, Dependency.ConstantValues.at(Ref.Target), Qualify);
    }
    for (const auto& E : Importer.Enums)
    {
        if (E.ImportAlias != Alias)
            continue;
        Match(E.ImportFingerprint);
        auto It = std::ranges::find(Source.Enums, E.ImportName, &EnumLayout::Name);
        if (It == Source.Enums.end())
            throw std::runtime_error("missing imported enum " + E.ImportName);
        Enums[E.Name] = {Dependency.Program, static_cast<unsigned>(It - Source.Enums.begin())};
    }
    for (unsigned I = 0; I < Importer.Classes.size(); ++I)
    {
        const auto& C = Importer.Classes[I];
        if (C.ImportAlias != Alias)
            continue;
        Match(C.ImportFingerprint);
        auto It = std::ranges::find(Source.Classes, C.ImportName, &Feather::ClassLayout::Name);
        if (It == Source.Classes.end())
            throw std::runtime_error("missing imported class " + C.ImportName);
        auto Id = static_cast<unsigned>(It - Source.Classes.begin());
        auto Require = [&](bool Fits)
        {
            if (!Fits)
                throw std::runtime_error("imported layout mismatch: " + C.Name);
        };
        Require(C.Name == Alias + "." + It->Name && C.Interface == It->Interface &&
                C.NativeModule == It->NativeModule && C.DirectParent == Qualify(It->DirectParent) &&
                C.InheritedFields == It->InheritedFields && C.Fields.size() == It->Fields.size() &&
                Importer.BoundClasses[I].MethodSlots == Source.BoundClasses[Id].MethodSlots);
        for (size_t N = 0; N < C.Fields.size(); ++N)
        {
            const auto& L = C.Fields[N];
            const auto& R = It->Fields[N];
            Require(L.Name == R.Name && L.Type == Qualify(R.Type));
            Require(Importer.TypeName(L.Contract) == Qualify(Source.TypeName(R.Contract)));
        }
        Require(C.PartialImport || C.MemberContracts.size() == It->MemberContracts.size());
        for (const auto& [Name, T] : C.MemberContracts)
            Require(It->MemberContracts.contains(Name) &&
                    Importer.TypeName(T) == Qualify(Source.TypeName(It->MemberContracts.at(Name))));
        auto LinkMethod = [&](unsigned Slot, unsigned Target)
        {
            Require(Importer.Constants.at(Slot).Type == Constant::Kind::ImportedMethod);
            auto Fn = Dependency.ConstantValues.at(Target);
            Require(Fn.IsNativeObject() && Fn.NativeBox()->Script);
            Methods.emplace_back(Slot, Fn);
        };
        for (const auto& [Name, Slot] : C.Methods)
            LinkMethod(Slot, It->Methods.at(Name));
        for (const auto& [Name, Slot] : C.StaticMethods)
            LinkMethod(Slot, It->StaticMethods.at(Name));
        if (C.Constructor)
            LinkMethod(*C.Constructor, It->Constructor.value());
        Types[C.Name] = {Dependency.Program, Id};
    }
    if (!Enums.empty() || !Types.empty())
        InvalidateTypeBindings();
    for (auto& [Name, Link] : Enums)
        Importer.LinkedEnums.insert_or_assign(Name, Link);
    for (auto& [Name, Link] : Types)
        Importer.LinkedTypes.insert_or_assign(Name, Link);
    if (!Enums.empty() || !Types.empty())
        PrebindTypes(Importer);
    for (auto [Slot, Target] : Functions)
        Importer.FunctionImports[Slot] = Target;
    auto& Slots = &Importer == Program.get() ? ConstantValues : ModuleByProgram.at(&Importer)->ConstantValues;
    for (const auto& [Slot, Target] : Methods)
        Slots[Slot] = Target;
}

TypeBindings* Vm::BindingsFor(const Module& Owner)
{
    if (&Owner == Program.get())
        return &Lifetime->Types;
    auto I = ModuleByProgram.find(&Owner);
    return I == ModuleByProgram.end() ? nullptr : &I->second->Types;
}

void Vm::InvalidateTypeBindings()
{
    Lifetime->Types.Reset();
    for (auto& [Owner, Instance] : ModuleByProgram)
        Instance->Types.Reset();
    for (auto& [Object, Box] : NativeHeap)
    {
        Box.VerifiedSignature = nullptr;
        if (Box.Script)
            std::ranges::fill(Box.Script->Allocations, nullptr);
    }
}

void Vm::BindConstants(const std::shared_ptr<const Module>& Owner, bool Rooted, ModuleInstance* Instance)
{
    auto& Types = Instance ? Instance->Types : Lifetime->Types;
    Types.Guards.reserve(Owner->Types.size());
    for (size_t I = 0; I < Owner->Types.size(); ++I)
    {
        auto Id = static_cast<TypeId>(I);
        Types.Guards.push_back(
            {.Id = Id, .Open = !Owner->IsClosedType(Id), .Machine = this, .Owner = Owner.get(), .Bindings = &Types});
    }
    Types.MethodInterfaces.assign(Owner->MethodRefs.size(), nullptr);
    auto& Values = Instance ? Instance->ConstantValues : ConstantValues;
    Values.reserve(Owner->Constants.size());
    for (const auto& Item : Owner->Constants)
    {
        switch (Item.Type)
        {
        case Constant::Kind::ImportedMethod:
            Values.emplace_back();
            break;
        case Constant::Kind::Number:
            Values.push_back(VmValue::FromNumber(Item.Numeric));
            break;
        case Constant::Kind::Byte:
            Values.push_back(VmValue::FromByte(Item.ByteValue));
            break;
        case Constant::Kind::String:
        {
            auto V = ImportValue(Value::String(Item.Text));
            if (V.IsString() && V.StringBox()->Age < 2)
                YoungConstantStrings.push_back(V.StringBox());
            Values.push_back(V);
            break;
        }
        case Constant::Kind::Function:
        {
            auto Function = std::make_shared<FunctionObject>(Owner, static_cast<uint32_t>(Values.size()), Rooted);
            Values.push_back(VmValue::FromNative(BoxNative(Function, Instance)));
            break;
        }
        }
    }
}

void FunctionRuntime::BindParameterGuards()
{
    if (!Body->DeclaredType)
        return;
    const auto& Owner = *Function->GetOwner();
    for (unsigned I = 0; I < Body->ParameterCount; ++I)
    {
        auto Id = ParameterContract(Owner, *Body, I);
        if (!Id)
            continue;
        if (ParameterGuards.empty())
            ParameterGuards.resize(Body->ParameterCount);
        ParameterGuards[I] = TypeGuards + *Id;
    }
}

VmNativeBox* Vm::BoxNative(const std::shared_ptr<NativeObject>& Native, ModuleInstance* Instance)
{
    auto [It, Inserted] = NativeHeap.try_emplace(Native.get(), Native);
    if (Inserted)
    {
        if (!FunctionObject::FromObject(Native.get()) && !ClosureObject::FromObject(Native.get()))
            GeneralNativeObjects.push_back(Native);
        It->second.FastNative = Native->GetFastNativeTarget();
        if (auto Raw = Native->GetRawNativeEntry())
            It->second.BindRawNative(Raw);
        if (auto* Buffer = BufferMembers::Storage(Native.get()))
        {
            It->second.Buffer = Buffer;
            It->second.Memory = VmNativeBox::MemoryKind::Buffer;
        }
        // A host-held temporary function can outlive its box and reuse its method cache.
        if (auto* Fn = FunctionObject::FromObject(Native.get()))
        {
            auto& Runtime = Fn->Runtime;
            if (!Runtime.Globals)
            {
                if (!Instance && Fn->GetOwner() != Program)
                    Instance = ModuleByProgram.at(Fn->GetOwner().get()).get();
                const bool HasForeign =
                    Runtime.Body->Code.empty()
                        ? (Runtime.Body->SiteMask & FunctionPrototype::SiteForeign) != 0
                        : std::ranges::any_of(Runtime.Body->Code, [](auto I) { return I.Code == Op::CallForeign; });
                if (HasForeign)
                {
                    auto& Sites = Instance ? Instance->ForeignSites : Lifetime->ForeignSites;
                    if (Sites.empty())
                        Sites.resize(Fn->GetOwner()->Constants.size());
                    Runtime.ForeignSites = Sites.data();
                }
                const bool HasExport =
                    Runtime.Body->Code.empty()
                        ? (Runtime.Body->SiteMask & FunctionPrototype::SiteExport) != 0
                        : std::ranges::any_of(Runtime.Body->Code, [](auto I) { return I.Code == Op::ResolveNative; });
                if (HasExport)
                {
                    Runtime.ExportSites.resize(Runtime.Body->InstructionCount());
                    const auto& Importer = *Fn->GetOwner();
                    const auto& Namespaces = Instance ? Instance->NativeNamespaces : Lifetime->NativeNamespaces;
                    for (const auto& [Alias, Ns] : Namespaces)
                    {
                        auto It = Importer.Bindings.find(Alias);
                        if (It == Importer.Bindings.end() || It->second.Kind != BindingKind::Import)
                            continue;
                        const auto& Code = Runtime.Body->Code;
                        auto BindOne = [&](unsigned Pc, const std::string& MemberName, uint32_t ScalarSig)
                        {
                            if (auto* Member = Ns.AsNativeObject()->FindDataMember(MemberName))
                            {
                                auto Target = ImportValue(*Member);
                                if (!Target.IsRaised())
                                {
                                    auto& Site = Runtime.ExportSites[Pc];
                                    Site.Namespace = Ns;
                                    Site.Callable = Target;
                                    if (Target.IsNativeObject() && Target.NativeBox()->FastNative)
                                    {
                                        const auto* Fast = Target.NativeBox()->FastNative;
                                        if (ScalarSig != UINT32_MAX && Fast->Signature == ScalarSig)
                                            Site.FastEntry = reinterpret_cast<void*>(Fast->Entry);
                                    }
                                }
                            }
                        };
                        if (Code.empty())
                        {
                            for (const auto& B : Runtime.Body->ExportBindings)
                                if (Importer.Constants[B.AliasConst].Text == Alias)
                                    BindOne(B.Pc, Importer.Constants[B.MemberConst].Text, B.ScalarSig);
                            continue;
                        }
                        std::vector<bool> IsAlias(Runtime.Body->MaxRegisters);
                        for (unsigned Pc = 0; Pc < Code.size(); ++Pc)
                        {
                            const auto& I = Code[Pc];
                            const auto& D = Bytecode::Describe(I.Code);
                            if (I.Code == Op::GetGlobal)
                            {
                                IsAlias[I.A] = Importer.Constants[I.Bx].Text == Alias;
                                continue;
                            }
                            if (I.Code == Op::ResolveNative && IsAlias[I.BC.B])
                            {
                                uint32_t ScalarSig = UINT32_MAX;
                                for (unsigned Next = Pc + 1; Next < Code.size(); ++Next)
                                {
                                    const auto& N = Code[Next];
                                    if (N.Code == Op::CallScalar && N.A == I.A)
                                    {
                                        ScalarSig = N.BC.B;
                                        break;
                                    }
                                    if (Bytecode::Describe(N.Code).Control != Bytecode::Flow::Next)
                                        break;
                                }
                                BindOne(Pc, Importer.Constants[I.BC.C].Text, ScalarSig);
                            }
                            if (D.Control != Bytecode::Flow::Next)
                                std::fill(IsAlias.begin(), IsAlias.end(), false);
                            else if (D.A == Bytecode::Role::Destination)
                                IsAlias[I.A] = false;
                            else if (D.A == Bytecode::Role::PairDestination)
                            {
                                IsAlias[I.A] = false;
                                if (I.A + 1u < IsAlias.size())
                                    IsAlias[I.A + 1u] = false;
                            }
                        }
                    }
                }
#if FEATHER_ENABLE_CODEGEN
                for (unsigned J = 0; J < Runtime.Body->Defaults.size(); ++J)
                {
                    const auto& D = Runtime.Body->Defaults[J];
                    if (!D || D->GetType() != ValueType::String)
                        continue;
                    if (Runtime.StringDefaults.empty())
                        Runtime.StringDefaults.resize(Runtime.Body->ParameterCount);
                    auto DefaultStr = ImportValue(*D);
                    if (DefaultStr.IsString() && DefaultStr.StringBox()->Age < 2)
                        YoungConstantStrings.push_back(DefaultStr.StringBox());
                    Runtime.StringDefaults[J] = DefaultStr;
                }
                Runtime.Sites.StringDefaults = Runtime.StringDefaults.data();
                Runtime.Sites.NativeDepth = &ActiveNativeCalls;
                Runtime.Sites.ExportSites = Runtime.ExportSites.data();
                Runtime.Sites.Machine = this;
#endif
                auto& Bindings = Instance ? Instance->Types : Lifetime->Types;
                Runtime.TypeGuards = Bindings.Guards.data();
#if FEATHER_ENABLE_CODEGEN
                Runtime.Sites.MethodInterfaces = Bindings.MethodInterfaces.data();
#endif
                Runtime.BindParameterGuards();
                Runtime.Instance = Instance;
                Runtime.Fields = Fn->GetOwner()->FieldLocations.data();
                Runtime.Imports = Fn->GetOwner()->FunctionImports.data();
                Runtime.Constants = (Instance ? Instance->ConstantValues : ConstantValues).data();
#if FEATHER_ENABLE_CODEGEN
                Runtime.Sites.Constants = Runtime.Constants;
                Runtime.Sites.Imports = Runtime.Imports;
#endif
                Runtime.Globals = Instance ? &Instance->Globals : &Globals;
            }
            It->second.Script = &Runtime;
            if (!Runtime.Rooted && !Fn->RegisteredForGc)
            {
                try
                {
                    RegisterNativeObject(Native);
                }
                catch (...)
                {
                    NativeHeap.erase(It);
                    throw;
                }
                Fn->RegisteredForGc = true;
            }
        }
#if FEATHER_ENABLE_CODEGEN
        auto& Box = It->second;
        if (Box.Script && !Box.Script->Body->CaptureCount)
            Box.CallableSites = &Box.Script->Sites;
        if (auto* Closure = ClosureObject::FromObject(Native.get()))
        {
            Box.ClosureEnvironment = Closure->Environment;
            Box.CallableSites = &Closure->Function->Runtime.Sites;
            Box.Captures = Closure->Captures().data();
        }
#endif
        CheckWrapperPressure();
    }
    return &It->second;
}

VmValue Vm::FindShortString(std::string_view Text, std::size_t Hash) const noexcept
{
    if (Text.size() == 1)
    {
        auto* Box = ByteStrings[static_cast<unsigned char>(Text.front())];
        return Box ? VmValue::FromString(Box) : VmValue{};
    }
    auto* Box = ShortStrings.Find(Text, Hash);
    return Box ? VmValue::FromString(Box) : VmValue{};
}

VmValue Vm::FindShortString(std::string_view Text) const noexcept
{
    if (Text.size() == 1)
    {
        auto* Box = ByteStrings[static_cast<unsigned char>(Text.front())];
        return Box ? VmValue::FromString(Box) : VmValue{};
    }
    return FindShortString(Text, VmString::ComputeHash(Text));
}

VmString* Vm::AllocateString(std::size_t Length, std::size_t Hash)
{
    // 预先几何扩容以保证 Pool.Allocate 后的 push_back 不会抛异常；
    // 不可使用 reserve(size() + 1)，否则在 MSVC STL 下会触发精确扩容导致 O(N^2) 重分配。
    if (YoungStringHeap.size() == YoungStringHeap.capacity())
        YoungStringHeap.reserve(std::max<std::size_t>(256, YoungStringHeap.capacity() * 2));
    void* Block = Pool.Allocate(VmString::AllocationBytes(Length));
    auto* Buffer = reinterpret_cast<char*>(static_cast<VmString*>(Block) + 1);
    Buffer[Length] = '\0';
    auto* Box = ::new (Block) VmString(Length, Buffer, Hash);
    YoungStringHeap.push_back(Box);
    CheckStringPressure();
    return Box;
}

VmValue Vm::BoxString(std::string_view Text)
{
    if (Text.size() == 1)
    {
        if (auto* Box = ByteStrings[static_cast<unsigned char>(Text.front())])
            return VmValue::FromString(Box);
        return NewString(Text);
    }
    if (Text.size() <= ShortStringLength)
    {
        const auto Hash = VmString::ComputeHash(Text);
        if (auto* Box = ShortStrings.Find(Text, Hash))
            return VmValue::FromString(Box);
        return NewString(Text, Hash);
    }
    return NewString(Text);
}

VmValue Vm::NewString(std::string_view Text, std::size_t Hash)
{
    auto* Box = AllocateString(Text.size(), Hash);
    if (!Text.empty())
        std::memcpy(const_cast<char*>(Box->Data), Text.data(), Text.size());
    auto Result = VmValue::FromString(Box);
    if (Text.size() == 1)
        ByteStrings[static_cast<unsigned char>(Text.front())] = Box;
    else if (Text.empty() || (Text.size() <= ShortStringLength && ShortStrings.size() < ShortStringCapacity))
    {
        const auto H = Hash ? Hash : Box->EnsureHash();
        if (ShortStrings.Insert(Box, H))
            Box->Interned = true;
    }
    return Result;
}

template <class Word> VmValue Vm::ConcatStrings(const Word* Parts, size_t Count)
{
    size_t Total = 0, NonEmpty = 0, Last = 0;
    for (size_t I = 0; I < Count; ++I)
    {
        auto Length = std::bit_cast<VmValue>(Parts[I]).StringBox()->Length;
        if (!Length)
            continue;
        if (Length > SIZE_MAX - Total)
            throw std::length_error("string concatenation overflow");
        Total += Length;
        ++NonEmpty;
        Last = I;
    }
    if (!Total)
        return BoxString("");
    if (NonEmpty == 1)
        return std::bit_cast<VmValue>(Parts[Last]);
    if (Total <= ShortStringLength)
    {
        char Buffer[ShortStringLength];
        auto* Next = Buffer;
        for (size_t I = 0; I < Count; ++I)
        {
            auto Text = std::bit_cast<VmValue>(Parts[I]).AsString();
            if (!Text.empty())
            {
                std::memcpy(Next, Text.data(), Text.size());
                Next += Text.size();
            }
        }
        return BoxString(std::string_view(Buffer, Total));
    }
    auto* Box = AllocateString(Total);
    auto* Next = const_cast<char*>(Box->Data);
    for (size_t I = 0; I < Count; ++I)
    {
        auto Text = std::bit_cast<VmValue>(Parts[I]).AsString();
        if (!Text.empty())
        {
            std::memcpy(Next, Text.data(), Text.size());
            Next += Text.size();
        }
    }
    return VmValue::FromString(Box);
}

template <bool Allocate> VmValue Vm::ConcatStrings(VmString* L, VmString* R)
{
    if (!L->Length)
        return VmValue::FromString(R);
    if (!R->Length)
        return VmValue::FromString(L);
    if (L->Length <= ShortStringLength && R->Length <= ShortStringLength - L->Length)
    {
        auto& Entry = ShortConcats[(L->EnsureHash() * 31 + R->EnsureHash()) % ShortConcats.size()];
        if (Entry.Left == L && Entry.Right == R)
            return VmValue::FromString(Entry.Result);
        char Buffer[ShortStringLength];
        std::memcpy(Buffer, L->Data, L->Length);
        std::memcpy(Buffer + L->Length, R->Data, R->Length);
        std::string_view Text(Buffer, L->Length + R->Length);
        auto Result = FindShortString(Text);
        if constexpr (Allocate)
        {
            if (Result.IsNull())
            {
                const bool Intern = ShortStrings.size() < ShortStringCapacity;
                Result = NewString(Text);
                if (!Intern)
                    return Result;
            }
        }
        if (!Result.IsNull())
            Entry = {L, R, Result.StringBox()};
        return Result;
    }
    if constexpr (!Allocate)
        return {};
    auto* Box = AllocateString(L->Length + R->Length);
    auto* Out = const_cast<char*>(Box->Data);
    std::memcpy(Out, L->Data, L->Length);
    std::memcpy(Out + L->Length, R->Data, R->Length);
    return VmValue::FromString(Box);
}

VmValue Vm::MakeClosure(std::shared_ptr<FunctionObject> Function, std::span<const VmValue> Captures,
                        const TypeDescriptor* Env)
{
    auto Closure = std::make_shared<ClosureObject>(std::move(Function), Captures, Env);
    auto* Raw = Closure.get();
    RegisterNativeObject(Closure);
    auto Boxed = ImportValue(Value::FromObject(std::move(Closure)));
    for (auto V : Captures)
    {
        if ((V.IsScriptObject() && V.AsScriptObject()->Age < ScriptAge::Old) ||
            (V.IsString() && V.StringBox()->Age < 2))
        {
            YoungClosures.push_back(Raw);
            break;
        }
    }
    return Boxed;
}

VmValue Vm::ImportValue(const Value& Input)
{
    switch (Input.Type)
    {
    case ValueType::Number:
        return VmValue::FromNumber(Input.Data.Numeric);
    case ValueType::Byte:
        return VmValue::FromByte(Input.Data.ByteValue);
    case ValueType::Null:
        return {};
    case ValueType::Bool:
        return VmValue::FromBool(Input.Data.Boolean);
    case ValueType::String:
        return BoxString(*Input.Data.Text);
    case ValueType::Object:
    {
        ValidateOwnedValue(Input);
        if (Input.IsScriptObject())
            return VmValue::FromScript(Input.AsScriptObject());
        auto* Box = BoxNative(Input.Data.Reference);
        return Input.Raised ? VmValue::FromRaised(Box) : VmValue::FromNative(Box);
    }
    }
    throw std::logic_error("invalid value type");
}

Value Vm::ExportValue(VmValue Input)
{
    if (Input.IsNumber())
        return Value::Number(Input.AsNumber());
    if (Input.IsNull())
        return {};
    if (Input.IsBool())
        return Value::Bool(Input.AsBool());
    if (Input.IsByte())
        return Value::Byte(Input.AsByte());
    if (Input.IsScriptObject())
        return Value::FromScript(Input.AsScriptObject());
    if (Input.IsString())
    {
        Value Result(ValueType::String);
        std::construct_at(&Result.Data.Text, std::make_shared<const std::string>(Input.AsString()));
        return Result;
    }
    Value Result(ValueType::Object);
    std::construct_at(&Result.Data.Reference, Input.NativeBox()->Object);
    Result.Raised = Input.IsRaised();
    return Result;
}

std::size_t ScriptObject::AllocationSize() const noexcept
{
    if (IsArray())
        return sizeof(ScriptObject) + sizeof(ArrayStorage);
    // A dictionary still occupies the original open object's block.
    return (Shape ? Shape : Owner->RootShape)->AllocationBytes;
}

void Vm::RecycleObject::operator()(ScriptObject* Object) const noexcept
{
    auto& Pool = Object->Owner->Pool;
    auto Bytes = Object->AllocationSize();
    std::destroy_at(Object);
    Pool.Release(Object, Bytes);
}

Vm::NurseryBlock* Vm::AcquireNurseryBlock()
{
    static_assert(sizeof(NurseryBlock) <= NurseryBlock::HeaderBytes);
    NurseryBlock* Block = nullptr;
    if (!FreeBlocks.empty())
    {
        Block = FreeBlocks.back();
        FreeBlocks.pop_back();
    }
    else
    {
        auto* Raw = ::operator new(NurseryBlock::BlockBytes, std::align_val_t{NurseryBlock::BlockBytes});
        Block = ::new (Raw) NurseryBlock();
    }
    Block->Reset();
    YoungBlocks.push_back(Block);
    BlockRegistry.insert(Block);
    Nursery.Current = Block;
    Nursery.Cursor = Block->Cursor;
    Nursery.ActiveEnd = Block->End;
    return Block;
}

void Vm::AcquireNurserySpace(std::size_t AlignedBytes)
{
    if (Nursery.Current)
    {
        auto* Cur = Nursery.Current;
        if (Cur->Generation == 2)
        {
            if (Cur->ActiveHoleIndex < Cur->Holes.size())
            {
                Cur->Holes[Cur->ActiveHoleIndex].Start = Nursery.Cursor;
                for (std::size_t I = Cur->ActiveHoleIndex + 1; I < Cur->Holes.size(); ++I)
                {
                    const auto& H = Cur->Holes[I];
                    if (static_cast<std::size_t>(H.End - H.Start) >= AlignedBytes)
                    {
                        Cur->ActiveHoleIndex = I;
                        Nursery.Cursor = H.Start;
                        Nursery.ActiveEnd = H.End;
                        return;
                    }
                }
                Cur->ActiveHoleIndex = Cur->Holes.size();
            }
        }
        else
        {
            Cur->Cursor = Nursery.Cursor;
        }
    }
    while (!RecyclableBlocks.empty())
    {
        auto* Block = RecyclableBlocks.back();
        RecyclableBlocks.pop_back();
        Block->InRecyclableList = false;
        for (std::size_t I = 0; I < Block->Holes.size(); ++I)
        {
            const auto& H = Block->Holes[I];
            if (static_cast<std::size_t>(H.End - H.Start) >= AlignedBytes)
            {
                Block->ActiveHoleIndex = I;
                if (!Block->HasYoung)
                {
                    Block->HasYoung = true;
                    ActiveRecycledBlocks.push_back(Block);
                }
                Nursery.Current = Block;
                Nursery.Cursor = H.Start;
                Nursery.ActiveEnd = H.End;
                return;
            }
        }
    }
    AcquireNurseryBlock();
}

void Vm::DestroyNurseryBlock(NurseryBlock* Block) noexcept
{
    std::destroy_at(Block);
    ::operator delete(Block, std::align_val_t{NurseryBlock::BlockBytes});
}

void Vm::ReleaseBlockObjectExternal(ScriptObject* Object) noexcept
{
    if (Object->State & ScriptDead)
        return;
    const std::uint8_t Indexed = Object->State & ScriptIndexed;
    std::destroy_at(Object);
    Object->State = ScriptInBlock | ScriptDead | Indexed;
}

Vm::~Vm()
{
    auto FreeBlockList = [&](std::vector<NurseryBlock*>& List, bool Active)
    {
        for (auto* Block : List)
        {
            if (Active)
                for (auto* Ext : Block->Externals)
                    ReleaseBlockObjectExternal(Ext);
            DestroyNurseryBlock(Block);
        }
        List.clear();
    };
    FreeBlockList(YoungBlocks, true);
    FreeBlockList(SurvivalBlocks, true);
    FreeBlockList(OldBlocks, true);
    FreeBlockList(FreeBlocks, false);
    for (auto* Entry : YoungStringHeap)
        Pool.Release(Entry, Entry->AllocationBytes());
    for (auto* Entry : OldStringHeap)
        Pool.Release(Entry, Entry->AllocationBytes());
}

#if FEATHER_ENABLE_AOT
void Vm::ActivateAot()
{
    Lifetime->HasAot = true;
}
#endif

void Vm::SetJitMode(JitMode Mode)
{
    if (ActiveRuns || ActiveNativeCalls)
        throw std::logic_error("change JIT mode while the VM is idle");
#if FEATHER_ENABLE_JIT
    if (Lifetime->Jit.HasEngine())
        *Lifetime->Jit.ModeSlot() = Mode;
    else if (Mode != JitMode::Off)
        throw std::invalid_argument("JIT support is disabled in this build");
#else
    if (Mode != JitMode::Off)
        throw std::invalid_argument("JIT support is disabled in this build");
#endif
}

JitMode Vm::GetJitMode() const
{
#if FEATHER_ENABLE_JIT
    return Lifetime->Jit.CurrentMode();
#else
    return JitMode::Off;
#endif
}

size_t Vm::GetJitCompiledFunctionCount() const
{
#if FEATHER_ENABLE_JIT
    return Lifetime->Jit.Count();
#else
    return 0;
#endif
}

static const TypeDescriptor* FrameTypeEnvironment(const Frame& Frame, const VmValue* Window)
{
    if (Frame.Flags & Frame::HasTypeEnvironment)
        return Frame.Cold->Environment;
    return Frame.Runtime->Body->ParameterCount && Window[0].IsScriptObject()
               ? Window[0].AsScriptObject()->GetTypeDescriptor()
               : nullptr;
}

#if FEATHER_ENABLE_DEBUGGER
void Vm::SetDebugController(std::shared_ptr<VmDebugController> Input)
{
    if (ActiveRuns != 0 || ActiveNativeCalls != 0)
        throw std::logic_error("debug controller can only be replaced while the VM is idle");
    DebugController = std::move(Input);
}

std::size_t VmDebugContext::GetFrameCount() const
{
    return Execution->Frames.size();
}

DebugFrameView VmDebugContext::GetFrame(std::size_t FrameId, bool IncludeLocals) const
{
    if (FrameId >= Execution->Frames.size())
        throw std::out_of_range("debug frame ID out of range");
    const auto& Item = Execution->Frames[Execution->Frames.size() - 1 - FrameId];
    auto Pc = FrameId == 0 && TopFramePc ? *TopFramePc : Item.SitePc();
    const auto& Owner = Item.Runtime->Function->GetOwner();
    std::uint32_t FunctionId = 0;
    bool FoundFunction = false;
    for (std::size_t I = 0; I < Owner->Constants.size(); ++I)
    {
        const auto& Constant = Owner->Constants[I];
        if (Constant.Type == Constant::Kind::Function && Constant.Function.get() == Item.Runtime->Body)
        {
            FunctionId = static_cast<std::uint32_t>(I);
            FoundFunction = true;
            break;
        }
    }
    if (!FoundFunction)
        throw std::logic_error("debug frame function is not in its module");
    auto* Location = LocationEntryAt(*Item.Runtime->Body, Pc);
    auto Source = Location ? std::optional<SourceLocation>(Location->Source) : std::nullopt;
    if (Source)
        Source->ModuleId = Item.Runtime->Instance ? Item.Runtime->Instance->Id : std::string{};
    const auto& Body = *Item.Runtime->Body;
    std::span<const Value> Locals;
    if (IncludeLocals)
    {
        auto& Snapshot = LocalSnapshots[FrameId];
        Snapshot.resize(Body.LocalCount);
        for (std::size_t I = 0; I < Body.LocalCount; ++I)
            Snapshot[I] = Vm::ExportValue(Execution->Values[Item.LocalsBase + I]);
        Locals = Snapshot;
    }
    return {FrameId, FunctionId,         Body.DebugName, Pc, std::move(Source), !Location || Location->Breakable,
            Locals,  Body.LocalVariables};
}

std::vector<DebugNamedValue> VmDebugContext::GetGlobals(std::size_t FrameId) const
{
    (void)GetFrame(FrameId, false);
    const auto& Internal = Execution->Frames[Execution->Frames.size() - 1 - FrameId];
    const auto* Values = Internal.Runtime->Globals;
    std::vector<DebugNamedValue> Result;
    Result.reserve(Values->size());
    for (const auto& [Name, Data] : *Values)
        Result.push_back({Name, Vm::ExportValue(Data)});
    std::sort(Result.begin(), Result.end(), [](const auto& A, const auto& B) { return A.Name < B.Name; });
    return Result;
}

std::vector<DebugProperty> VmDebugContext::GetProperties(const Value& Input) const
{
    if (Input.GetType() != ValueType::Object)
        throw std::invalid_argument("debug properties require an object");
    std::vector<DebugProperty> Result;
    if (Input.IsScriptObject())
    {
        auto* Script = Input.AsScriptObject();
        if (Script->IsArray())
        {
            const auto Elements = Script->ExportArrayElements();
            Result.reserve(Elements.size() + 1);
            Result.push_back({Value::String("Length"), Value::Number(static_cast<double>(Elements.size()))});
            for (std::size_t I = 0; I < Elements.size(); ++I)
                Result.push_back({Value::Number(static_cast<double>(I)), Elements[I]});
            return Result;
        }
        if (Script->Shape)
        {
            Result.reserve(Script->Shape->FieldSlots.size());
            for (const auto& [Key, Slot] : Script->Shape->FieldSlots)
            {
                auto PublicKey = Key.Type == ValueType::String ? Value::String(Key.Text) : Value::Number(Key.Number);
                Result.push_back({std::move(PublicKey), Vm::ExportValue(Script->ReadSlot(Slot))});
            }
        }
        else
        {
            Result.reserve(Script->Members()->Count);
            Script->Members()->ForEach([&](VmValue Key, VmValue Data)
                                       { Result.push_back({Vm::ExportValue(Key), Vm::ExportValue(Data)}); });
        }
        return Result;
    }
    const auto& Native = Input.AsNativeObject();
    if (auto Error = std::dynamic_pointer_cast<ErrorObject>(Native))
        Result.push_back({Value::String("message"), Value::String(Error->GetMessage())});
    if (Native->GcVisibleMembers)
        for (const auto& [Name, Data] : *Native->GcVisibleMembers)
            Result.push_back({Value::String(Name), Data});
    std::sort(Result.begin(), Result.end(),
              [](const auto& A, const auto& B) { return A.Key.AsString() < B.Key.AsString(); });
    return Result;
}

Value VmDebugContext::Evaluate(std::size_t FrameId, const std::shared_ptr<Module>& EvaluationProgram,
                               std::uint32_t FunctionConstant, const std::vector<Value>& Arguments) const
{
    return Machine->EvaluateDebugExpression(*Execution, FrameId, EvaluationProgram, FunctionConstant, Arguments);
}

void VmDebugContext::SetLocal(std::size_t FrameId, std::size_t Slot, Value Input) const
{
    if (FrameId >= Execution->Frames.size())
        throw std::out_of_range("debug frame ID out of range");
    auto& Frame = Execution->Frames[Execution->Frames.size() - 1 - FrameId];
    if (Slot >= Frame.Runtime->Body->LocalCount)
        throw std::out_of_range("debug local slot out of range");
    const auto& Body = *Frame.Runtime->Body;
    const auto& Owner = *Frame.Runtime->Function->GetOwner();
    if (Slot >= Body.CaptureCount && Slot - Body.CaptureCount < Body.ParameterTypes.size())
    {
        std::string_view Type = Body.ParameterTypes[Slot - Body.CaptureCount];
        if (Type.starts_with("byref "))
            Type.remove_prefix(6);
        if (!Type.starts_with("ffi ") && !Owner.Accepts(Type, Input))
            throw std::invalid_argument("debug assignment violates parameter type");
    }
    if (Owner.Verification(Body).HasTypedInstructions)
    {
        auto Pc = FrameId == 0 && TopFramePc ? static_cast<unsigned>(*TopFramePc) : Frame.SitePc();
        const auto& Hooks = Codegen::GetCodegenHooks();
        if (!Hooks.RegisterAt)
            throw std::runtime_error("bytecode verifier is not loaded");
        auto Fact = Hooks.RegisterAt(Owner, Body, Pc, static_cast<unsigned>(Slot));
        using Bytecode::Kind;
        bool Accept = true;
        auto* Env = FrameTypeEnvironment(Frame, Execution->Values.data() + Frame.LocalsBase);
        // Previously checked locals may still depend on this receiver's type arguments.
        if (!Slot && Body.ParameterCount && !(Frame.Flags & Frame::HasTypeEnvironment) &&
            Owner.Verification(Body).UsesOpenTypes &&
            Env != (Input.IsScriptObject() ? Input.AsScriptObject()->GetTypeDescriptor() : nullptr))
            throw std::invalid_argument("debug assignment changes the frame type environment");
        if (auto Type = Bytecode::PrimitiveValueType(Fact.Tag))
            Accept = Input.GetType() == *Type;
        else
            switch (Fact.Tag)
            {
            case Kind::Import:
                Accept = false;
                break; // Fixed callable identity, not just a function type.
            case Kind::Class:
            case Kind::NonNullClass:
                Accept = Owner.Accepts(Owner.Classes[Fact.Id].Name, Input) &&
                         (Fact.Tag == Kind::Class || Input.IsScriptObject());
                if (Accept && Fact.Application != UINT32_MAX)
                    Accept =
                        Machine->Accepts(*Machine->BindType(Owner, static_cast<TypeId>(Fact.Application), Env), Input);
                break;
            case Kind::Contract:
            case Kind::NonNullContract:
            {
                Accept = Machine->Accepts(*Machine->BindType(Owner, static_cast<TypeId>(Fact.Id), Env), Input) &&
                         (Fact.Tag == Kind::Contract || Input.GetType() != ValueType::Null);
                break;
            }
            default:
                break;
            }
        if (!Accept)
            throw std::invalid_argument("debug assignment violates verified register type");
    }
    if (Slot < Frame.Runtime->Body->CaptureCount + Frame.Runtime->Body->ParameterCount &&
        !(Frame.Flags & Frame::HasArguments))
    {
        auto Args = Frame.OriginalArguments(Execution->Values);
        Frame.SaveArguments(Args);
    }
    auto& Local = Execution->Values[Frame.LocalsBase + Slot];
    if (auto* Referent = LocalReference::Resolve(Local))
        Referent->Set(Input);
    else
        Local = Machine->ImportValue(Input);
    if (auto It = LocalSnapshots.find(FrameId); It != LocalSnapshots.end())
        It->second[Slot] = Vm::ExportValue(Local);
}

void VmDebugContext::SetGlobal(std::size_t FrameId, std::string Name, Value Input) const
{
    ValidateUtf8(Name);
    if (FrameId >= Execution->Frames.size())
        throw std::out_of_range("debug frame ID out of range");
    const auto& Frame = Execution->Frames[Execution->Frames.size() - 1 - FrameId];
    Frame.Runtime->Function->GetOwner()->RequireWritable(Name);
    Frame.Runtime->Globals->insert_or_assign(std::move(Name), Machine->ImportValue(Input));
}

Value VmDebugContext::SetProperty(const Value& Target, const Value& Key, Value Input) const
{
    if (Target.GetType() != ValueType::Object)
        throw std::invalid_argument("debug property target must be an object");
    Value Result;
    if (Target.IsScriptObject())
        Result = Target.AsScriptObject()->SetRaw(Key, Input);
    else
        Result = Target.AsNativeObject()->SetMember(Key, Input);
    if (Result.IsError())
    {
        auto* ErrorValue = dynamic_cast<ErrorObject*>(Result.AsObject());
        throw std::invalid_argument(ErrorValue ? ErrorValue->GetMessage() : "property write failed");
    }
    return Result;
}
#endif

// 初始化 VM 实例：冻结入口模块、建立根
// shape、注册全部内置模块/函数（import/type/array/ByteBuffer/vm.GC）并预绑定常量与类型。
Vm::Vm(std::shared_ptr<Module> Input, std::size_t MaxScriptObjects, std::size_t MaxInstructionsPerInvocation)
    : ScriptObjectLimit(MaxScriptObjects), Lifetime(std::make_shared<VmLifetime>()),
      InstructionLimit(MaxInstructionsPerInvocation)
{
    if (!Input)
        throw std::invalid_argument("null module");
    if (ScriptObjectLimit == 0)
        throw std::invalid_argument("ScriptObject limit must be positive");
    if (InstructionLimit == 0)
        throw std::invalid_argument("instruction limit must be positive");
    Program = Input->FreezeModule();
    SourceProgram = Input;
    Shapes.push_back(std::make_unique<ObjectShape>());
    RootShape = Shapes.front().get();
    {
        alignas(ScriptObject) std::byte Probe[sizeof(ScriptObject) + ScriptObject::InlineSlotCount * sizeof(VmValue)];
        auto* Prototype = ::new (Probe) ScriptObject(this, nullptr, RootShape);
        std::memcpy(&ScriptObjectVptr, Prototype, sizeof(void*));
        Prototype->~ScriptObject();
    }
    UpdateCollectionThresholds(Collection::Major);
    HostFunctionType = &CreateNativeObjectType<HostFunctionObjectType>(CoreBuiltinsGuid);
    auto& ImportType = CreateNativeObjectType<NativeSingletonType>(CoreBuiltinsGuid, "Import");
    BuiltinImport = ImportValue(Value::FromObject(ImportType.Create<ImportFunction>(*this, ImportCallback)));
    Globals.emplace("#", BuiltinImport);
    auto& Reflection = CreateNativeObjectType<NativeSingletonType>(CoreBuiltinsGuid, "type");
    BuiltinTypeModule = ImportValue(Value::FromObject(Reflection.Create<TypeModule>()));
    auto& ArrayType = CreateNativeObjectType<NativeSingletonType>(CoreBuiltinsGuid, "array");
    BuiltinArray = ImportValue(Value::FromObject(ArrayType.Create<ArrayFunction>(*this)));
    Globals.emplace("array", BuiltinArray);
    Globals.emplace("#array", BuiltinArray);
    auto& BufferType = CreateNativeObjectType<NativeSingletonType>(CoreBuiltinsGuid, "ByteBuffer");
    BuiltinByteBuffer = ImportValue(Value::FromObject(BufferType.Create<ByteBufferConstructor>(*this)));
    Globals.emplace("ByteBuffer", BuiltinByteBuffer);
    auto& SetPathsType = CreateNativeObjectType<NativeSingletonType>(CoreBuiltinsGuid, "SetModulePaths");
    auto& GetPathsType = CreateNativeObjectType<NativeSingletonType>(CoreBuiltinsGuid, "GetModulePaths");
    auto SetPaths = Value::FromObject(SetPathsType.Create<ModulePathsFunction>(*this, true));
    auto GetPaths = Value::FromObject(GetPathsType.Create<ModulePathsFunction>(*this, false));
    auto& ArgcType = CreateNativeObjectType<NativeSingletonType>(CoreBuiltinsGuid, "GetArgumentCount");
    auto& ArgvType = CreateNativeObjectType<NativeSingletonType>(CoreBuiltinsGuid, "GetArgument");
    auto GetArgc = Value::FromObject(ArgcType.Create<FunctionArgumentsFunction>(ActiveExecution, true));
    auto GetArgv = Value::FromObject(ArgvType.Create<FunctionArgumentsFunction>(ActiveExecution, false));
    auto& InvokeType = CreateNativeObjectType<NativeSingletonType>(CoreBuiltinsGuid, "Invoke");
    auto Invoke = Value::FromObject(InvokeType.Create<InvokeFunction>(*this));
    auto& BindType = CreateNativeObjectType<NativeSingletonType>(CoreBuiltinsGuid, "Bind");
    auto Bind = Value::FromObject(BindType.Create<BindFunction>());
    auto& RawSetType = CreateNativeObjectType<NativeSingletonType>(CoreBuiltinsGuid, "RawSet");
    auto& GcClass = CreateNativeObjectType<NativeClassBase>(CoreBuiltinsGuid, "GC");
    GcClass.StaticMethod("RunSuppressed", {NativeValueType::Dynamic, {{"fn", NativeValueType::Dynamic}}},
                         [this](NativeCallFrame& Frame) { return RunGcSuppressed(Frame.Argument(0)); });
    GcClass.StaticMethod("Collect", {NativeValueType::Void, {}},
                         [this](NativeCallFrame&)
                         {
                             if (ActiveNativeCalls || (ActiveRuns && !CanCollectDuringRun()))
                                 return Value::Error("vm.GC.Collect requires a GC safepoint");
                             CollectGarbageImpl(Collection::Major);
                             return Value{};
                         });
    GcClass.StaticMethod("Stats", {NativeValueType::Dynamic, {}},
                         [this](NativeCallFrame&) { return CollectMemoryStatsValue(); });
    GcClass.StaticMethod("HeapSummary",
                         {NativeValueType::Array, {{"limit", NativeValueType::Number, Value::Number(20)}}},
                         [this](NativeCallFrame& Frame)
                         {
                             double D = Frame.ArgumentOrDefault(0).AsNumber();
                             if (!(D >= 0 && D == std::trunc(D)))
                                 return Value::Error("vm.GC.HeapSummary expects a non-negative integer limit");
                             return CollectHeapSummaryValue(static_cast<std::size_t>(D));
                         });
    auto Gc = GcClass.ClassValue();
    // Give the two trusted VM entry points stable identities, including for indirect calls.
    auto BindControl = [&](const char* Name)
    {
        auto Method = Gc.AsNativeObject()->GetMember(Value::String(Name));
        Gc.AsNativeObject()->SetGcVisibleMember(Name, Method);
        return Method.AsNativeObject();
    };
    GcCollect = BindControl("Collect");
    GcRunSuppressed = BindControl("RunSuppressed");
    auto& VmModuleType = CreateNativeObjectType<NativeSingletonType>(CoreBuiltinsGuid, "vm");
    BuiltinVmModule = ImportValue(Value::FromObject(VmModuleType.Create<VmModule>(
        std::move(SetPaths), std::move(GetPaths), std::move(GetArgc), std::move(GetArgv), std::move(Invoke),
        std::move(Bind), Value::FromObject(RawSetType.Create<RawSetFunction>()), std::move(Gc))));
    BindConstants(Program, true);
    PrebindTypes(*Program);
}

void Vm::LoadModule(std::string Id, std::shared_ptr<Module> Source, std::vector<std::string> ExportNames,
                    std::span<const std::uint8_t> Identity)
{
    if (Id.empty())
        throw std::invalid_argument("loaded module ID must be nonempty");
    ValidateUtf8(Id);
    if (!Source)
        throw std::invalid_argument("null loaded module");
    std::unordered_set<std::string> Exports;
    for (const auto& Name : ExportNames)
        if (!IsProgramIdentifier(Name) || !Exports.insert(Name).second)
            throw std::invalid_argument("invalid loaded module export");
    if (auto Found = LoadedModules.find(Id); Found != LoadedModules.end())
    {
        if (IsModuleBuiltFrom(Id, Source, Identity) && Found->second->Exports == Exports)
            return;
        throw std::invalid_argument("module ID already belongs to another program");
    }
    if (LoadedModules.size() >= 65'536)
        throw std::invalid_argument("too many loaded modules");
    auto Instance = std::make_shared<ModuleInstance>();
    Instance->Globals.emplace("#", BuiltinImport);
    Instance->Globals.emplace("array", BuiltinArray);
    Instance->Globals.emplace("#array", BuiltinArray);
    Instance->Globals.emplace("ByteBuffer", BuiltinByteBuffer);
    Instance->Id = Id;
    Instance->Source = Source;
    if (!Identity.empty())
        Instance->Identity = std::make_shared<const std::vector<std::uint8_t>>(Identity.begin(), Identity.end());
    Instance->Program = Source->FreezeModule();
    Instance->Exports = std::move(Exports);
    BindConstants(Instance->Program, true, Instance.get());
    Instance->Namespace = ImportValue(Value::FromObject(std::make_shared<ModuleNamespace>(Instance)));
    auto [Inserted, _] = LoadedModules.emplace(Id, Instance);
    try
    {
        ModuleByProgram.emplace(Instance->Program.get(), Instance);
        PrebindTypes(*Instance->Program);
    }
    catch (...)
    {
        ModuleByProgram.erase(Instance->Program.get());
        LoadedModules.erase(Inserted);
        throw;
    }
}

bool Vm::IsModuleBuiltFrom(std::string_view Id, const std::shared_ptr<Module>& Source,
                           std::span<const std::uint8_t> Identity) const
{
    auto Found = LoadedModules.find(std::string(Id));
    if (Found == LoadedModules.end())
        return false;
    const auto& Recorded = Found->second->Identity;
    if (Identity.empty())
        return !Recorded && Found->second->Source == Source;
    return Recorded && std::equal(Identity.begin(), Identity.end(), Recorded->begin(), Recorded->end());
}

Value Vm::CreateEnumNamespace(std::shared_ptr<const Module> Owner, std::uint32_t Index)
{
    if (!Owner || Index >= Owner->Enums.size())
        throw std::invalid_argument("invalid enum index");
    auto& Type = *BuiltinTypeModule.AsNativeObject()->GetNativeObjectType();
    return Value::FromObject(std::make_shared<EnumNamespace>(Type, std::move(Owner), Index));
}

Value Vm::GetModuleGlobal(std::string_view Id, const std::string& Name) const
{
    ValidateUtf8(Name);
    auto Found = LoadedModules.find(std::string(Id));
    if (Found == LoadedModules.end())
        throw std::invalid_argument("unknown loaded module");
    auto Global = Found->second->Globals.find(Name);
    return Global == Found->second->Globals.end() ? Value::Error("undefined global") : ExportValue(Global->second);
}

void Vm::SetModuleGlobal(std::string_view Id, std::string Name, Value Input)
{
    ValidateUtf8(Name);
    auto Found = LoadedModules.find(std::string(Id));
    if (Found == LoadedModules.end())
        throw std::invalid_argument("unknown loaded module");
    Found->second->Program->RequireWritable(Name);
    Found->second->Globals.insert_or_assign(std::move(Name), ImportValue(Input));
}

Value Vm::GetModuleNamespace(std::string_view Id) const
{
    auto Found = LoadedModules.find(std::string(Id));
    if (Found == LoadedModules.end())
        throw std::invalid_argument("unknown loaded module");
    return ExportValue(Found->second->Namespace);
}

std::string Vm::GetActiveModuleId() const
{
    if (!ActiveExecution || ActiveExecution->Frames.empty())
        return {};
    auto* Instance = ActiveExecution->Frames.back().Runtime->Instance;
    return Instance ? Instance->Id : std::string{};
}

Vm::YoungHeap::~YoungHeap()
{
    for (ScriptObject* Object : *this)
        RecycleObject{}(Object);
    std::free(Data);
}

void Vm::YoungHeap::push_back(ScriptObject* Object)
{
    if (End == Limit)
    {
        const std::size_t OldSize = static_cast<std::size_t>(End - Data);
        const std::size_t OldCap = static_cast<std::size_t>(Limit - Data);
        const std::size_t NewCap = std::max<std::size_t>(256, OldCap * 2);
        auto* NewData = static_cast<ScriptObject**>(std::malloc(NewCap * sizeof(ScriptObject*)));
        if (!NewData)
            throw std::bad_alloc();
        if (OldSize)
            std::memcpy(NewData, Data, OldSize * sizeof(ScriptObject*));
        std::free(Data);
        Data = NewData;
        End = NewData + OldSize;
        Limit = NewData + NewCap;
    }
    *End++ = Object;
}

ScriptObject* Vm::AllocateScriptObject(const TypeDescriptor* Type, ObjectShape* Shape)
{
    if (CollectionPending)
    {
        CollectGarbageIfSafe();
        if (GetScriptObjectCount() >= ScriptObjectLimit)
            throw std::bad_alloc();
    }
    const std::size_t RawBytes =
        Shape ? Shape->AllocationBytes : sizeof(ScriptObject) + sizeof(ScriptObject::ArrayStorage);
    const std::size_t AlignedBytes = (RawBytes + 7u) & ~std::size_t(7);
    if (AlignedBytes <= NurseryBlock::MaxObjectBytes)
    {
        if (!Nursery.Current || Nursery.Cursor + AlignedBytes > Nursery.ActiveEnd)
            AcquireNurserySpace(AlignedBytes);
        auto* Ptr = Nursery.Cursor;
        Nursery.Cursor = Ptr + AlignedBytes;
        auto* Result = ::new (Ptr) ScriptObject(this, Type, Shape);
        Result->State |= ScriptInBlock;
        ++Nursery.AllocatedObjects;
        ++TotalAllocatedScriptObjects;
        if (GetYoungObjectCount() >= NextMinorCollectionCount &&
            (!GcSuppressionDepth || GetScriptObjectCount() >= ScriptObjectLimit))
            CollectionPending = true;
        SyncYoungFastLimit();
        return Result;
    }
    auto* Block = Pool.Allocate(RawBytes);
    std::unique_ptr<ScriptObject, RecycleObject> NewObject(::new (Block) ScriptObject(this, Type, Shape));
    auto* Result = NewObject.get();
    auto* PrevLimit = YoungScriptHeap.Limit;
    YoungScriptHeap.push_back(Result);
    NewObject.release();
    ++TotalAllocatedScriptObjects;
    if (GetYoungObjectCount() >= NextMinorCollectionCount &&
        (!GcSuppressionDepth || GetScriptObjectCount() >= ScriptObjectLimit))
        CollectionPending = true;
    if (YoungScriptHeap.Limit != PrevLimit || CollectionPending)
        SyncYoungFastLimit();
    return Result;
}

ScriptObject* Vm::CreateScriptObject()
{
    return AllocateScriptObject(nullptr, RootShape);
}

ScriptObject* Vm::CreateInstance(const std::shared_ptr<const Module>& Owner, std::uint32_t Index,
                                 const TypeDescriptor* InstanceType)
{
    if ((Owner != Program && !ModuleByProgram.contains(Owner.get())) || Index >= Owner->Classes.size() ||
        Owner->Classes[Index].Interface || Owner->Classes[Index].NativeModule ||
        !Owner->Classes[Index].ImportAlias.empty())
        throw std::invalid_argument("invalid class construction");
    const auto& Fields = Owner->Classes[Index].Fields;
    auto* Base = DeclarationType(*Owner, Owner->Classes[Index].Name);
    if (!InstanceType)
    {
        InstanceType = Base;
        const auto& S = Owner->Classes[Index].Signature;
        if (S && !S->Parameters.empty())
        {
            auto* Dynamic = InternDescriptor({TypeKind::Dynamic, "dynamic"});
            TypeDescriptor Applied{TypeKind::Apply, {}, nullptr, nullptr, {Base}};
            Applied.Children.resize(1 + S->Parameters.size(), Dynamic);
            InstanceType = InternDescriptor(std::move(Applied));
        }
    }
    auto Interned = Descriptors.find(*InstanceType);
    if (Interned == Descriptors.end() || &*Interned != InstanceType || &InstanceType->Base() != Base)
        throw std::invalid_argument("invalid instance type environment");
    auto& Layout = ClassLayouts[InstanceType];
    if (!Layout.Shape)
    {
        for (const auto* C = &Owner->Classes[Index]; !C->DirectParent.empty();)
        {
            C = &*std::ranges::find(Owner->Classes, C->DirectParent, &Feather::ClassLayout::Name);
            if (!C->ImportAlias.empty() && !Owner->LinkedTypes.contains(C->Name))
                throw std::invalid_argument("unresolved imported parent " + C->Name);
        }
        ClassLayout New{.Type = InstanceType, .Shape = std::make_unique<ObjectShape>(), .Owner = Owner, .Index = Index};
        const auto& Fixed = Owner->BoundClasses[Index];
        New.Shape->Layout = &Fixed;
        if (Fixed.DependsOnType)
        {
            New.ResolvedStorage = std::make_unique<FieldStorageLayout>();
            New.Shape->Layout = New.ResolvedStorage.get();
        }
        for (const auto& Field : Fields)
        {
            auto* Type = BindType(*Owner, Field.Contract, InstanceType);
            New.Fields.push_back(Type);
            if (New.ResolvedStorage)
                New.ResolvedStorage->Append(Type->Kind == TypeKind::Primitive ? PrimitiveStorage(Type->Name)
                                                                              : StorageKind::Boxed);
        }
        New.Shape->Locations = New.Shape->Layout->Locations.data();
        New.Defaults.resize((New.Shape->Layout->StorageBytes + sizeof(VmValue) - 1) / sizeof(VmValue));
        New.Shape->AllocationBytes = sizeof(ScriptObject) + New.Defaults.size() * sizeof(VmValue);
        for (std::uint32_t I = 0; I < Fields.size(); ++I)
        {
            auto* Type = New.Fields[I];
            Value Default = Fields[I].Default;
            if (Fields[I].Initializer == FieldDefault::Implicit && Default.GetType() == ValueType::Null)
                Default = ImplicitDefault(*Type);
            if (Fields[I].Initializer == FieldDefault::EmptyArray)
                New.ArrayDefaults.push_back(I);
            else if (!Accepts(*Type, Default))
                throw std::invalid_argument("invalid default for " + Owner->Classes[Index].Name + "." + Fields[I].Name);
            New.Shape->FieldSlots.emplace(ScriptObject::Key{ValueType::String, Fields[I].Name, 0}, I);
            auto Field = New.Shape->Layout->Locations[I];
            auto Imported = ImportValue(Default);
            if (Imported.IsString() && Imported.StringBox()->Age < 2)
                YoungConstantStrings.push_back(Imported.StringBox());
            WriteStorage(reinterpret_cast<std::byte*>(New.Defaults.data()) + Field.Offset, Field.Kind, Imported);
        }
        const auto& ModuleConstants =
            Owner.get() == Program.get() ? ConstantValues : ModuleByProgram.at(Owner.get())->ConstantValues;
        const auto& Targets = Owner->BoundClasses[Index].Targets;
        New.VTable.reserve(Targets.size());
        for (auto TargetId : Targets)
            New.VTable.push_back(TargetId < ModuleConstants.size() ? ModuleConstants[TargetId] : VmValue{});
        std::size_t TotalInterfaceSlots = 0;
        for (const auto& [I, Slots] : Owner->BoundClasses[Index].Interfaces)
            TotalInterfaceSlots += Slots.size();
        New.InterfaceMethodPool.reserve(TotalInterfaceSlots);
        New.InterfaceTable.reserve(Owner->BoundClasses[Index].Interfaces.size());
        for (const auto& [I, Slots] : Owner->BoundClasses[Index].Interfaces)
        {
            auto* Iface = DeclarationType(*Owner, Owner->Classes[I].Name);
            New.Interfaces.emplace(Iface, Slots);
            const auto Offset = New.InterfaceMethodPool.size();
            for (auto Slot : Slots)
                New.InterfaceMethodPool.push_back(Slot < New.VTable.size() ? New.VTable[Slot] : VmValue{});
            New.InterfaceTable.push_back({Iface, New.InterfaceMethodPool.data() + Offset});
        }
        New.Shape->VTable = New.VTable.data();
        New.Shape->VTableSize = static_cast<std::uint32_t>(New.VTable.size());
        New.Shape->Interfaces = New.InterfaceTable.data();
        New.Shape->InterfaceCount = static_cast<std::uint32_t>(New.InterfaceTable.size());
        New.Shape->Class = &Layout;
        New.Shape->MethodKey = &InstanceType->Base();
        Layout = std::move(New);
    }
    return AllocateInstance(Layout);
}

ScriptObject* Vm::AllocateTyped(Op Opcode, Codegen::TypeGuard& Guard, bool WarmOnly)
{
    auto* Type = Guard.Expected;
    if (Opcode == Op::NewArray)
    {
        if (Guard.ArrayApplication)
            return AllocateArray(*Guard.ArrayApplication);
        if (WarmOnly)
            return nullptr;
        auto* Array = CreateArray(Type);
        Guard.ArrayApplication = Array->GetTypeDescriptor();
        return Array;
    }
    if (Guard.InstanceShape)
        return AllocateInstance(*Guard.InstanceShape->Class, WarmOnly);
    auto Found = ClassLayouts.find(Type);
    if (Found != ClassLayouts.end() && Found->second.Shape)
    {
        Guard.InstanceShape = Found->second.Shape.get();
        return AllocateInstance(Found->second, WarmOnly);
    }
    if (WarmOnly)
        return nullptr;
    const auto& Base = Type->Base();
    if (!Base.Owner)
        throw std::invalid_argument("expected script class");
    const auto& Owner = Base.Owner == Program.get() ? Program : ModuleByProgram.at(Base.Owner)->Program;
    return CreateInstance(Owner, Base.ClassIndex, Type);
}

ScriptObject* Vm::AllocateInstance(const ClassLayout& Layout, bool WarmOnly)
{
    // Native workers have unpublished frame homes. Defer a compound allocation
    // if a collection could occur before its last array is attached.
    auto Arrays = Layout.ArrayDefaults.size();
    bool MayCollect = Arrays && (CollectionPending || GetYoungObjectCount() + Arrays >= NextMinorCollectionCount);
    if (WarmOnly && MayCollect)
        return nullptr;
    auto* Instance = AllocateScriptObject(Layout.Type, Layout.Shape.get());
    if (!Layout.ArrayDefaults.empty())
    {
        auto Root = MayCollect ? AddToRoot(Value::FromScript(Instance)) : RootHandle{};
        for (auto Slot : Layout.ArrayDefaults)
        {
            auto* Type = Layout.Fields[Slot];
            auto* Array = Type->Kind == TypeKind::Apply ? AllocateArray(*Type) : CreateArray(nullptr);
            Instance->WriteSlot(Slot, VmValue::FromScript(Array));
        }
    }
    return Instance;
}

const TypeDescriptor* Vm::PrimitiveDescriptor(ValueType Type)
{
    const char* Name;
    switch (Type)
    {
    case ValueType::Number:
        Name = "number";
        break;
    case ValueType::Bool:
        Name = "bool";
        break;
    case ValueType::Byte:
        Name = "byte";
        break;
    case ValueType::String:
        Name = "string";
        break;
    case ValueType::Null:
        Name = "null";
        break;
    default:
        throw std::invalid_argument("expected primitive type");
    }
    return InternDescriptor({TypeKind::Primitive, Name});
}

const TypeDescriptor* Vm::NativeDescriptor(const NativeTypeId& Type)
{
    auto* Native = FindNativeObjectType(Type);
    if (!Native)
        throw std::invalid_argument("unknown native type");
    return InternDescriptor({TypeKind::DeclRef, Type.Name, nullptr, Native});
}

ScriptObject* Vm::CreateArray(const TypeDescriptor* Element)
{
    if (!Element)
        Element = InternDescriptor({TypeKind::Dynamic, "dynamic"});
    else if (auto It = Descriptors.find(*Element); It == Descriptors.end() || &*It != Element)
        throw std::invalid_argument("array element descriptor belongs to another VM");
    auto* Base = InternDescriptor({TypeKind::DeclRef, "Array"});
    auto* Application = InternDescriptor({TypeKind::Apply, {}, nullptr, nullptr, {Base, Element}});
    return AllocateArray(*Application);
}

ScriptObject* Vm::AllocateArray(const TypeDescriptor& Application)
{
    return AllocateScriptObject(&Application, nullptr);
}

bool Vm::OwnsScript(const Value& Input) const
{
    // 先按 16KB 对齐块表 O(1) 校验块内脚本对象，再回退至大对象有序堆二分查找。
    const auto& Reference = Input.Data.Script;
    const auto Addr = reinterpret_cast<std::uintptr_t>(Reference.Pointer);
    if ((Addr & 7u) == 0)
    {
        auto* Block = reinterpret_cast<const NurseryBlock*>(Addr & NurseryBlock::Mask);
        if (BlockRegistry.contains(Block))
        {
            const auto* Ptr = reinterpret_cast<const std::byte*>(Reference.Pointer);
            const auto* Limit = Block == Nursery.Current && Block->Generation != 2 ? Nursery.Cursor : Block->Cursor;
            if (Ptr < Block->Start() || Ptr >= Limit)
                return false;
            if (!Block->Holes.empty())
            {
                for (std::size_t I = 0; I < Block->Holes.size(); ++I)
                {
                    const auto& H = Block->Holes[I];
                    const auto* GapStart =
                        (Block == Nursery.Current && Block->Generation == 2 && I == Block->ActiveHoleIndex)
                            ? Nursery.Cursor
                            : H.Start;
                    if (Ptr >= GapStart && Ptr < H.End)
                        return false;
                }
            }
            return !(Reference.Pointer->State & ScriptDead) &&
                   Reference.Pointer->AllocationId == Reference.AllocationId;
        }
    }
    auto Search = [&](const auto& Heap) -> bool
    {
        auto Raw = [](const auto& Entry) noexcept -> const ScriptObject*
        {
            if constexpr (std::is_pointer_v<std::decay_t<decltype(Entry)>>)
                return Entry;
            else
                return Entry.get();
        };
        if (Heap.empty() || Reference.AllocationId > Raw(Heap.back())->AllocationId)
            return false;
        const auto Distance = Raw(Heap.back())->AllocationId - Reference.AllocationId;
        if (Distance < Heap.size())
        {
            const auto* Candidate = Raw(Heap[Heap.size() - 1 - Distance]);
            if (Candidate->AllocationId == Reference.AllocationId)
                return Candidate == Reference.Pointer;
        }
        auto It = std::lower_bound(Heap.begin(), Heap.end(), Reference.AllocationId,
                                   [&](const auto& Object, std::size_t Id) { return Raw(Object)->AllocationId < Id; });
        return It != Heap.end() && Raw(*It)->AllocationId == Reference.AllocationId && Raw(*It) == Reference.Pointer;
    };
    if (!OldScriptHeap.empty() && Reference.AllocationId <= OldScriptHeap.back()->AllocationId)
        return Search(OldScriptHeap);
    return Search(YoungScriptHeap);
}

Value Vm::GetGlobal(const std::string& Name) const
{
    ValidateUtf8(Name); // Validate the host-supplied UTF-8 key.
    auto Found = Globals.find(Name);
    return Found == Globals.end() ? Value::Error("undefined global") : Vm::ExportValue(Found->second);
}

void Vm::ValidateOwnedValue(const Value& Input) const
{
    if (Input.GetType() != ValueType::Object)
        return;
    if (Input.IsScriptObject())
    {
        if (!OwnsScript(Input))
            throw std::invalid_argument("ScriptObject belongs to another VM");
        return;
    }
    const auto* Type = Input.AsNativeObject()->GetNativeObjectType();
    if (Type && &Type->GetVm() != this)
        throw std::invalid_argument("native object belongs to another VM");
    if (Input.GetObjectType() == ObjectType::Function)
    {
        auto* Function = CallablePrototype(Input.AsObject());
        if (!Function && dynamic_cast<const ScriptMemberInvoker*>(Input.AsObject()))
            return;
        if (!Function || (Function->GetOwner() != Program && !ModuleByProgram.contains(Function->GetOwner().get())))
            throw std::invalid_argument("function belongs to another VM module");
    }
}

void Vm::SetGlobal(std::string Name, Value Input)
{
    ValidateUtf8(Name);
    Program->RequireWritable(Name);
    Globals.insert_or_assign(std::move(Name), ImportValue(Input));
}

Value DeclaredHostFunction::Call(std::span<const Value> Args)
{
    auto& Machine = GetNativeObjectType()->GetVm();
    const auto& Types = Signature()->Children;
    if (Args.size() >= Types.size())
        return Value::Error("wrong host argument count");
    for (size_t I = 0; I + 1 < Types.size(); ++I)
    {
        auto* T = Types[I];
        if (T->Kind == TypeKind::Qualified && T->Name == "?")
        {
            if (I >= Args.size())
                continue;
            T = T->Children.front();
        }
        if (I >= Args.size())
            return Value::Error("missing host argument");
        auto V = Args[I];
        if (T->Kind == TypeKind::Qualified && T->Name == "byref ")
        {
            auto* Ref = LocalReference::Resolve(V);
            if (!Ref)
                return Value::Error("expected live reference");
            V = Machine.ExportValue(Ref->Load(Machine));
            T = T->Children.front();
        }
        if (!Machine.Accepts(*T, V))
            return Value::Error("expected host argument of type " + T->Text());
    }
    auto V = Target->Call(Args);
    Machine.ValidateOwnedValue(V);
    if (!V.IsError() && !Machine.Accepts(*Types.back(), V))
        return Value::Error("expected host result of type " + Types.back()->Text());
    return V;
}

void Vm::RegisterNativeFunction(std::string Name, std::shared_ptr<NativeObject> Input)
{
    if (!Input || !Input->IsCallable())
        throw std::invalid_argument("native function must be callable");
    ValidateUtf8(Name);
    auto It = Program->Bindings.find(Name);
    if (It == Program->Bindings.end() || It->second.Kind != BindingKind::Var ||
        Program->Types.at(It->second.Target).Kind != TypeKind::FunctionSignature)
        throw std::invalid_argument("native function requires a declared signature: " + Name);
    RegisterNativeObject(Input);
    SetGlobal(std::move(Name), Value::FromObject(HostFunctionType->CreateObject<DeclaredHostFunction>(
                                   Program, It->second.Target, std::move(Input))));
}

RootHandle::RootHandle(Vm* InputOwner, std::weak_ptr<int> InputLifetime, std::uint64_t InputToken)
    : Owner(InputOwner), Lifetime(std::move(InputLifetime)), Token(InputToken)
{
}

RootHandle::RootHandle(RootHandle&& Other) noexcept
    : Owner(std::exchange(Other.Owner, nullptr)), Lifetime(std::move(Other.Lifetime)),
      Token(std::exchange(Other.Token, 0))
{
}

RootHandle& RootHandle::operator=(RootHandle&& Other) noexcept
{
    if (this != &Other)
    {
        if (Token && !Lifetime.expired())
            Owner->RemoveFromRoot(Token);
        Owner = std::exchange(Other.Owner, nullptr);
        Lifetime = std::move(Other.Lifetime);
        Token = std::exchange(Other.Token, 0);
    }
    return *this;
}

RootHandle::~RootHandle()
{
    if (Token && !Lifetime.expired())
        Owner->RemoveFromRoot(Token);
}

Value RootHandle::Get() const
{
    if (!Token || Lifetime.expired())
        throw std::logic_error("RootHandle is invalid");
    return Owner->HostRoots.at(Token);
}

void RootHandle::Reset()
{
    if (!Token)
        throw std::logic_error("RootHandle already released");
    if (!Lifetime.expired())
        Owner->RemoveFromRoot(Token);
    Owner = nullptr;
    Token = 0;
    Lifetime.reset();
}

RootHandle Vm::AddToRoot(Value Input)
{
    if (NextRootToken == 0)
        throw std::overflow_error("RootHandle token space exhausted");
    auto Token = NextRootToken++;
    HostRoots.emplace(Token, std::move(Input));
    return RootHandle(this, std::shared_ptr<int>(Lifetime, &Lifetime->RootAnchor), Token);
}

void Vm::RemoveFromRoot(std::uint64_t Token)
{
    if (HostRoots.erase(Token) != 1)
        throw std::logic_error("RootHandle already released");
}

void Vm::RegisterNativeObjectType(std::shared_ptr<NativeObjectType> Input)
{
    if (!Input)
        throw std::invalid_argument("null NativeObjectType");
    if (&Input->GetVm() != this)
        throw std::invalid_argument("NativeObjectType belongs to another VM");
    bool Any = false;
    for (auto Byte : Input->GetId().Module.Bytes)
        Any = Any || Byte != 0;
    if (!Any)
        throw std::invalid_argument("native module GUID is zero");
    if (NativeTypes.contains(Input->GetId()))
        throw std::invalid_argument("duplicate native object type");
    OwnedNativeTypes.push_back(Input);
    try
    {
        NativeTypes.emplace(Input->GetId(), Input.get());
    }
    catch (...)
    {
        OwnedNativeTypes.pop_back();
        throw;
    }
}

NativeObjectType* Vm::FindNativeObjectType(const NativeTypeId& Id) const
{
    auto Found = NativeTypes.find(Id);
    return Found == NativeTypes.end() ? nullptr : Found->second;
}

Value Vm::GetFunctionConstant(const Module& Owner, std::uint32_t Index) const
{
    const auto& Values = &Owner == Program.get() ? ConstantValues : ModuleByProgram.at(&Owner)->ConstantValues;
    if (!Owner.Constants.at(Index).Function)
        throw std::invalid_argument("expected function constant");
    return ExportValue(Values.at(Index));
}

Value Vm::Run(std::uint32_t FunctionConstant, const std::vector<Value>& Arguments)
{
    if (ActiveRuns == 0)
    {
        FaultLocation.reset();
        FaultException = {};
        FaultObject = nullptr;
    }
    if (FunctionConstant >= ConstantValues.size() ||
        Program->Constants[FunctionConstant].Type != Constant::Kind::Function)
        throw std::invalid_argument("entry is not a function constant");
    ExecutionState Execution;
    InitializeFrame(*this, Execution, ConstantValues[FunctionConstant], Arguments);
    return Execute(Execution);
}

ScriptFunctionAddress Vm::GetFunctionAddress(const Value& Input) const
{
    if (Input.GetType() != ValueType::Object || Input.GetObjectType() != ObjectType::Function)
        throw std::invalid_argument("expected a script function");
    ValidateOwnedValue(Input);
    const auto* Function = FunctionObject::FromObject(Input.AsObject());
    if (!Function)
        throw std::invalid_argument("capturing closure has no transferable constant address");
    const auto* Table = &ConstantValues;
    ScriptFunctionAddress Address{};
    if (Function->GetOwner() != Program)
    {
        const auto& Instance = *ModuleByProgram.at(Function->GetOwner().get());
        if (!Instance.Identity)
            throw std::invalid_argument("function module has no transferable program identity");
        Table = &Instance.ConstantValues;
        Address.ModuleId = Instance.Id;
        Address.ModuleIdentity = Instance.Identity;
    }
    auto Found = std::find_if(Table->begin(), Table->end(), [&](VmValue Entry)
                              { return Entry.IsNativeObject() && Entry.AsNativeObject() == Function; });
    if (Found == Table->end())
        throw std::invalid_argument("function has no address in its module");
    Address.Constant = static_cast<std::uint32_t>(Found - Table->begin());
    return Address;
}

const VmValue* Vm::FindScriptMethod(const ScriptObject& Object, const std::string& Name,
                                    std::uint32_t* FunctionConstant) const
{
    auto* Owner = Object.GetClassModule();
    if (!Owner)
        return nullptr;
    const auto& Methods = Owner->Classes[Object.GetClassIndex()].Methods;
    auto It = Methods.find(Name);
    if (It == Methods.end())
        return nullptr;
    if (FunctionConstant)
        *FunctionConstant = It->second;
    const auto& Constants = Owner == Program.get() ? ConstantValues : ModuleByProgram.at(Owner)->ConstantValues;
    return &Constants[It->second];
}

bool Vm::IsCallable(const Value& Input) const
{
    if (Input.IsScriptObject())
        return FindScriptMethod(*Input.AsScriptObject(), "meta:call") != nullptr;
    return Input.GetType() == ValueType::Object && !Input.IsScriptObject() && Input.AsNativeObject()->IsCallable();
}
#if FEATHER_ENABLE_JIT
void RuntimeBridge::BindCallback(Vm& M, const FunctionRuntime& Target, Jit::CallbackDirect& D)
{
    if (Target.Function->GetOwner() != M.Program && !M.ModuleByProgram.contains(Target.Function->GetOwner().get()))
        return;
    D.Entry = &Target.CallbackEntry;
    D.Budget = &M.Lifetime->CallbackBudget;
#if FEATHER_ENABLE_AOT
    if (!Target.AotEntry)
#endif
        D.Mode = M.Lifetime->Jit.ModeSlot();
    D.Context = &Target.CallbackContext;
    Target.CallbackContext = {FeatherGetRuntimeAbi(), reinterpret_cast<const void* const*>(Target.Sites.Functions),
                              reinterpret_cast<const uint64_t*>(Target.Constants),
                              reinterpret_cast<const uint8_t*>(&M.CollectionPending), nullptr};
}
#endif
Value Vm::CallVmValues(ExecutionState& State, const FunctionRuntime& Target, std::span<const VmValue> Args)
{
    if (ActiveRuns + GcSuppressionDepth >= 64)
        throw std::runtime_error("VM reentrant call depth exceeded");
    if (Target.Function->GetOwner() != Program && !ModuleByProgram.contains(Target.Function->GetOwner().get()))
        throw std::invalid_argument("foreign callback target");
    if (!State.Frames.empty() || Args.size() != Target.Body->ParameterCount || Target.Body->CaptureCount)
        throw std::logic_error("invalid callback frame");
    auto& Frame = State.Frames.Enter();
    Frame = {};
    Frame.Runtime = &Target;
    Frame.SavedIp = Target.Code ? Target.Code + 1 : nullptr;
    try
    {
        State.Values.assign(Args.begin(), Args.end());
        if (Target.WritesParameters)
            Frame.SaveArguments(Args);
        PrepareRegisters(*this, Frame, State.Values, Args.size(), nullptr);
        auto Result = Execute(State, true);
        while (!State.Frames.empty())
            State.Frames.Pop();
        return Result;
    }
    catch (...)
    {
        State = ExecutionState{};
        throw;
    }
}

Value Vm::Call(Value Target, std::vector<Value> Arguments)
{
    return CallInEnvironment(std::move(Target), std::move(Arguments), nullptr);
}

Value Vm::CallFactory(Value Target, std::vector<Value> Arguments, const TypeDescriptor& Environment)
{
    auto It = Descriptors.find(Environment);
    if (It == Descriptors.end() || &*It != &Environment)
        throw std::invalid_argument("foreign factory environment");
    return CallInEnvironment(std::move(Target), std::move(Arguments), &Environment);
}

Value Vm::RunGcSuppressed(const Value& Callable)
{
    if (!IsCallable(Callable))
        return Value::Error("vm.GC.RunSuppressed expects a callable");
    Value Result;
    try
    {
        ActiveRunGuard Scope(GcSuppressionDepth, [this] { RefreshCollectionPending(); });
        RefreshCollectionPending();
        Result = CallInEnvironment(Callable, {}, nullptr, ActiveExecution);
    }
    catch (...)
    {
        MaybeCollectGarbage();
        throw;
    }
    if (CollectionPending && !GcSuppressionDepth)
    {
        auto Root = AddToRoot(Result);
        MaybeCollectGarbage();
    }
    return Result;
}

Value Vm::CallNative(NativeObject& Target, std::span<const Value> Arguments)
{
    if (&Target == GcCollect.get() || &Target == GcRunSuppressed.get())
        return Target.Call(Arguments);
    ActiveRunGuard Guard(ActiveNativeCalls);
    return Target.Call(Arguments);
}

Value Vm::CallInEnvironment(Value Target, std::vector<Value> Arguments, const TypeDescriptor* Environment,
                            ExecutionState* GcParent)
{
    if (ActiveRuns + GcSuppressionDepth >= 64)
        throw std::runtime_error("VM reentrant call depth exceeded");
    std::vector<RootHandle> Roots;
    Roots.push_back(AddToRoot(Target));
    for (const auto& Argument : Arguments)
        Roots.push_back(AddToRoot(Argument));
    for (unsigned Depth = 0; Depth < 64; ++Depth)
    {
        if (Target.GetType() != ValueType::Object)
            return Value::Error("value is not callable");
        if (Target.IsScriptObject())
        {
            auto* Fn = FindScriptMethod(*Target.AsScriptObject(), "meta:call");
            if (!Fn)
                return Value::Error("value is not callable");
            Arguments.insert(Arguments.begin(), Target);
            Target = ExportValue(*Fn);
        }
        auto* Native = Target.AsNativeObject().get();
        if (!Native->IsCallable())
            return Value::Error("value is not callable");
        if (auto* Bound = dynamic_cast<BoundFunction*>(Native))
        {
            Target = Bound->Expand(Arguments);
            Roots.push_back(AddToRoot(Target));
            for (const auto& A : Arguments)
                Roots.push_back(AddToRoot(A));
            continue;
        }
        if (dynamic_cast<InvokeFunction*>(Native))
        {
            if (Depth == 63)
                return Value::Error("Invoke forwarding limit exceeded");
            if (auto Failure = InvokeFunction::Expand(Arguments, Target, Arguments); Failure.IsError())
                return Failure;
            Roots.push_back(AddToRoot(Target));
            for (const auto& Argument : Arguments)
                Roots.push_back(AddToRoot(Argument));
            continue;
        }
        auto* Closure = ClosureObject::FromObject(Native);
        if (Closure || Native->HasFlag(Object::Flag::ScriptFunction))
        {
            ExecutionState Execution;
            Execution.GcParent = GcParent;
            auto Function = Closure ? Value::FromObject(Closure->Function) : Target;
            InitializeFrame(*this, Execution, ImportValue(Function), Arguments, Closure);
            if (Environment)
            {
                auto& Frame = Execution.Frames.back();
                Frame.Flags |= Frame::HasTypeEnvironment;
                Frame.EnsureExtras().Environment = Environment;
            }
            return Execute(Execution);
        }

        struct Restore
        {
            const TypeDescriptor*& Slot;
            const TypeDescriptor* Saved;

            ~Restore()
            {
                Slot = Saved;
            }
        } GuardType{NativeEnvironment, std::exchange(NativeEnvironment, Environment)};

        return CallNative(*Native, Arguments);
    }
    return Value::Error("Invoke forwarding limit exceeded");
}

Value Vm::RunModule(std::string_view Id, std::uint32_t FunctionConstant, const std::vector<Value>& Arguments)
{
    if (ActiveRuns == 0)
    {
        FaultLocation.reset();
        FaultException = {};
        FaultObject = nullptr;
    }
    auto Found = LoadedModules.find(std::string(Id));
    if (Found == LoadedModules.end())
        throw std::invalid_argument("unknown loaded module");
    const auto& Instance = *Found->second;
    if (FunctionConstant >= Instance.ConstantValues.size() ||
        Instance.Program->Constants[FunctionConstant].Type != Constant::Kind::Function)
        throw std::invalid_argument("entry is not a function constant");
    ExecutionState Execution;
    InitializeFrame(*this, Execution, Instance.ConstantValues[FunctionConstant], Arguments);
    return Execute(Execution);
}

void Vm::SetScriptArgs(std::vector<std::string> Arguments)
{
    ScriptArgs = std::move(Arguments);
}

const std::vector<std::string>& Vm::GetScriptArgs() const
{
    return ScriptArgs;
}

void Vm::SetExitCode(int Code)
{
    ExitCode = Code;
}

int Vm::GetExitCode() const
{
    return ExitCode;
}

const std::vector<std::string>& Vm::GetModulePaths() const
{
    return static_cast<VmModule*>(BuiltinVmModule.AsNativeObject())->Paths;
}

void Vm::SetModulePaths(std::vector<std::string> Paths)
{
    if (Paths.size() > 65536)
        throw std::invalid_argument("too many module paths");
    for (const auto& Path : Paths)
    {
        if (Path.empty() || Path.find('\0') != std::string::npos)
            throw std::invalid_argument("module paths must be non-empty strings without NUL");
        ValidateUtf8(Path);
    }
    static_cast<VmModule*>(BuiltinVmModule.AsNativeObject())->Paths = std::move(Paths);
}

#if FEATHER_ENABLE_DEBUGGER
Value Vm::EvaluateDebugExpression(ExecutionState& PausedExecution, std::size_t FrameId,
                                  const std::shared_ptr<Module>& EvaluationProgram, std::uint32_t FunctionConstant,
                                  const std::vector<Value>& Arguments)
{
    if (!EvaluationProgram)
        throw std::invalid_argument("missing debug expression program");
    if (FrameId >= PausedExecution.Frames.size())
        throw std::out_of_range("debug frame ID out of range");

    const auto& PausedFrame = PausedExecution.Frames[PausedExecution.Frames.size() - 1 - FrameId];
    auto Instance = std::make_shared<ModuleInstance>();
    Instance->Id = "<debug-expression>";
    Instance->Source = EvaluationProgram;
    Instance->Program = EvaluationProgram->FreezeModule();
    Instance->Globals = *PausedFrame.Runtime->Globals;
    BindConstants(Instance->Program, false, Instance.get());
    if (FunctionConstant >= Instance->ConstantValues.size() ||
        Instance->Program->Constants[FunctionConstant].Type != Constant::Kind::Function)
        throw std::invalid_argument("debug expression entry is not a function constant");
    auto [Registration, Inserted] = ModuleByProgram.emplace(Instance->Program.get(), Instance);
    if (!Inserted)
        throw std::logic_error("debug expression module identity collision");

    struct EvaluationGuard
    {
        Vm& Machine;
        const Module* Program;

        explicit EvaluationGuard(Vm& Input, const Module* Program) : Machine(Input), Program(Program)
        {
            ++Machine.DebugCallbackSuppression;
        }

        ~EvaluationGuard()
        {
            --Machine.DebugCallbackSuppression;
            Machine.ModuleByProgram.erase(Program);
        }
    } Guard(*this, Instance->Program.get());

    ExecutionState Evaluation;
    InitializeFrame(*this, Evaluation, Instance->ConstantValues[FunctionConstant], Arguments);
    auto Result = Execute(Evaluation);
    if (Result.GetType() == ValueType::Object && Result.GetObjectType() == ObjectType::Function)
    {
        auto* Function = CallablePrototype(Result.AsObject());
        if (Function && Function->GetOwner() == Instance->Program)
            throw std::invalid_argument("debug expression cannot return a temporary function");
    }
    return Result;
}
#endif

Value Vm::InitializeModule(std::string_view Id, std::uint32_t Initializer)
{
    auto Found = LoadedModules.find(std::string(Id));
    if (Found == LoadedModules.end())
        throw std::invalid_argument("unknown loaded module");
    auto& Instance = *Found->second;
    if (Instance.Initialization == ModuleInstance::State::Initializing)
        throw std::runtime_error("circular module initialization");
    if (Instance.Initialization == ModuleInstance::State::Initialized)
        return {};
    if (Instance.Initialization == ModuleInstance::State::Failed)
        return ExportValue(Instance.InitializationError);
    if (Initializer >= Instance.ConstantValues.size() ||
        Instance.Program->Constants[Initializer].Type != Constant::Kind::Function ||
        Instance.Program->Constants[Initializer].Function->ParameterCount != 0)
        throw std::invalid_argument("invalid loaded module initializer");
    Instance.Initialization = ModuleInstance::State::Initializing;
    try
    {
        auto Result = RunModule(Id, Initializer);
        if (Result.IsError())
        {
            Instance.InitializationError = ImportValue(Result);
            Instance.Initialization = ModuleInstance::State::Failed;
        }
        else
            Instance.Initialization = ModuleInstance::State::Initialized;
        return Result;
    }
    catch (...)
    {
        Instance.Initialization = ModuleInstance::State::Loaded;
        throw;
    }
}

std::optional<SourceLocation> Vm::GetErrorLocation(const Value& Input) const
{
    if (!Input.IsError())
        return std::nullopt;
    auto* Error = dynamic_cast<ErrorObject*>(Input.AsObject());
    if (!Error)
        return std::nullopt;
    auto Found = ErrorLocations.find(Error);
    if (Found == ErrorLocations.end())
        return std::nullopt;
    auto Owner = Found->second.Lifetime.lock();
    if (!Owner || Owner.get() != Error)
        return std::nullopt;
    return Found->second.Source;
}

static constexpr char ArrayMethodReceiver = 0;

#if FEATHER_ENABLE_CODEGEN
void FunctionRuntime::BindSsaSites() const
{
    NativeEntries = Verified.NativeEntries.data();
    const auto Count = Body->InstructionCount();
    if (Body->Code.empty())
    {
        if ((Body->SiteMask & FunctionPrototype::SiteGlobal) && GlobalCache.empty())
            GlobalCache.resize(Count);
        if ((Body->SiteMask & FunctionPrototype::SiteShape) && ShapeCache.empty())
            ShapeCache.resize(Count);
        if ((Body->SiteMask & FunctionPrototype::SiteMethod) && MethodCache.empty())
            MethodCache.resize(Count);
        if ((Body->SiteMask & FunctionPrototype::SiteAlloc) && FastAllocations.empty())
            FastAllocations.resize(Count);
    }
    else
    {
        for (unsigned Pc = 0; Pc < Count; ++Pc)
        {
            const auto& I = Body->Code[Pc];
            switch (I.Code)
            {
            case Op::GetGlobal:
            case Op::SetGlobal:
            case Op::CallGlobal:
                if (GlobalCache.empty())
                    GlobalCache.resize(Count);
                break;
            case Op::StoreSlot:
                if (!(I.Flags & Instruction::Proven) && ShapeCache.empty())
                    ShapeCache.resize(Count);
                break;
            case Op::GetField:
            case Op::SetField:
                if (ShapeCache.empty())
                    ShapeCache.resize(Count);
                break;
            case Op::ResolveMethod:
            case Op::CallVirtual:
                if (MethodCache.empty())
                    MethodCache.resize(Count);
                break;
            case Op::NewInstance:
                if (FastAllocations.empty())
                    FastAllocations.resize(Count);
                break;
            default:
                break;
            }
        }
    }
    Sites.ParameterCount = Body->ParameterCount;
    Sites.Foreign = ForeignSites;
#ifdef FEATHER_TYPE_CONTRACTS
    Sites.CheckReturn = Body->ReturnType != "dynamic";
#else
    Sites.SimpleArity = SimpleArity == Body->ParameterCount;
#endif
    Sites.Globals = GlobalCache.data();
    Sites.Shapes = ShapeCache.data();
    Sites.Methods = MethodCache.data();
    Sites.Types = TypeGuards;
    Sites.ArrayReceiver = &ArrayMethodReceiver;
    Sites.Allocations = FastAllocations.data();
}

#endif

static VmValue FindCachedMethod(const Codegen::MethodSite& Site, const void* Receiver)
{
    for (const auto& Entry : Site.Entries)
        if (Entry.Receiver == Receiver)
            return Entry.Target;
    return {};
}

static void CacheMethod(Codegen::MethodSite& Site, const void* Receiver, VmValue Target)
{
    auto& Entries = Site.Entries;
    std::move_backward(Entries.begin(), Entries.end() - 1, Entries.end());
    Entries.front() = {Receiver, Target};
}

const VmValue* Vm::FindSiteMethod(const Frame& Current, std::size_t Pc, const ScriptObject& Receiver,
                                  const std::string& Name)
{
    auto* Owner = Receiver.GetClassModule();
    if (!Owner)
        return nullptr;
    auto& Cache = Current.Runtime->MethodCache;
    if (Cache.empty())
        Cache.resize(Current.Runtime->Body->InstructionCount());
    auto& Entry = Cache[Pc];
    auto* Method = FindScriptMethod(Receiver, Name);
    if (Method && Method->NativeBox()->Script->Rooted)
        CacheMethod(Entry, Receiver.Shape->MethodKey, *Method);
    return Method;
}

#if defined(_MSC_VER)
#define FEATHER_NOINLINE __declspec(noinline)
#define FEATHER_FORCEINLINE __forceinline
#elif defined(__GNUC__)
#define FEATHER_NOINLINE __attribute__((noinline))
#define FEATHER_FORCEINLINE inline __attribute__((always_inline))
#else
#define FEATHER_NOINLINE
#define FEATHER_FORCEINLINE inline
#endif

// Keep small argument buffers at shallow depths for functions that overwrite parameters.
FEATHER_NOINLINE static void ReleaseExtras(Frame& F, std::size_t Depth)
{
    if (!F.Cold)
        return;
    if (Depth > 16 || F.Cold->Arguments.capacity() > 4096)
    {
        F.Cold.reset();
        return;
    }
    F.Cold->Environment = nullptr;
    F.Cold->Arguments.clear();
    F.Cold->Borrows.clear();
    F.Cold->ReferenceLifetime.reset();
    F.Cold->OwnedFunction.reset();
    F.Cold->SetterInput = {};
}

FEATHER_NOINLINE void FrameStack::Grow()
{
    if (Depth == Limit)
        throw std::runtime_error("VM call depth exceeded");
    Slots.resize(std::clamp(Depth * 2, std::size_t{8}, Limit));
}

struct ScriptFault
{
    VmValue Error;
};

static FEATHER_FORCEINLINE double ArithmeticResult(Op Instruction, double A, double B)
{
    switch (Instruction)
    {
    case Op::Add:
    case Op::AddConst:
        return A + B;
    case Op::Sub:
    case Op::SubConst:
        return A - B;
    case Op::Mul:
    case Op::MulConst:
        return A * B;
    case Op::Div:
        // Preserve explicit IEEE-754 behavior with host divide-by-zero traps.
        if (B == 0)
        {
            if (A == 0 || std::isnan(A))
                return std::numeric_limits<double>::quiet_NaN();
            return std::copysign(std::numeric_limits<double>::infinity(), A * std::copysign(1.0, B));
        }
        return A / B;
    default:
        throw std::logic_error("invalid arithmetic opcode");
    }
}

// 单次执行的分发上下文：在字节码解释循环、慢路径辅助方法以及 JIT/AOT 回调之间共享当前帧与寄存器基址。
struct Vm::Dispatch : NativeContext
{
    using Continuation = Frame::Continuation;
    FrameStack& Frames;
    std::vector<VmValue>& Values;
    std::vector<VmValue>& CallArguments;
    Frame* Current;
    const FunctionRuntime* Context;
    const Instruction* ResumeIp;
    const Instruction* Fetched;

    std::uint32_t SitePc() const
    {
        return (Fetched && Context && Context->Code) ? static_cast<std::uint32_t>(Fetched - Context->Code) : UINT32_MAX;
    }

    VmValue* R;
#if FEATHER_ENABLE_AOT
    const FeatherRuntimeAbi* Abi = FeatherGetRuntimeAbi();
#endif
#if FEATHER_ENABLE_CODEGEN
    bool NativeTail = false;
#endif

    FEATHER_FORCEINLINE void SyncFrame();
    std::optional<SourceLocation> InstructionLocation() const;
    void PublishFaultPc();
    void ReportError(VmValue Error, DebugErrorOrigin Origin);
    [[noreturn]] void Raise(VmValue Error, DebugErrorOrigin Origin = DebugErrorOrigin::Operation);

    [[noreturn]] void Raise(const Value& Error, DebugErrorOrigin Origin = DebugErrorOrigin::Operation)
    {
        Raise(Machine.ImportValue(Error), Origin);
    }

    VmValue Checked(VmValue V)
    {
        if (V.IsRaised()) [[unlikely]]
            Raise(V);
        return V;
    }

    void Store(unsigned Dst, const Value& V)
    {
        Store(Dst, Machine.ImportValue(V));
    }

    void Store(unsigned Dst, VmValue V)
    {
        if (V.IsRaised())
            Raise(V);
        R[Dst] = V;
    }

    void Complete(Continuation Action, unsigned Dst, VmValue Result);

#if FEATHER_ENABLE_INTERPRETER
    template <Op Operation> bool FastIndex(const Instruction& I, VmValue* Registers)
    {
        const auto& Receiver = Registers[I.BC.B];
        const auto& Key = Registers[I.BC.C];
        if (!Receiver.IsScriptObject())
            return false;
        auto& Object = *Receiver.AsScriptObject();
        if constexpr (Operation != Op::GetIndexOffset)
        {
            if (Key.IsString() && Object.IsDictionary())
            {
                if constexpr (Operation == Op::SetIndex)
                {
                    const auto Value = Checked(Registers[I.A]);
                    if (Object.Members()->Fixed(Key.AsString()))
                        return false;
                    Object.WriteBarrier(Value);
                    Object.SetDictionaryField(ScriptObject::LookupKey(Key), Value);
                }
                else
                {
                    auto* Slot = Object.Members()->FindString(*Key.StringBox());
                    if (!Slot)
                        Raise(Value::Error("member does not exist"));
                    Registers[I.A] = Checked(*Slot);
                }
                return true;
            }
        }
        if (!Key.IsNumber() || !Object.IsArray())
            return false;
        double Number = Key.AsNumber();
        if constexpr (Operation == Op::GetIndexOffset)
            Number += std::bit_cast<std::int8_t>(I.Flags);
        auto Index = Object.GetArrayIndex(Number);
        if (!Index)
            return false;
        if constexpr (Operation == Op::SetIndex)
        {
            Checked(Object.SetArrayValue(*Index, Registers[I.A]));
        }
        else
            Registers[I.A] = Checked(Object.Elements().Get(*Index));
        return true;
    }

    bool TryArrayAdd(const Instruction& I)
    {
        if (!ScriptObject::ArrayMethod::TryPreparedAdd(Machine, R + I.BC.B, I.BC.C))
            return false;
        FrameStack::Clear(Values, Current->LocalsBase + I.BC.B, Current->Extent());
        if (!(I.Flags & Instruction::Discard))
            R[I.A] = VmValue::FromBool(true);
        return true;
    }

    bool TryConcat(const Instruction& I, VmValue Left, VmValue Right)
    {
        if (!Left.IsString() || !Right.IsString())
            return false;
        R[I.A] = Machine.ConcatStrings<true>(Left.StringBox(), Right.StringBox());
        return true;
    }
#endif

    ScriptObject* NewInstance(const FunctionRuntime& Fn, unsigned Pc, std::optional<uint32_t> ClassIndex = {})
    {
        if (Fn.Allocations.size() <= Pc)
            Fn.Allocations.resize(std::max<std::size_t>(Fn.Body->InstructionCount(), std::size_t(Pc) + 1));
        auto& Site = Fn.Allocations[Pc];
        if (Site)
            return Machine.AllocateInstance(*Site);
        auto Owner = Fn.Function->GetOwner();
        if (!ClassIndex && !Fn.Code)
            throw std::runtime_error("missing class index in stripped module");
        auto Index = ClassIndex.value_or(Fn.Code[Pc].Bx);
        while (!Owner->Classes[Index].ImportAlias.empty())
        {
            const auto Link = Owner->LinkedTypes.find(Owner->Classes[Index].Name);
            if (Link == Owner->LinkedTypes.end())
                throw std::runtime_error("unresolved imported class");
            Index = Link->second.second;
            Owner = Link->second.first.lock();
            if (!Owner)
                throw std::runtime_error("unloaded imported class");
        }
        auto* Object = Machine.CreateInstance(Owner, Index);
        Site = Object->Shape->Class;
#if FEATHER_ENABLE_CODEGEN
        if (!Fn.FastAllocations.empty() && Site && Site->ArrayDefaults.empty() && Site->Shape)
        {
            const auto AllocBytes = (Site->Shape->AllocationBytes + 7u) & ~std::size_t(7);
            if (AllocBytes <= Vm::NurseryBlock::MaxObjectBytes)
                Fn.FastAllocations[Pc] = {Site->Type, Site->Shape.get(), Site->Defaults.data(),
                                          static_cast<uint32_t>(Site->Defaults.size() * sizeof(VmValue)),
                                          static_cast<uint32_t>(AllocBytes)};
        }
#endif
        return Object;
    }

#if FEATHER_ENABLE_INTERPRETER
    VmValue* ResolveGlobal(unsigned Name);

    void CheckCall(const FunctionRuntime& Callee, size_t First, size_t Count, const ClosureObject* Closure = nullptr)
    {
        if (Callee.CheckParameters)
        {
            auto Error = CheckArguments(Machine, Callee, std::span(Values).subspan(First, Count),
                                        Closure ? Closure->Environment : nullptr);
            if (Error.IsError())
                Raise(Error);
        }
    }

    void PrepareCallSlow(Frame& Next, std::size_t Count, const VmValue* SetterInput, const ClosureObject* Closure,
                         bool Restoring);
    FEATHER_FORCEINLINE void Enter(const FunctionRuntime& Callee, std::size_t Base, std::size_t First,
                                   std::size_t Count, Continuation Action, unsigned Dst,
                                   const VmValue* SetterInput = nullptr, const ClosureObject* Closure = nullptr,
                                   bool ArgumentsProven = false, bool Restoring = false);
    FEATHER_FORCEINLINE bool EnterScript(const Instruction& I, const FunctionRuntime& Callee, ScriptCallWindow Window,
                                         bool Observed);
#endif

    VmValue BorrowLocal(const Instruction& I)
    {
        auto* Contract = Machine.BindType(*Context->Function->GetOwner(), I.BC.C, FrameTypeEnvironment(*Current, R));
        auto& Extras = Current->EnsureExtras();
        for (auto& Entry : Extras.Borrows)
            if (Entry.Slot == I.BC.B && Entry.Contract == Contract)
                return Entry.Reference;
        if (!Extras.ReferenceLifetime)
        {
            Extras.ReferenceLifetime = std::make_shared<bool>(true);
            Current->Flags |= Frame::HasLifetime;
        }
        auto Ref = Machine.ImportValue(Value::FromObject(std::make_shared<LocalReference>(
            Extras.ReferenceLifetime, Machine, Values, Current->LocalsBase + I.BC.B, Contract)));
        Extras.Borrows.push_back({I.BC.B, Contract, Ref});
        return Ref;
    }

#if FEATHER_ENABLE_INTERPRETER
    FEATHER_FORCEINLINE VmValue CallTarget(const Instruction& I, ScriptCallWindow Window);
#endif
    uint64_t LookupVirtualTarget(const FunctionRuntime& Fn, unsigned Pc, ScriptObject& Object,
                                 std::optional<uint16_t> MethodRefOverride = {});
#if FEATHER_ENABLE_INTERPRETER
    VmValue ReturnValue(const Instruction& I);
#endif
    VmValue ReturnNativeValue(VmValue Result);
    FEATHER_FORCEINLINE Frame& Leave(VmValue Result);
#if FEATHER_ENABLE_CODEGEN
    bool HasNative(const FunctionRuntime& Function) const;
    FEATHER_FORCEINLINE uint32_t RunNative(FeatherNativeActivation&, uint32_t Pc);
#if FEATHER_ENABLE_INTERPRETER
    FEATHER_FORCEINLINE VmValue* FrameCall(const FunctionRuntime& Callee, ScriptCallWindow Window, uint32_t Budget);
#endif
#endif
#if FEATHER_ENABLE_INTERPRETER
    void MemberCall(VmValue Target, std::initializer_list<VmValue> Args, Continuation Action, unsigned Dst,
                    VmValue Setter = {});
    void MemberSlow(const Instruction& I);
    void ReadStringByte(const Instruction& I);
    void CallBuiltin(const Instruction& I);
    void CallSlow(const Instruction& I, std::size_t Base, std::size_t First, std::size_t Count, Continuation Action,
                  VmValue Callable);
    void Rare(const Instruction& I);

    template <Op Operation>
    FEATHER_FORCEINLINE void Arithmetic(const Instruction& I, VmValue* Registers, const VmValue* Constants)
    {
        constexpr bool Immediate = Operation == Op::AddConst || Operation == Op::SubConst || Operation == Op::MulConst;
        const auto& Left = Registers[I.BC.B];
        const auto& Right = Immediate ? Constants[I.BC.C] : Registers[I.BC.C];
        if (Left.IsNumber() && Right.IsNumber())
            Registers[I.A] = VmValue::FromNumber(ArithmeticResult(Operation, Left.AsNumber(), Right.AsNumber()));
        else
            ArithmeticSlow(I, Left, Right);
    }

    void ArithmeticSlow(const Instruction& I, VmValue Left, VmValue Right);
    template <bool Inclusive> bool LessSlow(VmValue Left, VmValue Right);

    template <bool Inclusive = false> FEATHER_FORCEINLINE bool Less(VmValue Left, VmValue Right)
    {
        if (Left.IsNumber() && Right.IsNumber())
            return Inclusive ? Left.AsNumber() <= Right.AsNumber() : Left.AsNumber() < Right.AsNumber();
        return LessSlow<Inclusive>(Left, Right);
    }
#endif

    void ReturnSlow(Frame& Finished, VmValue Result);
    Value FinishRun(Frame& Finished, VmValue Result, bool OuterRun);
#if FEATHER_ENABLE_INTERPRETER
    void Observe(bool UnlimitedBudget);
#if FEATHER_HAS_MUSTTAIL
    struct TailOps;
    Value TailResult;
    bool TailOuterRun = false;
    Value RunTailCall(bool OuterRun);
#endif
    template <bool SingleStep = false, bool UseNative = false>
    Value Run(bool OuterRun, FeatherStepResult* Step = nullptr);
#else
    Value RunNativeLoop(bool OuterRun);
#endif
};

void Vm::Dispatch::SyncFrame()
{
    Current = &Frames.back();
    Context = Current->Runtime;
    ResumeIp = Current->SavedIp;
    R = Values.data() + Current->LocalsBase;
}

std::optional<SourceLocation> Vm::Dispatch::InstructionLocation() const
{
    // A failed frame push can already have relocated the caller. Its body
    // and module instance still belong to the VM.
    auto Source = LocationAt(*Context->Body, SitePc());
    if (Source)
        Source->ModuleId = Context->Instance ? Context->Instance->Id : std::string{};
    return Source;
}

void Vm::Dispatch::PublishFaultPc()
{
    if (!Frames.empty() && &Frames.back() == Current)
        Frames.back().SavedIp = Fetched ? Fetched + 1 : nullptr;
}

void Vm::Dispatch::ReportError(VmValue Error, DebugErrorOrigin Origin)
{
    Current->SavedIp = Fetched ? Fetched + 1 : nullptr;
    if (auto* Object = dynamic_cast<ErrorObject*>(Error.AsNativeObject()))
    {
        auto Found = Machine.ErrorLocations.find(Object);
        if (Found == Machine.ErrorLocations.end() || Found->second.Lifetime.expired())
        {
            if (auto Source = InstructionLocation())
            {
                Machine.ErrorLocations.insert_or_assign(Object, ErrorOrigin{Error.NativeBox()->Object, *Source});
            }
        }
    }
#if FEATHER_ENABLE_DEBUGGER
    Machine.ReachDebugError(Execution, Machine.ExportValue(Error), Origin, SitePc());
#endif
}

FEATHER_NOINLINE void Vm::Dispatch::Raise(VmValue Error, DebugErrorOrigin Origin)
{
    ReportError(Error, Origin);
    throw ScriptFault{Error};
}

void Vm::Dispatch::Complete(Continuation Action, unsigned Dst, VmValue Result)
{
    if (Action == Continuation::Discard)
        return;
    if (Action == Continuation::MethodField)
    {
        R[Dst] = {};
        R[Dst + 1] = Result;
    }
    else
        R[Dst] = Result;
}

#if FEATHER_ENABLE_INTERPRETER
void Vm::Dispatch::Enter(const FunctionRuntime& Callee, std::size_t Base, std::size_t First, std::size_t Count,
                         Continuation Action, unsigned Dst, const VmValue* SetterInput, const ClosureObject* Closure,
                         bool ArgumentsProven, bool Restoring)
{
    if (!ArgumentsProven)
        CheckCall(Callee, First, Count, Closure);
    Current->SavedIp = Fetched ? Fetched + 1 : nullptr;

    auto& Next = Frames.Enter();
    Next.Runtime = &Callee;
    Next.SavedIp = Callee.Code ? Callee.Code + 1 : nullptr;
    Next.LocalsBase = static_cast<std::uint32_t>(First);
    Next.HeaderSlots = static_cast<std::uint8_t>(First - Base);
    Next.Flags = static_cast<std::uint8_t>(Action);
    if (Closure && Closure->Environment)
    {
        Next.Flags |= Frame::HasTypeEnvironment;
        Next.EnsureExtras().Environment = Closure->Environment;
    }
    Next.ResultRegister = static_cast<std::uint16_t>(Dst);
    const auto End = Next.Extent();
    if (Count == Callee.SimpleArity && !SetterInput && End <= Values.size())
    {
        FrameStack::Clear(Values, First + Count, First + Callee.EntryClearEnd);
    }
    else
    {
        PrepareCallSlow(Next, Count, SetterInput, Closure, Restoring);
    }
    Current = &Next;
    Context = &Callee;
    ResumeIp = Callee.Code;
    R = Values.data() + First;
}

FEATHER_NOINLINE void Vm::Dispatch::PrepareCallSlow(Frame& Next, std::size_t Count, const VmValue* SetterInput,
                                                    const ClosureObject* Closure, bool Restoring)
{
    const auto& Callee = *Next.Runtime;
    if (!Callee.Rooted && Callee.Instance && !Machine.ModuleByProgram.contains(Callee.Function->GetOwner().get()))
        throw std::invalid_argument("function belongs to another VM module");
    if (SetterInput)
        Next.EnsureExtras().SetterInput = *SetterInput;
    if (Callee.WritesParameters || Count != Callee.Body->ParameterCount)
        Next.SaveArguments(std::span(Values).subspan(Next.LocalsBase, Count));
    PrepareRegisters(Machine, Next, Values, Count, Closure, Restoring);
}

void Vm::Dispatch::MemberCall(VmValue Target, std::initializer_list<VmValue> Args, Continuation Action, unsigned Dst,
                              VmValue Setter)
{
    auto Base = Current->Extent();
    if (Values.size() < Base + Args.size())
        Values.resize(Base + Args.size());
    std::copy(Args.begin(), Args.end(), Values.begin() + Base);
    Enter(*Target.NativeBox()->Script, Base, Base, Args.size(), Action, Dst,
          Action == Continuation::IndexSetter ? &Setter : nullptr);
}
#endif

// Imported aliases can change identity on a later binding. Only a local
// declaration and a locally named inheritance edge give a stable shape proof.
static bool StableLocalClass(const Module& Owner, const std::string& Expected, const ScriptObject& Object)
{
    if (Object.GetClassModule() != &Owner)
        return false;
    const auto& Actual = Owner.Classes[Object.GetClassIndex()];
    if (Actual.Name != Expected && std::ranges::find(Actual.Supertypes, Expected) == Actual.Supertypes.end())
        return false;
    return std::ranges::any_of(Owner.Classes,
                               [&](const auto& C) { return C.Name == Expected && C.ImportAlias.empty(); });
}

#if FEATHER_ENABLE_INTERPRETER
FEATHER_NOINLINE VmValue* Vm::Dispatch::ResolveGlobal(unsigned Name)
{
    auto& Cache = Context->GlobalCache;
    if (Cache.empty())
        Cache.resize(Context->Body->InstructionCount());
    auto It = Context->Globals->find(Context->Function->GetOwner()->Constants[Name].Text);
    if (It == Context->Globals->end())
        Raise(Value::Error("undefined global"));
    return Cache[SitePc()] = &It->second;
}

FEATHER_NOINLINE void Vm::Dispatch::Rare(const Instruction& I)
{
    Current->SavedIp = Fetched + 1;
    auto Environment = [&]
    {
        return FrameTypeEnvironment(*Current, R);
    };
    const auto Instruction = I.Code;
    switch (Instruction)
    {
    case Op::LocalRef:
        R[I.A] = BorrowLocal(I);
        break;
    case Op::ReadRef:
    case Op::WriteRef:
    {
        auto* Slot = LocalReference::Resolve(Checked(R[I.BC.B]));
        if (!Slot)
            throw std::runtime_error("byref requires a live local variable");
        if (Instruction == Op::ReadRef)
            R[I.A] = Checked(Slot->Load(Machine));
        else
            Checked(Slot->Store(Machine, Checked(R[I.A])));
        break;
    }
    case Op::GetGlobal:
        R[I.A] = Checked(*ResolveGlobal(I.Bx));
        break;
    case Op::PublishDef:
    {
        const auto& Owner = *Context->Function->GetOwner();
        const auto& Name = Owner.Constants[I.Bx].Text;
        (*Context->Globals)[Name] = Context->Constants[Owner.Bindings.at(Name).Target];
        break;
    }
    case Op::BindImport:
    case Op::SetGlobal:
    {
        auto Id = I.Bx;
        const auto& Name = Context->Function->GetOwner()->Constants[Id].Text;
        const auto& Value = Checked(R[I.A]);
        if (Instruction == Op::BindImport)
            Machine.BindImport(*Context->Function->GetOwner(), Name, Value);
        auto& Cache = Context->GlobalCache;
        if (Cache.empty())
            Cache.resize(Context->Body->InstructionCount());
        auto& Cell = Cache[SitePc()];
        if (!Cell)
            Cell = &(*Context->Globals)[Name];
        *Cell = Value;
        break;
    }
    case Op::Negate:
    case Op::ToByte:
    {
        const auto& Input = Checked(R[I.BC.B]);
        if (!Input.IsNumeric())
            Raise(Value::Error(Instruction == Op::Negate ? "invalid operand" : "byte requires a numeric value"),
                  DebugErrorOrigin::Operation);
        if (Instruction == Op::Negate)
            R[I.A] = VmValue::FromNumber(-Input.NumericValue());
        else
            try
            {
                R[I.A] = Machine.ImportValue(Value::Byte(Input.NumericValue()));
            }
            catch (const std::invalid_argument& E)
            {
                Raise(Value::Error(E.what()), DebugErrorOrigin::Operation);
            }
        break;
    }
    case Op::MakeError:
    {
        const auto& Message = Checked(R[I.BC.B]);
        if (!Message.IsString())
            Store(I.A, Value::Error("Error expects a string"));
        else
            R[I.A] =
                Machine.ImportValue(Value::FromObject(std::make_shared<ErrorObject>(std::string(Message.AsString()))));
        break;
    }
    case Op::Throw:
    {
        auto Error = R[I.A];
        if (!Error.IsNativeObject() || Error.AsNativeObject()->GetObjectType() != ObjectType::Error)
            Error = Machine.ImportValue(Value::Error("throw requires Error"));
        Error = VmValue::FromRaised(Error.NativeBox());
        Raise(Error, DebugErrorOrigin::Operation);
        break;
    }
    case Op::CallForeign:
    {
#ifdef FEATHER_ENABLE_FFI
        auto& Site = Context->ForeignSites[I.BC.B];
        Site.Depth = &Machine.ActiveNativeCalls;
        ActiveRunGuard Guard(Machine.ActiveNativeCalls);
        auto Result = Foreign::Invoke(Machine, Site, std::string(Context->Constants[I.BC.B].AsString()),
                                      {R + I.A + 1, I.BC.C}, I.Flags != 0, R[I.A]);
        Checked(Result);
        break;
#else
        throw std::runtime_error("FFI is disabled in this build");
#endif
    }
    case Op::MakeCallback:
    {
#ifdef FEATHER_ENABLE_FFI
        const auto& Expected = Context->Constants[I.Bx].AsString();
        Store(I.A, Foreign::CallbackAddress(Machine, Machine.ExportValue(Checked(R[I.A])), Expected));
        break;
#else
        throw std::runtime_error("FFI is disabled");
#endif
    }
    case Op::BindFactory:
    case Op::IsType:
    case Op::CheckType:
    case Op::Cast:
    case Op::NewArray:
    case Op::NewTypedInstance:
    {
        const auto& Owner = *Context->Function->GetOwner();
        auto* Type = Machine.BindType(Owner, static_cast<TypeId>(I.Bx), Environment());
        if (Instruction == Op::NewTypedInstance || Instruction == Op::NewArray)
        {
            try
            {
                R[I.A] = VmValue::FromScript(Machine.AllocateTyped(Instruction, Context->TypeGuards[I.Bx], false));
            }
            catch (const std::invalid_argument& E)
            {
                Raise(Value::Error(E.what()), DebugErrorOrigin::Operation);
            }
        }
        else
        {
            auto Input = Machine.ExportValue(Checked(R[I.A]));
            if (Instruction == Op::BindFactory)
            {
                Store(I.A, BindFactory(Machine, Input, *Type));
            }
            else if (Instruction == Op::IsType)
            {
                R[I.A] = VmValue::FromBool(Input.GetType() == ValueType::Null ? Type->Name == "null"
                                                                              : Machine.Accepts(*Type, Input));
            }
            else if (Instruction == Op::Cast && !Machine.Accepts(*Type, Input))
            {
                if (Type->Kind == TypeKind::Primitive)
                {
                    if (Type->Name == "string")
                    {
                        switch (Input.GetType())
                        {
                        case ValueType::Null:
                            Store(I.A, Value::String(""));
                            break;
                        case ValueType::Bool:
                            Store(I.A, Value::String(Input.AsBool() ? "true" : "false"));
                            break;
                        case ValueType::Byte:
                            Store(I.A, Value::String(std::to_string(Input.AsByte())));
                            break;
                        case ValueType::Number:
                        {
                            double Num = Input.AsNumber();
                            if (std::isnan(Num))
                                Store(I.A, Value::String("NaN"));
                            else if (std::isinf(Num))
                                Store(I.A, Value::String(Num < 0 ? "-Infinity" : "Infinity"));
                            else
                            {
                                if (Num == 0.0)
                                    Num = 0.0;
                                char Buf[64];
                                auto [Ptr, Ec] = std::to_chars(Buf, Buf + sizeof Buf, Num);
                                if (Ec != std::errc{})
                                    Raise(Value::Error("cannot cast number to string"), DebugErrorOrigin::Operation);
                                Store(I.A, Value::String(std::string(Buf, Ptr)));
                            }
                            break;
                        }
                        default:
                            Raise(Value::Error("expected string"), DebugErrorOrigin::Operation);
                        }
                    }
                    else if (Type->Name == "number")
                    {
                        if (Input.GetType() == ValueType::Byte)
                            Store(I.A, Value::Number(static_cast<double>(Input.AsByte())));
                        else if (Input.GetType() == ValueType::String)
                        {
                            if (auto Parsed = TextConversions::ParseDecimal(Input.AsString()))
                                Store(I.A, *Parsed);
                            else
                                Raise(Value::Error("expected number"), DebugErrorOrigin::Operation);
                        }
                        else
                            Raise(Value::Error("expected number"), DebugErrorOrigin::Operation);
                    }
                    else if (Type->Name == "byte")
                    {
                        if (Input.GetType() == ValueType::Number)
                        {
                            try
                            {
                                Store(I.A, Value::Byte(Input.AsNumber()));
                            }
                            catch (const std::invalid_argument& E)
                            {
                                Raise(Value::Error(E.what()), DebugErrorOrigin::Operation);
                            }
                        }
                        else if (Input.GetType() == ValueType::String)
                        {
                            if (auto Parsed = TextConversions::ParseInteger(Input.AsString(), true, 10))
                                Store(I.A, *Parsed);
                            else
                                Raise(Value::Error("expected byte"), DebugErrorOrigin::Operation);
                        }
                        else
                            Raise(Value::Error("expected byte"), DebugErrorOrigin::Operation);
                    }
                    else if (Type->Name == "bool")
                    {
                        switch (Input.GetType())
                        {
                        case ValueType::Null:
                            Store(I.A, Value::Bool(false));
                            break;
                        case ValueType::Number:
                            Store(I.A, Value::Bool(Input.AsNumber() != 0.0 && !std::isnan(Input.AsNumber())));
                            break;
                        case ValueType::Byte:
                            Store(I.A, Value::Bool(Input.AsByte() != 0));
                            break;
                        case ValueType::String:
                        {
                            const auto& S = Input.AsString();
                            Store(I.A, Value::Bool(!S.empty() && S != "false"));
                            break;
                        }
                        case ValueType::Object:
                            Store(I.A, Value::Bool(true));
                            break;
                        default:
                            Store(I.A, Value::Bool(false));
                            break;
                        }
                    }
                    else
                    {
                        Raise(Value::Error("expected " + Type->Text()), DebugErrorOrigin::Operation);
                    }
                }
                else
                {
                    Raise(Value::Error("expected " + Type->Text()), DebugErrorOrigin::Operation);
                }
            }
            else
            {
                if (Instruction != Op::Cast && !Machine.Accepts(*Type, Input))
                    Raise(Value::Error("expected " + Type->Text()), DebugErrorOrigin::Operation);
            }
        }
        break;
    }
    case Op::NewInstance:
        R[I.A] = VmValue::FromScript(NewInstance(*Context, SitePc()));
        break;
    case Op::ForeignFunction:
    {
        const auto& Type = Context->Function->GetOwner()->Classes[I.BC.B];
        auto It = Context->Function->GetOwner()->LinkedTypes.find(Type.Name);
        auto Owner = It == Context->Function->GetOwner()->LinkedTypes.end() ? nullptr : It->second.first.lock();
        auto Module = Owner ? Machine.ModuleByProgram.find(Owner.get()) : Machine.ModuleByProgram.end();
        auto Id = I.BC.C;
        if (Module == Machine.ModuleByProgram.end() || Id >= Module->second->ConstantValues.size() ||
            Owner->Constants[Id].Type != Constant::Kind::Function)
            Store(I.A, Value::Error("unresolved imported method"));
        else if (Current->Flags & Frame::HasTypeEnvironment)
            Store(I.A, BindFactory(Machine, Machine.ExportValue(Module->second->ConstantValues[Id]),
                                   *Current->Cold->Environment));
        else
            Store(I.A, Module->second->ConstantValues[Id]);
        break;
    }
    case Op::EnumValue:
    case Op::ClassValue:
    {
        auto Owner = Context->Function->GetOwner();
        auto Id = I.Bx;
        bool Enum = Instruction == Op::EnumValue;
        const auto& Name = Enum ? Owner->Enums[Id].Name : Owner->Classes[Id].Name;
        auto& Type = *Machine.BuiltinVmModule.AsNativeObject()->GetNativeObjectType();
        Value Object = Enum ? Machine.CreateEnumNamespace(Owner, Id)
                            : Value::FromObject(std::make_shared<ScriptClassValue>(Type, Owner, Id));
        auto Dot = Name.rfind('.');
        if (Dot != Name.npos)
        {
            auto Parent = Context->Globals->find(Name.substr(0, Dot));
            if (Parent == Context->Globals->end() || !Parent->second.IsNativeObject() ||
                !dynamic_cast<ScriptClassValue*>(Parent->second.AsNativeObject()))
                throw std::runtime_error("missing enclosing class for " + Name);
            Parent->second.AsNativeObject()->SetGcVisibleMember(Name.substr(Dot + 1), Object);
        }
        Store(I.A, Object);
        break;
    }
    case Op::MakeClosure:
    {
        auto Target = Context->Constants[I.BC.B].NativeBox();
        auto Function = std::static_pointer_cast<FunctionObject>(Target->Object);
        auto Captures = std::span(R + I.BC.C, Function->GetBody().CaptureCount);
        R[I.A] = Machine.MakeClosure(std::move(Function), Captures);
        break;
    }
    case Op::MethodRef:
        Store(I.A, Value::FromObject(std::make_shared<MethodReference>(Machine.ExportValue(Context->Constants[I.Bx]))));
        break;
    case Op::NewObject:
        R[I.A] = VmValue::FromScript(Machine.CreateScriptObject());
        break;
    default:
        throw std::logic_error("invalid cold opcode");
    }
}

FEATHER_NOINLINE void Vm::Dispatch::CallSlow(const Instruction& I, std::size_t Base, std::size_t First,
                                             std::size_t Count, Continuation Action, VmValue Callable)
{
    Current->SavedIp = Fetched + 1;
    if (Callable.IsNativeObject())
    {
        // A closure already has both a script entry and a capture snapshot.
        // Only forwarding callables need a separately assembled argument list.
        if (auto* Closure = ClosureObject::FromObject(Callable.AsNativeObject()))
        {
            Enter(Closure->Function->Runtime, Base, First, Count, Action, I.A, nullptr, Closure);
            return;
        }
        if (const auto* Fast = Callable.NativeBox()->FastNative;
            Fast && (I.Code != Op::CallScalar || I.BC.B == Fast->Signature))
        {
            VmValue Result;
            ActiveRunGuard Guard(Machine.ActiveNativeCalls);
            if (Fast->TryInvoke(Fast->Entry, Values.data() + First, Count, Result))
            {
                FrameStack::Clear(Values, Base, Current->Extent());
                Complete(Action, I.A, Result);
                return;
            }
        }
        if (const auto Raw = Callable.NativeBox()->GetRawNative(); Raw && I.Code != Op::CallScalar)
        {
            VmValue Result;
            ActiveRunGuard Guard(Machine.ActiveNativeCalls);
            if (Raw(Machine, Values.data() + First, Count, Result))
            {
                FrameStack::Clear(Values, Base, Current->Extent());
                Complete(Action, I.A, Result);
                return;
            }
        }
        if (auto* Method = dynamic_cast<ScriptObject::ArrayMethod::Prepared*>(Callable.AsNativeObject()))
        {
            ActiveRunGuard Guard(Machine.ActiveNativeCalls);
            auto Result = Method->CallWindow(std::span<const VmValue>(Values).subspan(First, Count));
            if (Result.IsError())
                Raise(Result, DebugErrorOrigin::FunctionReturn);
            FrameStack::Clear(Values, Base, Current->Extent());
            Complete(Action, I.A, Machine.ImportValue(Result));
            return;
        }
    }
    const TypeDescriptor* Environment = nullptr;
    VmValue Target = Callable;
    CallArguments.assign(Values.begin() + First, Values.begin() + First + Count);
    for (unsigned Depth = 0;; ++Depth)
    {
        if (Depth == 64)
            Raise(Value::Error("Invoke forwarding limit exceeded"), DebugErrorOrigin::Operation);
        if (Target.IsScriptObject())
        {
            auto* Method = Machine.FindScriptMethod(*Target.AsScriptObject(), "meta:call");
            if (Method)
            {
                CallArguments.insert(CallArguments.begin(), Target);
                Target = *Method;
            }
        }
        if (!Target.IsNativeObject() || !Target.AsNativeObject()->IsCallable())
            Raise(Value::Error("value is not callable"), DebugErrorOrigin::Operation);
        auto* Native = Target.AsNativeObject();
        if (auto* Factory = dynamic_cast<GenericFactory*>(Native))
        {
            Environment = &Factory->Environment();
            Target = Machine.ImportValue(Factory->Target());
            continue;
        }
        if (auto* Bound = dynamic_cast<BoundFunction*>(Native))
        {
            Target = Bound->Expand(Machine, CallArguments);
            continue;
        }
        if (dynamic_cast<InvokeFunction*>(Native))
        {
            if (CallArguments.size() != 2 || !CallArguments[1].IsScriptObject() ||
                !CallArguments[1].AsScriptObject()->IsArray())
                Raise(Value::Error("Invoke expects a callable and an array"), DebugErrorOrigin::FunctionReturn);
            Target = CallArguments[0];
            const auto& Elements = CallArguments[1].AsScriptObject()->Elements();
            CallArguments.resize(Elements.Size);
            for (size_t J = 0; J < Elements.Size; ++J)
                CallArguments[J] = Elements.Get(J);
            continue;
        }
        auto* Closure = ClosureObject::FromObject(Native);
        if (Closure || Native->HasFlag(Object::Flag::ScriptFunction))
        {
            const auto End = Base + CallArguments.size();
            if (Values.size() < End)
                Values.resize(End);
            std::copy(CallArguments.begin(), CallArguments.end(), Values.begin() + Base);
            const auto& Callee = Closure ? Closure->Function->Runtime : *Target.NativeBox()->Script;
            Enter(Callee, Base, Base, CallArguments.size(), Action, I.A, nullptr, Closure);
            if (Environment)
            {
                Current->Flags |= Frame::HasTypeEnvironment;
                Current->EnsureExtras().Environment = Environment;
            }
        }
        else
        {
            Value Result;
            if (Environment)
            {
                std::vector<Value> Arguments;
                Arguments.reserve(CallArguments.size());
                for (auto Arg : CallArguments)
                    Arguments.push_back(Machine.ExportValue(Arg));
                Result = Machine.CallFactory(Machine.ExportValue(Target), std::move(Arguments), *Environment);
            }
            else
            {
                InlineValueBuffer<8> Arguments(CallArguments.size());
                for (auto Arg : CallArguments)
                    Arguments.Push(Machine.ExportValue(Arg));
                Result = Machine.CallNative(*Native, Arguments.Span());
            }
            if (Result.IsError())
                Raise(Result, DebugErrorOrigin::FunctionReturn);
            FrameStack::Clear(Values, Base, Current->Extent());
            R = Values.data() + Current->LocalsBase;
            Complete(Action, I.A, Machine.ImportValue(Result));
        }
        CallArguments.clear();
        break;
    }
}

FEATHER_NOINLINE void Vm::Dispatch::ReadStringByte(const Instruction& I)
{
    auto Result = StringMembers::ByteAt(R[I.BC.B].AsString(), R[I.BC.C].NumericValue());
    if (auto* Error = std::get_if<const char*>(&Result))
        Raise(Value::Error(*Error), DebugErrorOrigin::FunctionReturn);
    R[I.A] = VmValue::FromByte(std::get<uint8_t>(Result));
}

FEATHER_NOINLINE void Vm::Dispatch::CallBuiltin(const Instruction& I)
{
    Current->SavedIp = Fetched + 1;
    bool String = I.Code == Op::CallStringMethod;
    auto Self = String ? R[I.BC.B] : Checked(R[I.BC.B]);
    if (!String && !(Self.IsNativeObject() && Self.NativeBox()->Memory == VmNativeBox::MemoryKind::Buffer))
        Raise(Value::Error("value has no members"), DebugErrorOrigin::Operation);
    const auto* Method = String ? &StringMembers::Methods[I.BC.C] : nullptr;
    if (Method && Method->IsQuery())
    {
        auto Needle = Checked(R[I.BC.B + 1]);
        auto Start = I.Flags == 2 ? Checked(R[I.BC.B + 2]).Bits : UINT64_MAX;
        auto Bits = StringMembers::QueryBits(I.BC.C, Self.Bits, Needle.Bits, Start);
        if (Bits != UINT64_MAX)
        {
            R[I.A] = VmValue{Bits};
            return;
        }
        // Use Invoke below for the same diagnostics as a bound method.
    }
    if (Method && Method->Action == StringMembers::Op::Substring)
    {
        auto First = Checked(R[I.BC.B + 1]);
        auto Count = I.Flags == 2 ? Checked(R[I.BC.B + 2]) : VmValue{};
        if (!First.IsNumber() || (I.Flags == 2 && !Count.IsNumber()))
            Raise(Value::Error("string.Substring expects a number argument"), DebugErrorOrigin::FunctionReturn);
        auto Result = StringMembers::Substring(Self.AsString(), First.AsNumber(),
                                               I.Flags == 2 ? std::optional(Count.AsNumber()) : std::nullopt);
        if (auto* Error = std::get_if<const char*>(&Result))
            Raise(Value::Error(*Error), DebugErrorOrigin::FunctionReturn);
        const auto Slice = std::get<std::string_view>(Result);
        R[I.A] = Slice.size() == Self.StringBox()->Length ? Self : Machine.BoxString(Slice);
        return;
    }
    ActiveRunGuard Guard(Machine.ActiveNativeCalls);
    std::array<Value, 4> Args;
    for (unsigned J = 0; J < I.Flags; ++J)
        Args[J] = Machine.ExportValue(Checked(R[I.BC.B + J + 1]));
    auto Span = std::span<const Value>(Args).first(I.Flags);
    auto Result = String
                      ? StringMembers::Invoke(Machine, Machine.ExportValue(Self), *Method, Span)
                      : BufferMembers::Invoke(*Self.NativeBox()->Buffer->Owner, BufferMembers::Methods[I.BC.C], Span);
    if (Result.IsError())
        Raise(Result, DebugErrorOrigin::FunctionReturn);
    R[I.A] = Machine.ImportValue(Result);
}

FEATHER_NOINLINE void Vm::Dispatch::MemberSlow(const Instruction& I)
{
    const auto Instruction = I.Code;
    const bool Method = Instruction == Op::ResolveMethod;
    const bool Virtual = Method && I.Flags;
    const bool Set = Instruction == Op::SetField || Instruction == Op::SetIndex;
    const bool Named = Instruction != Op::GetIndex && Instruction != Op::GetIndexOffset && Instruction != Op::SetIndex;
    const auto& Receiver = Checked(R[I.BC.B]);
    const auto& Operand = Named ? Context->Constants[I.BC.C] : Checked(R[I.BC.C]);
    VmValue OffsetKey;
    if (Instruction == Op::GetIndexOffset)
    {
        if (!Operand.IsNumeric())
            Raise(Value::Error("invalid operands"));
        OffsetKey = VmValue::FromNumber(Operand.NumericValue() + std::bit_cast<std::int8_t>(I.Flags));
    }
    const auto& Key = Instruction == Op::GetIndexOffset ? OffsetKey : Operand;
    if (Set)
        Checked(R[I.A]);
    const auto Action = Method           ? Continuation::MethodField
                        : Set && I.Flags ? Continuation::Discard
                                         : Continuation::Result;
    auto FieldResult = [&](VmValue Result)
    {
        Checked(Result);
        Complete(Action, I.A, Result);
    };
    if (Receiver.IsString() && !Virtual)
    {
        if (Set)
            Raise(Value::Error("string members are read-only"));
        if (!Key.IsString())
            Raise(Value::Error("string member requires a name"));
        auto Result = StringMembers::Get(Machine, Machine.Lifetime, Machine.ExportValue(Receiver), Key.AsString());
        FieldResult(Machine.ImportValue(Result));
        return;
    }
    if (Receiver.ValueTypeTag() != ValueType::Object)
        Raise(Value::Error(Virtual ? "invalid method receiver" : "value has no members"), DebugErrorOrigin::Operation);
    auto Prepared = [&](VmValue Target)
    {
        Checked(Target);
        VmValue Self = Receiver;
        R[I.A] = Target;
        R[I.A + 1] = Self;
    };
    if (!Receiver.IsScriptObject())
    {
        auto Native = Receiver.AsNativeObject();
        Current->SavedIp = Fetched + 1;
        if (Method)
        {
            auto* Class = Native->GetInstanceClass();
            if (Class)
            {
                auto& Cache = Context->MethodCache;
                if (Cache.empty())
                    Cache.resize(Context->Body->Code.size());
                auto& Entry = Cache[SitePc()];
                if (auto Hit = FindCachedMethod(Entry, Class); !Hit.IsNull())
                {
                    Prepared(Hit);
                    return;
                }
                const std::string MethodName(Key.AsString());
                if (Class->HasMethod(MethodName))
                {
                    auto Target = Machine.ImportValue(Class->FindMethod(MethodName));
                    // Registration is insert-only. A direct method is stable, while an
                    // inherited method could be shadowed by a later registration.
                    if (Class->GetMethods().contains(MethodName))
                    {
                        CacheMethod(Entry, Class, Target);
                    }
                    Prepared(Target);
                    return;
                }
            }
            if (Virtual)
                Raise(Value::Error("invalid method receiver"), DebugErrorOrigin::Operation);
        }
        ActiveRunGuard NativeGuard(Machine.ActiveNativeCalls);
        Value SavedKey = Machine.ExportValue(Key);
        auto* Class = Named ? nullptr : Native->GetInstanceClass();
        const char* Hook = Set ? "meta:index_set" : "meta:index";
        Value Result;
        if (Class && Class->HasMethod(Hook))
        {
            InlineValueBuffer<3> Args(Set ? 3 : 2);
            Args.Push(Machine.ExportValue(Receiver));
            Args.Push(SavedKey);
            if (Set)
                Args.Push(Machine.ExportValue(Checked(R[I.A])));
            Result = Class->FindMethod(Hook).AsNativeObject()->Call(Args.Span());
            if (Set && !Result.IsError())
                Result = Args.Back();
        }
        else
        {
            Result =
                Set ? Native->SetMember(SavedKey, Machine.ExportValue(Checked(R[I.A]))) : Native->GetMember(SavedKey);
        }
        R = Values.data() + Current->LocalsBase;
        FieldResult(Machine.ImportValue(Result));
        return;
    }
    auto& Object = *Receiver.AsScriptObject();
    if (Method && !Virtual && Object.IsArray())
    {
        if (auto MethodInfo = ArrayMembers::Find(Key.AsString()))
        {
            auto& Methods = Context->MethodCache;
            if (Methods.empty())
                Methods.resize(Context->Body->Code.size());
            auto& Cache = Methods[SitePc()];
            auto Target = Machine.ImportValue(
                Value::FromObject(std::make_shared<ScriptObject::ArrayMethod::Prepared>(Machine, *MethodInfo)));
            Target.NativeBox()->PreparedArrayAdd = MethodInfo->Action == ArrayMembers::Operation::Add;
            CacheMethod(Cache, &ArrayMethodReceiver, Target);
            if (I.A + 1u != I.BC.B)
                R[I.A + 1] = Receiver;
            R[I.A] = Target;
            return;
        }
    }
    auto* Owner = Object.GetClassModule();
    Codegen::ShapeSite* Cache = nullptr;
    if (Named && Object.Shape && !Object.IsArray())
    {
        auto& Fields = Context->ShapeCache;
        if (Fields.empty())
            Fields.resize(Context->Body->Code.size());
        Cache = &Fields[SitePc()];
        if (Method && !Virtual && Cache->Shape == Object.Shape)
        {
            FieldResult(
                ReadStorage(reinterpret_cast<const std::byte*>(Object.Slots()) + Cache->Index, Cache->FieldKind));
            return;
        }
    }
    if (Owner && Key.IsString() && !Set)
    {
        const std::string Name(Key.AsString());
        const auto* Target = Method && (Virtual || !Name.starts_with("meta:"))
                                 ? Machine.FindSiteMethod(*Current, SitePc(), Object, Name)
                                 : Machine.FindScriptMethod(Object, Name);
        if (Target)
        {
            if (!Method || (!Virtual && Name.starts_with("meta:")))
                Raise(Value::Error("method requires a method call"), DebugErrorOrigin::Operation);
            Prepared(*Target);
            return;
        }
        if (Owner->Classes[Object.GetClassIndex()].StaticMethods.contains(Name))
            Raise(Value::Error("method requires a method call"), DebugErrorOrigin::Operation);
    }
    if (Virtual)
        Raise(Value::Error("invalid method receiver"), DebugErrorOrigin::Operation);
    ScriptObject::LookupKey Lookup(Key);
    auto Result = Set ? std::optional(Object.SetFieldValue(Lookup, Checked(R[I.A]))) : Object.GetFieldValue(Lookup);
    if (Result && (!Set || !Result->IsRaised()))
    {
        if (Cache && Object.Shape)
        {
            auto Found = Object.Shape->FieldSlots.find(std::string_view(Key.AsString()));
            if (Found != Object.Shape->FieldSlots.end())
            {
                auto Slot = Found->second;
                auto Field = Owner ? Object.Shape->Layout->Locations[Slot]
                                   : FieldLocation{Slot * unsigned(sizeof(VmValue)), StorageKind::Boxed};
                *Cache = {Object.Shape, Field.Offset, UINT8_MAX};
                Cache->FieldKind = Field.Kind;
                if (Owner)
                {
                    const auto* Contract = Object.Shape->Class->Fields[Slot];
                    const auto Type = Contract->Text();
                    Cache->AcceptedTypes = PrimitiveTypeMask(Type);
                    if (Set && !Cache->AcceptedTypes)
                    {
                        if (Machine.Accepts(*Contract, Value{}))
                            Cache->AcceptedTypes = TypeBit(ValueType::Null);
                        if (Result->IsScriptObject() && StableLocalClass(*Owner, Type, *Result->AsScriptObject()))
                            Cache->AcceptedInstance = Result->AsScriptObject()->GetTypeDescriptor();
                    }
                }
            }
        }
        FieldResult(*Result);
        return;
    }
    if (Owner)
    {
        bool Known = false;
        if (Set && Key.IsString())
        {
            const std::string KeyStr(Key.AsString());
            Known = Object.GetFieldValue(Lookup).has_value() ||
                    Owner->Classes[Object.GetClassIndex()].Methods.contains(KeyStr) ||
                    Owner->Classes[Object.GetClassIndex()].StaticMethods.contains(KeyStr);
        }
        if (!Known)
            if (auto* Fn = Machine.FindScriptMethod(Object, Set ? "meta:index_set" : "meta:index"))
            {
                if (Set)
                    MemberCall(*Fn, {Receiver, Key, R[I.A]},
                               I.Flags ? Continuation::Discard : Continuation::IndexSetter, I.A, R[I.A]);
                else
                    MemberCall(*Fn, {Receiver, Key}, Action, I.A);
                return;
            }
    }
    if (Result)
        FieldResult(*Result);
    if (!Owner && !Lookup.ToKey())
        Store(I.A, Value::Error("invalid ScriptObject key"));
    Store(I.A, Value::Error(Object.IsArray() ? "invalid array index or member" : "member does not exist"));
    return;
}

FEATHER_NOINLINE void Vm::Dispatch::ArithmeticSlow(const Instruction& I, VmValue Left, VmValue Right)
{
    Checked(Left);
    Checked(Right);
    if (Left.IsNumeric() && Right.IsNumeric())
        R[I.A] = VmValue::FromNumber(ArithmeticResult(I.Code, Left.NumericValue(), Right.NumericValue()));
    else if (I.Code != Op::Add || !TryConcat(I, Left, Right))
        Raise(Value::Error("invalid operands"));
}

template <bool Inclusive> FEATHER_NOINLINE bool Vm::Dispatch::LessSlow(VmValue Left, VmValue Right)
{
    Checked(Left);
    Checked(Right);
    if (!Left.IsNumeric() || !Right.IsNumeric())
        Raise(Value::Error("invalid operands"));
    return Inclusive ? Left.NumericValue() <= Right.NumericValue() : Left.NumericValue() < Right.NumericValue();
}

FEATHER_NOINLINE void Vm::Dispatch::Observe(bool UnlimitedBudget)
{
    if (Machine.CollectionPending)
    {
        Current->SavedIp = Fetched ? Fetched + 1 : nullptr;
        Machine.CollectGarbageIfSafe();
    }
    if (!UnlimitedBudget)
    {
        if (Machine.InstructionsRemaining == 0)
            throw std::runtime_error("VM instruction budget exceeded");
        --Machine.InstructionsRemaining;
    }
#if FEATHER_ENABLE_DEBUGGER
    if (Machine.DebugController && Machine.DebugCallbackSuppression == 0)
    {
        Current->SavedIp = Fetched ? Fetched + 1 : nullptr;
        Machine.ReachDebugSafePoint(Execution);
    }
#endif
}

#endif

FEATHER_NOINLINE void Vm::Dispatch::ReturnSlow(Frame& Finished, VmValue Result)
{
    auto Flags = Finished.Flags;
    if (Flags & Frame::HasSetterInput)
        Result = Finished.Cold->SetterInput;
    auto Action =
        static_cast<Continuation>(Flags & (Frame::DiscardResult | Frame::HasContinuation | Frame::HasSetterInput));
    ReleaseExtras(Finished, Frames.size() + 1);
    Complete(Action, Finished.ResultRegister, Result);
}

FEATHER_NOINLINE Value Vm::Dispatch::FinishRun(Frame& Finished, VmValue Result, bool OuterRun)
{
    if (Finished.Flags & Frame::SlowReturnMask)
        ReleaseExtras(Finished, 1);
    if (OuterRun)
    {
        Machine.FaultLocation.reset();
        Machine.FaultException = {};
        Machine.FaultObject = nullptr;
#if FEATHER_ENABLE_DEBUGGER
        Machine.NotifyDebugExecutionFinished(false);
#endif
    }
    return Machine.ExportValue(Result);
}

uint64_t Vm::Dispatch::LookupVirtualTarget(const FunctionRuntime& Fn, unsigned Pc, ScriptObject& Object,
                                           std::optional<uint16_t> MethodRefOverride)
{
    uint16_t MethodRefIndex;
    if (MethodRefOverride)
        MethodRefIndex = *MethodRefOverride;
    else
    {
        if (Pc >= Fn.Body->Code.size() || Fn.Code[Pc].Code != Op::CallVirtual)
            return UINT64_MAX;
        MethodRefIndex = Fn.Code[Pc].BC.B;
    }
    const auto& Caller = *Fn.Function->GetOwner();
    auto Slot = Caller.MethodSlots[MethodRefIndex];
    const auto& Ref = Caller.MethodRefs[MethodRefIndex];
    auto* Owner = Object.GetClassModule();
    if (!Owner)
        return UINT64_MAX;
    const auto& Layout = Owner->BoundClasses[Object.GetClassIndex()];
    if (Caller.Classes[Ref.Owner].Interface)
    {
        auto Local = Owner == &Caller ? Layout.Interfaces.find(Ref.Owner) : Layout.Interfaces.end();
        if (Local != Layout.Interfaces.end())
            Slot = Local->second.at(Slot);
        else
        {
            auto* Interface = Machine.DeclarationType(Caller, Caller.Classes[Ref.Owner].Name);
            auto It = Object.Shape->Class->Interfaces.find(Interface);
            if (It == Object.Shape->Class->Interfaces.end())
                return UINT64_MAX;
            Slot = It->second.at(Slot);
        }
    }
    auto TargetId = Layout.Targets.at(Slot);
    auto Target = (Owner == Machine.Program.get() ? Machine.ConstantValues
                                                  : Machine.ModuleByProgram.at(Owner)->ConstantValues)[TargetId];
    if (Pc < Fn.MethodCache.size())
        CacheMethod(Fn.MethodCache[Pc], Object.Shape->MethodKey, Target);
    return Target.Bits;
}

#if FEATHER_ENABLE_INTERPRETER
VmValue Vm::Dispatch::CallTarget(const Instruction& I, ScriptCallWindow Window)
{
    if (I.Code == Op::CallDirect)
        return Context->Constants[I.BC.B];
    if (I.Code == Op::CallVirtual)
    {
        const auto& Caller = *Context->Function->GetOwner();
        auto Slot = Caller.MethodSlots[I.BC.B];
        const auto& Ref = Caller.MethodRefs[I.BC.B];
        auto& Object = *R[I.A].AsScriptObject();
        auto* Cache = Context->MethodCache.empty() ? nullptr : &Context->MethodCache[SitePc()];
        if (Cache && Object.Shape)
        {
            auto Target = FindCachedMethod(*Cache, Object.Shape->MethodKey);
            if (!Target.IsNull())
                return Target;
        }
        auto* Owner = Object.GetClassModule();
        const auto& Layout = Owner->BoundClasses[Object.GetClassIndex()];
        if (Caller.Classes[Ref.Owner].Interface)
        {
            auto Local = Owner == &Caller ? Layout.Interfaces.find(Ref.Owner) : Layout.Interfaces.end();
            if (Local != Layout.Interfaces.end())
                Slot = Local->second.at(Slot);
            else
            {
                auto* Interface = Machine.DeclarationType(Caller, Caller.Classes[Ref.Owner].Name);
                Slot = Object.Shape->Class->Interfaces.at(Interface).at(Slot);
            }
        }
        auto Fn = Layout.Targets.at(Slot);
        auto Target = (Owner == Machine.Program.get() ? Machine.ConstantValues
                                                      : Machine.ModuleByProgram.at(Owner)->ConstantValues)[Fn];
        if (Cache && Object.Shape)
            CacheMethod(*Cache, Object.Shape->MethodKey, Target);
        return Target;
    }
    if (I.Code == Op::CallGlobal)
    {
        auto& Cache = Context->GlobalCache;
        auto* Cell = Cache.empty() ? nullptr : Cache[SitePc()];
        return Checked(*(Cell ? Cell : ResolveGlobal(I.BC.B)));
    }
    // A field call consumes [null, callable], a method consumes [callable, self].
    return Checked(R[Window.First - 1]);
}

// Both call paths reuse the frame for eligible exact-arity tail calls, preserving its return target.
bool Vm::Dispatch::EnterScript(const Instruction& I, const FunctionRuntime& Callee, ScriptCallWindow Window,
                               bool Observed)
{
    const auto Locals = Current->LocalsBase;
    const auto First = Locals + Window.First;
#ifndef FEATHER_TYPE_CONTRACTS
    if ((I.Flags & Instruction::Tail) && !Observed && !(Current->Flags & Frame::SlowReturnMask) &&
        Window.Count == Callee.SimpleArity)
    {
        if (!(I.Flags & Instruction::ArgumentsProven))
            CheckCall(Callee, First, Window.Count);
        const auto End = std::size_t{Locals} + Callee.RegisterCount;
        if (End > Values.size())
            Values.resize(End);
        for (unsigned N = 0; N < Window.Count; ++N)
            Values[Locals + N] = Values[First + N];
        FrameStack::Clear(Values, Locals + Window.Count, Locals + Callee.EntryClearEnd);
        Current->Runtime = Context = &Callee;
        Current->SavedIp = Callee.Code ? Callee.Code + 1 : nullptr;
        ResumeIp = Callee.Code;
        R = Values.data() + Locals;
        return true;
    }
#endif
    const auto Action = I.Flags & Instruction::Discard ? Continuation::Discard : Continuation::Result;
    Enter(Callee, Locals + Window.Base, First, Window.Count, Action, I.A, nullptr, nullptr,
          I.Flags & Instruction::ArgumentsProven);
    return false;
}
#endif

VmValue Vm::Dispatch::ReturnNativeValue(VmValue Result)
{
    if (Result.IsRaised())
        Raise(Result, DebugErrorOrigin::FunctionReturn);
#ifdef FEATHER_TYPE_CONTRACTS
    const auto& Owner = *Context->Function->GetOwner();
    auto Decl = Context->Body->DeclaredType;
    auto Id = Decl ? Owner.Types[*Decl].Children.back() : TypeId{};
    bool Valid = Decl && Owner.Types[Id].Kind == TypeKind::FunctionSignature
                     ? Machine.Accepts(*Machine.BindType(Owner, Id, FrameTypeEnvironment(*Current, R)),
                                       Machine.ExportValue(Result))
                     : Owner.Accepts(Context->Body->ReturnType, Machine.ExportValue(Result));
    if (!Valid)
        Raise(Value::Error("expected return type " + Context->Body->ReturnType), DebugErrorOrigin::Operation);
#endif
    return Result;
}

#if FEATHER_ENABLE_INTERPRETER
VmValue Vm::Dispatch::ReturnValue(const Instruction& I)
{
    return ReturnNativeValue(I.Code == Op::ReturnNull ? VmValue::Null() : R[I.A]);
}
#endif

Frame& Vm::Dispatch::Leave(VmValue Result)
{
    auto& Finished = *Current;
    Frames.Pop();
    if (!Frames.empty())
    {
        SyncFrame();
        if (Context->ClearAfterCall)
            FrameStack::Clear(Values, Finished.ReturnBase(), Current->Extent());
        if (Finished.Flags & Frame::SlowReturnMask)
            ReturnSlow(Finished, Result);
        else if (!(Finished.Flags & Frame::DiscardResult))
            R[Finished.ResultRegister] = Result;
    }
    return Finished;
}

#if FEATHER_ENABLE_CODEGEN
static bool IsAotFunction(const FunctionRuntime* Fn) noexcept
{
#if FEATHER_ENABLE_AOT
    return Fn && Fn->AotEntry != nullptr;
#else
    (void)Fn;
    return false;
#endif
}

bool Vm::Dispatch::HasNative(const FunctionRuntime& Function) const
{
#if FEATHER_ENABLE_AOT
    if (Function.AotEntry)
        return true;
#endif
#if FEATHER_ENABLE_JIT
    return Function.Sites.Native && Machine.Lifetime->Jit.CurrentMode() != JitMode::Off;
#else
    return false;
#endif
}

// 执行当前帧对应的 AOT 或 JIT 原生机器码；若期间捕获到分配异常，则先完成内联/直接帧重建再交由外层展开。
static std::size_t TotalFrameDepth(const ExecutionState* State) noexcept
{
    std::size_t Depth = 0;
    for (; State; State = State->GcParent)
        Depth += State->Frames.size() + State->NativeDepth;
    return Depth;
}

uint32_t Vm::Dispatch::RunNative(FeatherNativeActivation& Activation, uint32_t Pc)
{
    if (Codegen::FallbackStats::Enabled()) [[unlikely]]
        Codegen::FallbackStats::Instance().RecordNativeEntry(IsAotFunction(Context));
    Activation.TypeEnvironment = Current->Flags & Frame::HasTypeEnvironment ? Current->Cold->Environment : nullptr;
    Activation.Roots = Execution.NativeRoots;
    Activation.Constants = Context->Constants;
    Activation.TailReusable = !(Current->Flags & Frame::SlowReturnMask);
    Activation.PendingError = 0;
    Activation.ReturnValue = VmValue::NullTag;
    Activation.EncodedInst = 0;
    const auto UsedDepth = TotalFrameDepth(&Execution);
    const auto RemainingBudget =
        UsedDepth < FrameStack::Limit ? static_cast<uint32_t>(FrameStack::Limit - UsedDepth) : 0u;
    Activation.DepthBudget = std::min(Activation.DepthBudget, RemainingBudget);
    struct RestoreEntryBudget
    {
        uint32_t& Slot;
        uint32_t Saved;
        ~RestoreEntryBudget()
        {
            Slot = Saved;
        }
    } BudgetGuard{Execution.NativeEntryBudget, std::exchange(Execution.NativeEntryBudget, Activation.DepthBudget)};
    uint32_t Exit;
#if FEATHER_ENABLE_AOT
    if (Context->AotEntry)
        Exit =
            Context->AotEntry(Abi, &Context->Sites, R, &Machine.CollectionPending, &Activation, Context->Constants, Pc);
    else
#endif
#if FEATHER_ENABLE_JIT
        Exit = Context->Sites.Native->Entry(R, &Activation, Pc);
#else
    throw std::logic_error("missing native entry");
#endif
    // Direct and inlined frames must finish reconstruction before unwinding.
    if (auto Error = std::exchange(Execution.AllocationException, {}))
    {
#if FEATHER_ENABLE_INTERPRETER
        if (Exit != FEATHER_NATIVE_TRANSFER && Exit != FEATHER_NATIVE_ERROR_EXIT &&
            Exit != FEATHER_NATIVE_RETURN_EXIT && Exit != FEATHER_NATIVE_TAIL_EXIT)
            RuntimeBridge::ResumeAt(&Activation, Exit);
#endif
        if (!Execution.NativeException)
            Execution.NativeException = Error;
        return FEATHER_NATIVE_TRANSFER;
    }
    if (Exit == FEATHER_NATIVE_ERROR_EXIT)
    {
        auto Err = VmValue{std::exchange(Activation.PendingError, 0)};
        // 当前帧已确认无匹配 handler，将 SavedIp 置出代码范围，令外层 catch(ScriptFault) 弹栈并向上传播。
        Current->SavedIp = Context->Code ? Context->Code + Context->Body->Code.size() + 1 : nullptr;
        throw ScriptFault{VmValue::FromRaised(Err.NativeBox())};
    }
    return Exit;
}

#if FEATHER_ENABLE_INTERPRETER
// 从原生代码直接发起精确参数个数的脚本帧调用；循环驱动 JIT/AOT 执行、GC 轮询与单步解释直至目标帧返回。
VmValue* Vm::Dispatch::FrameCall(const FunctionRuntime& Callee, ScriptCallWindow Window, uint32_t Budget)
{
    const auto& I = *Fetched;
    if (!Budget || !HasNative(Callee))
        return nullptr;
    if (EnterScript(I, Callee, Window, false))
    {
        NativeTail = true;
        return nullptr;
    }
    FeatherNativeActivation Child{this, Budget - 1};
    const auto CalleeDepth = Frames.size();
    uint32_t At = 0;
    for (;;)
    {
        const auto Exit = Context->NativeEntries[At] ? RunNative(Child, At) : At;
        if (Exit == FEATHER_NATIVE_TAIL_EXIT)
        {
            NativeTail = false;
            At = 0;
            continue;
        }
        if (Exit == FEATHER_NATIVE_RETURN_EXIT)
        {
            auto Returned = ReturnNativeValue(VmValue{Child.ReturnValue});
            Leave(Returned);
            return R;
        }
        if (Exit == FEATHER_NATIVE_TRANSFER)
        {
            // A stepped call can materialize inline frames before tail-calling.
            // Only drive a replacement of our own frame to its return here.
            if (!NativeTail || Frames.size() != CalleeDepth)
                break;
            NativeTail = false;
            At = 0;
            continue;
        }
        if (!Context->Code)
            throw std::runtime_error(
                "bytecode-free .fnc attempted interpreter fallback; recompile with --keep-bytecode");
        Fetched = Context->Code + Exit;
        const auto OpCode = Fetched->Code;
        if (!Machine.CollectionPending && (OpCode == Op::Return || OpCode == Op::ReturnNull))
        {
            Leave(ReturnValue(*Fetched));
            return R;
        }
        if (Codegen::FallbackStats::Track(IsAotFunction(Context))) [[unlikely]]
            Codegen::FallbackStats::Instance().RecordDeoptExit(OpCode);
        ResumeIp = Fetched;
        Current->SavedIp = Fetched + 1;
        if (Machine.CollectionPending)
        {
            Machine.MaybeCollectGarbage();
            if (Machine.CollectionPending)
                break;
            // A loop poll may have been the only reason for this exit.
            At = Exit;
            continue;
        }
        const auto Depth = Frames.size();
        auto* Caller = Context;
        FeatherStepResult Result{};
        Run<true>(false, &Result);
        if (Frames.size() != Depth || Context != Caller)
            return nullptr;
        At = Result.NextPc;
    }
    return nullptr;
}
#endif

template <class F>
static uint64_t WithNativeRoots(FeatherNativeActivation* A, const uint64_t* ExtraValues, uint32_t ExtraCount,
                                F Allocate) noexcept
{
    auto& E = A->Context->Execution;
    FeatherRootSpan Extra{A->Roots, ExtraValues, ExtraCount};
    auto Parent = std::exchange(E.NativeRoots, ExtraCount ? &Extra : A->Roots);
    uint64_t Result = UINT64_MAX;
    try
    {
        Result = Allocate(A->Context->Machine);
    }
    catch (...)
    {
        E.AllocationException = std::current_exception();
    }
    E.NativeRoots = Parent;
    return Result;
}

template <class F> static uint64_t WithNativeRoots(FeatherNativeActivation* A, F Allocate) noexcept
{
    return WithNativeRoots(A, nullptr, 0, std::move(Allocate));
}

static const VmValue* ActiveConstants(const FeatherNativeActivation* A)
{
    return static_cast<const VmValue*>(A->Constants);
}

uint64_t RuntimeBridge::TryNativeMember(FeatherNativeActivation* A, uint32_t Function, uint32_t Pc, uint64_t Receiver,
                                        uint64_t* Second) noexcept
{
    if (!A || !A->Context || !A->Constants)
        return UINT64_MAX;
    const auto Entry = ActiveConstants(A)[Function];
    if (!Entry.IsNativeObject() || !Entry.NativeBox()->Script)
        return UINT64_MAX;
    const auto* Fn = Entry.NativeBox()->Script;
    if (Pc >= Fn->Body->Code.size())
        return UINT64_MAX;
    const auto& I = Fn->Code[Pc];
    if (I.Code != Op::ResolveMethod && I.Code != Op::GetField)
        return UINT64_MAX;
    auto* Object = VmValue{Receiver}.AsNativeObject();
    if (I.Code == Op::ResolveMethod)
    {
        if (auto* Class = Object->GetInstanceClass())
        {
            auto Hit = FindCachedMethod(Fn->MethodCache[Pc], Class);
            if (Hit.IsNull())
                return UINT64_MAX;
            *Second = Receiver;
            return Hit.Bits;
        }
        if (I.Flags)
            return UINT64_MAX;
    }
    const auto* Member = Object->FindDataMember(std::string(Fn->Constants[I.BC.C].AsString()));
    if (!Member || Member->IsError())
        return UINT64_MAX;
    return WithNativeRoots(A,
                           [&](Vm& Machine)
                           {
                               auto Bits = Machine.ImportValue(*Member).Bits;
                               if (I.Code == Op::GetField)
                                   return Bits;
                               *Second = Bits;
                               return VmValue::NullTag;
                           });
}

uint64_t RuntimeBridge::TryCallNative(FeatherNativeActivation* A, const uint64_t* Window, uint32_t Count,
                                      uint32_t Method) noexcept
{
    // [callable, args...], [callable, self, args...] or [null, callable, args...].
    const unsigned Head = Method && VmValue{Window[0]}.IsNull();
    VmValue Callable{Window[Head]};
    if (!Callable.IsNativeObject() || Callable.IsRaised())
        return UINT64_MAX;
    auto* Box = Callable.NativeBox();
    const auto Raw = Box->GetRawNative();
    if (!Raw && !Box->Object->HasFlag(Object::Flag::ReplayableCall))
        return UINT64_MAX;
    return WithNativeRoots(A, Window, Count,
                           [&](Vm& Machine) -> uint64_t
                           {
                               Machine.MaybeCollectGarbage();
                               if (Machine.CollectionPending)
                                   return UINT64_MAX;
                               if (Raw)
                               {
                                   VmValue Out;
                                   const auto* Args = reinterpret_cast<const VmValue*>(Window + Head + 1);
                                   if (Raw(Machine, Args, Count - Head - 1, Out))
                                       return Out.Bits;
                               }
                               auto* Target = Box->Object.get();
                               if (!Target->HasFlag(Object::Flag::ReplayableCall) || !Target->IsCallable())
                                   return UINT64_MAX;
                               InlineValueBuffer<8> Args(Count - Head - 1);
                               for (unsigned J = Head + 1; J < Count; ++J)
                               {
                                   VmValue Arg{Window[J]};
                                   if (Arg.IsRaised())
                                       return UINT64_MAX;
                                   Args.Push(Machine.ExportValue(Arg));
                               }
                               auto Result = Machine.CallNative(*Target, Args.Span());
                               return Result.IsError() ? UINT64_MAX : Machine.ImportValue(Result).Bits;
                           });
}

uint64_t RuntimeBridge::ConcatStrings(FeatherNativeActivation* A, const uint64_t* Parts, uint32_t Count) noexcept
{
    auto& Machine = A->Context->Machine;
    if (Count == 2)
    {
        auto* L = VmValue{Parts[0]}.StringBox();
        auto* R = VmValue{Parts[1]}.StringBox();
        if (!L->Length)
            return Parts[1];
        if (!R->Length)
            return Parts[0];
        auto Hit = Machine.ConcatStrings<false>(L, R);
        if (!Hit.IsNull())
            return Hit.Bits;
    }
    else if (Count <= 4)
    {
        std::size_t Total = 0;
        for (uint32_t I = 0; I < Count; ++I)
            Total += VmValue{Parts[I]}.StringBox()->Length;
        if (Total <= Vm::ShortStringLength)
        {
            char Buffer[Vm::ShortStringLength];
            auto* Next = Buffer;
            for (uint32_t I = 0; I < Count; ++I)
            {
                auto* S = VmValue{Parts[I]}.StringBox();
                if (S->Length)
                {
                    std::memcpy(Next, S->Data, S->Length);
                    Next += S->Length;
                }
            }
            auto Hit = Machine.FindShortString(std::string_view(Buffer, Total));
            if (!Hit.IsNull())
                return Hit.Bits;
        }
    }
    return WithNativeRoots(
        A, Parts, Count,
        [&](Vm& Machine)
        {
            Machine.MaybeCollectGarbage();
            if (Count == 2)
                return Machine.ConcatStrings<true>(VmValue{Parts[0]}.StringBox(), VmValue{Parts[1]}.StringBox()).Bits;
            return Machine.ConcatStrings(Parts, Count).Bits;
        });
}

uint64_t RuntimeBridge::Substring(FeatherNativeActivation* A, uint64_t Self, uint64_t Start, uint64_t Length,
                                  uint32_t HasLength) noexcept
{
    const VmValue Text{Self}, First{Start}, Count{Length};
    if (!Text.IsString() || !First.IsNumber() || (HasLength && !Count.IsNumber()))
        return UINT64_MAX;
    const auto* Box = Text.StringBox();
    const double StartD = First.AsNumber();
    const auto StartIdx = static_cast<std::size_t>(StartD);
    if (StartD < 0 || static_cast<double>(StartIdx) != StartD || StartIdx > Box->Length)
        return UINT64_MAX;
    std::size_t Len = Box->Length - StartIdx;
    if (HasLength)
    {
        const double LenD = Count.AsNumber();
        Len = static_cast<std::size_t>(LenD);
        if (LenD < 0 || static_cast<double>(Len) != LenD || Len > Box->Length - StartIdx)
            return UINT64_MAX;
    }
    const char* Data = Box->Data;
    auto& Machine = A->Context->Machine;
    // Fast path: single ASCII byte (extremely common in pure-script lexers/parsers like AWFY Json).
    if (Len == 1)
    {
        const unsigned char C = static_cast<unsigned char>(Data[StartIdx]);
        if (C >= 0x80)
            return UINT64_MAX;
        if (auto* Cached = Machine.ByteStrings[C])
            return VmValue::FromString(Cached).Bits;
    }
    else
    {
        if (StartIdx < Box->Length && (static_cast<unsigned char>(Data[StartIdx]) & 0xc0) == 0x80)
            return UINT64_MAX;
        const std::size_t EndIdx = StartIdx + Len;
        if (EndIdx < Box->Length && (static_cast<unsigned char>(Data[EndIdx]) & 0xc0) == 0x80)
            return UINT64_MAX;
    }
    if (Len == Box->Length)
        return Self;
    const std::string_view Slice(Data + StartIdx, Len);
    if (Len <= Vm::ShortStringLength)
    {
        auto Hit = Machine.FindShortString(Slice);
        if (!Hit.IsNull())
            return Hit.Bits;
    }
    return WithNativeRoots(A, &Self, 1,
                           [&](Vm& Machine)
                           {
                               Machine.MaybeCollectGarbage();
                               return Machine.BoxString(Slice).Bits;
                           });
}

uint64_t RuntimeBridge::TryConcat(FeatherNativeActivation* Activation, uint64_t Left, uint64_t Right) noexcept
{
    VmValue L{Left}, R{Right};
    auto& Machine = Activation->Context->Machine;
    if (!L.IsString() || !R.IsString())
        return UINT64_MAX;
    auto Hit = Machine.ConcatStrings<false>(L.StringBox(), R.StringBox());
    if (Hit.IsNull() && Codegen::FallbackStats::Enabled()) [[unlikely]]
        Codegen::FallbackStats::Instance().RecordTryConcatMiss();
    return Hit.IsNull() ? UINT64_MAX : Hit.Bits;
}

uint64_t* RuntimeBridge::LookupStringSlot(FeatherNativeActivation* Activation, uint64_t Receiver, uint64_t Key) noexcept
{
    VmValue Obj{Receiver}, K{Key};
    if (!Obj.IsScriptObject() || !K.IsString() || Activation->Context->Machine.CollectionPending)
        return nullptr;
    auto* Object = Obj.AsScriptObject();
    if (!Object->IsDictionary())
    {
        if (!Object->Shape || Object->Shape->Locations || Object->InstanceType)
            return nullptr;
        auto Found = Object->Shape->FieldSlots.find(K.StringBox()->View());
        return Found != Object->Shape->FieldSlots.end() ? &Object->Slots()[Found->second].Bits : nullptr;
    }
    if (!Object->Members()->FixedExports.empty())
        return nullptr;
    auto* Slot = Object->Members()->FindString(*K.StringBox());
    return Slot ? &Slot->Bits : nullptr;
}
#endif

#if FEATHER_ENABLE_INTERPRETER
#if FEATHER_HAS_MUSTTAIL
// 基于强制尾调用（[[msvc::musttail]] / [[clang::musttail]] / [[gnu::musttail]]）的纯解释器分派表：
// 固定 4 寄存器参数 (D, Ip, R, K)，高频指令保持无普通调用的纯叶函数以消除栈帧与 BTB 冲突。
struct Vm::Dispatch::TailOps
{
    using Handler = std::uint64_t (*)(Vm::Dispatch*, const Instruction*, VmValue*, const VmValue*);
    static const std::array<Handler, 256> Table;

#define FEATHER_TAIL_NEXT(NextIp)                                                                                      \
    do                                                                                                                 \
    {                                                                                                                  \
        const Feather::Instruction* _next = (NextIp);                                                                  \
        const Handler _fn = Table.data()[static_cast<std::uint8_t>(_next->Code)];                                      \
        FEATHER_MUSTTAIL return _fn(D, _next, R, K);                                                                   \
    } while (false)

#define FEATHER_TAIL_RESUME()                                                                                          \
    do                                                                                                                 \
    {                                                                                                                  \
        const Feather::Instruction* _next = D->ResumeIp;                                                               \
        VmValue* _r = D->R;                                                                                            \
        const VmValue* _k = D->Context->Constants;                                                                     \
        const Handler _fn = Table.data()[static_cast<std::uint8_t>(_next->Code)];                                      \
        FEATHER_MUSTTAIL return _fn(D, _next, _r, _k);                                                                 \
    } while (false)

    static FEATHER_NOINLINE std::uint64_t GcPoll(Vm::Dispatch* D, const Instruction* Ip, VmValue* R, const VmValue* K)
    {
        if (D->Machine.CollectionPending)
        {
            D->Fetched = Ip;
            D->Current->SavedIp = Ip + 1;
            D->Machine.CollectGarbageIfSafe();
        }
        FEATHER_TAIL_NEXT(Ip);
    }

    static FEATHER_NOINLINE std::uint64_t SlowRare(Vm::Dispatch* D, const Instruction* Ip, VmValue* R, const VmValue* K)
    {
        if (D->Machine.CollectionPending)
        {
            D->Fetched = Ip;
            D->Current->SavedIp = Ip + 1;
            D->Machine.CollectGarbageIfSafe();
        }
        D->Fetched = Ip;
        D->Rare(*Ip);
        R = D->R;
        if (D->Machine.CollectionPending) [[unlikely]]
        {
            D->Fetched = Ip + 1;
            D->Current->SavedIp = Ip + 2;
            D->Machine.CollectGarbageIfSafe();
            R = D->R;
        }
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t SlowMember(Vm::Dispatch* D, const Instruction* Ip, VmValue*, const VmValue*)
    {
        D->Fetched = Ip;
        D->ResumeIp = Ip + 1;
        D->MemberSlow(*Ip);
        FEATHER_TAIL_RESUME();
    }

    static FEATHER_NOINLINE std::uint64_t SlowRaiseRegA(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                        const VmValue*)
    {
        D->Fetched = Ip;
        D->Raise(R[Ip->A]);
    }

    static FEATHER_NOINLINE std::uint64_t SlowRaiseRegB(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                        const VmValue*)
    {
        D->Fetched = Ip;
        D->Raise(R[Ip->BC.B]);
    }

    static FEATHER_NOINLINE std::uint64_t SlowNoMembers(Vm::Dispatch* D, const Instruction* Ip, VmValue*,
                                                        const VmValue*)
    {
        D->Fetched = Ip;
        D->Raise(Value::Error("value has no members"), DebugErrorOrigin::Operation);
    }

    enum SlowId : std::uint8_t
    {
        SlowIdRaiseRegA,
        SlowIdRaiseRegB,
        SlowIdNoMembers,
        SlowIdLoadImport,
    };
    static const std::array<Handler, 4> SlowTable;

#define FEATHER_TAIL_SLOW(Id)                                                                                          \
    do                                                                                                                 \
    {                                                                                                                  \
        const Handler _fn = SlowTable.data()[static_cast<std::uint8_t>(Id)];                                           \
        FEATHER_MUSTTAIL return _fn(D, Ip, R, K);                                                                      \
    } while (false)

    static FEATHER_NOINLINE std::uint64_t OpMove(Vm::Dispatch* D, const Instruction* Ip, VmValue* R, const VmValue* K)
    {
        const auto V = R[Ip->BC.B];
        if (V.IsRaised()) [[unlikely]]
            FEATHER_TAIL_SLOW(SlowIdRaiseRegB);
        R[Ip->A] = V;
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpLoadConst(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                      const VmValue* K)
    {
        R[Ip->A] = K[Ip->Bx];
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpLoadNull(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                     const VmValue* K)
    {
        R[Ip->A] = VmValue::Null();
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpLoadBool(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                     const VmValue* K)
    {
        R[Ip->A] = VmValue::FromBool(Ip->BC.B != 0);
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t SlowCheckType(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                        const VmValue* K)
    {
        D->Fetched = Ip;
        const auto& I = *Ip;
        auto Input = D->Checked(R[I.A]);
        auto& Guard = D->Context->TypeGuards[I.Bx];
        auto* Env = Guard.Open ? FrameTypeEnvironment(*D->Current, R) : nullptr;
        if (!MatchesGuard(Guard, Input, Env))
            D->Rare(I);
        R = D->R;
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpGetGlobal(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                      const VmValue* K)
    {
        const auto& Cache = D->Context->GlobalCache;
        const auto Pc = static_cast<std::uint32_t>(Ip - D->Context->Code);
        if (Cache.empty() || !Cache[Pc]) [[unlikely]]
            FEATHER_MUSTTAIL return SlowRare(D, Ip, R, K);
        const auto V = *Cache[Pc];
        if (V.IsRaised()) [[unlikely]]
            FEATHER_MUSTTAIL return SlowRare(D, Ip, R, K);
        R[Ip->A] = V;
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    [[noreturn]] static FEATHER_NOINLINE void RaiseErrorText(Vm::Dispatch* D, const char* Msg,
                                                             DebugErrorOrigin Origin = DebugErrorOrigin::Operation)
    {
        D->Raise(Value::Error(Msg), Origin);
    }

    static FEATHER_NOINLINE std::uint64_t SlowNumericBinary(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                            const VmValue* K)
    {
        D->Fetched = Ip;
        const auto& I = *Ip;
        auto L = D->Checked(R[I.BC.B]);
        auto Rv = D->Checked(R[I.BC.C]);
        auto Result = NumericBinary(L.Bits, Rv.Bits, static_cast<unsigned>(I.Code));
        if (Result == UINT64_MAX)
            RaiseErrorText(D, "invalid operands");
        R[I.A] = VmValue{Result};
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t SlowNumBin(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                     const VmValue* K)
    {
        const auto& I = *Ip;
        auto O = static_cast<Op>(I.Flags);
        double L = R[I.BC.B].AsNumber(), Rv = R[I.BC.C].AsNumber();
        R[I.A] = VmValue{IntegerOrModulo(L, Rv, O)};
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpNumBin(Vm::Dispatch* D, const Instruction* Ip, VmValue* R, const VmValue* K)
    {
        const auto& I = *Ip;
        const auto O = static_cast<Op>(I.Flags);
        if (O >= Op::Mod) [[unlikely]]
            FEATHER_MUSTTAIL return SlowNumBin(D, Ip, R, K);
        const double L = R[I.BC.B].AsNumber(), Rv = R[I.BC.C].AsNumber();
        R[I.A] = VmValue::FromNumber(ArithmeticResult(O, L, Rv));
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpNumCmp(Vm::Dispatch* D, const Instruction* Ip, VmValue* R, const VmValue* K)
    {
        const auto& I = *Ip;
        const double L = R[I.BC.B].AsNumber(), Rv = R[I.BC.C].AsNumber();
        const auto O = static_cast<Op>(I.Flags);
        R[I.A] = VmValue::FromBool(O == Op::Equal      ? L == Rv
                                   : O == Op::NotEqual ? L != Rv
                                   : O == Op::Less     ? L < Rv
                                                       : L <= Rv);
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpNumNeg(Vm::Dispatch* D, const Instruction* Ip, VmValue* R, const VmValue* K)
    {
        R[Ip->A] = VmValue::FromNumber(-R[Ip->BC.B].AsNumber());
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpByteToNum(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                      const VmValue* K)
    {
        R[Ip->A] = VmValue::FromNumberRaw(R[Ip->BC.B].AsByte());
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpCheckNonNull(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                         const VmValue* K)
    {
        if (R[Ip->A].IsNull()) [[unlikely]]
            FEATHER_TAIL_SLOW(SlowIdNoMembers);
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpStringLength(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                         const VmValue* K)
    {
        R[Ip->A] = VmValue::FromNumberRaw(static_cast<double>(R[Ip->BC.B].StringBox()->Length));
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpArrayLength(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                        const VmValue* K)
    {
        R[Ip->A] = VmValue::FromNumberRaw(static_cast<double>(R[Ip->BC.B].AsScriptObject()->Elements().Size));
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpIsBuiltinBuffer(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                            const VmValue* K)
    {
        const auto Self = R[Ip->BC.B];
        if (Self.IsRaised()) [[unlikely]]
            FEATHER_TAIL_SLOW(SlowIdRaiseRegB);
        R[Ip->A] =
            VmValue::FromBool(Self.IsNativeObject() && Self.NativeBox()->Memory == VmNativeBox::MemoryKind::Buffer);
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpCheckStringReceiver(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                                const VmValue* K)
    {
        const auto V = R[Ip->A];
        if (V.IsRaised()) [[unlikely]]
            FEATHER_TAIL_SLOW(SlowIdRaiseRegA);
        if (!V.IsString()) [[unlikely]]
            FEATHER_TAIL_SLOW(SlowIdNoMembers);
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpArrayAppend(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                        const VmValue* K)
    {
        D->Fetched = Ip;
        const auto& I = *Ip;
        auto& Array = *R[I.A].AsScriptObject();
        auto Value = D->Checked(R[I.BC.B]);
        if (!(I.Flags & Instruction::Proven) && !Array.AcceptsElement(Value))
            RaiseErrorText(D, "invalid array element");
        Array.CommitArrayAppend(Value);
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpConcatStrings(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                          const VmValue* K)
    {
        if (D->Machine.CollectionPending)
        {
            D->Fetched = Ip;
            D->Current->SavedIp = Ip + 1;
            D->Machine.CollectGarbageIfSafe();
        }
        const auto& I = *Ip;
        R[I.A] = D->Machine.ConcatStrings(R + I.BC.B, I.BC.C);
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpStringByteAt(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                         const VmValue* K)
    {
        D->Fetched = Ip;
        D->ReadStringByte(*Ip);
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE bool ExecuteByteBuffer(Vm::Dispatch* D, const Instruction* Ip, VmValue* R)
    {
        D->Fetched = Ip;
        const auto& I = *Ip;
        const auto Code = I.Code;
        auto Self = D->Checked(R[I.BC.B]);
        auto* Buffer = Self.IsNativeObject() ? Self.NativeBox()->GetBuffer() : nullptr;
        if (!Buffer && Code == Op::ByteBufferLength)
        {
            auto Lookup = I;
            Lookup.Code = Op::GetField;
            D->ResumeIp = Ip + 1;
            D->MemberSlow(Lookup);
            return true;
        }
        if (!Buffer)
            D->Raise(Value::Error("value has no members"), DebugErrorOrigin::Operation);
        if (Code == Op::ByteBufferLength)
        {
            R[I.A] = VmValue::FromNumberRaw(static_cast<double>(Buffer->Size));
            return false;
        }
        auto Integer = [&](VmValue V, size_t Limit)
        {
            D->Checked(V);
            double N = V.NumericValue();
            if (!V.IsNumeric() || !(N >= 0 && N <= double(Limit)) || std::trunc(N) != N)
                D->Raise(Value::Error("ByteBuffer integer out of range"), DebugErrorOrigin::FunctionReturn);
            return size_t(N);
        };
        auto Index = Integer(R[I.BC.C], Buffer->Size);
        if (Index == Buffer->Size)
            D->Raise(Value::Error("ByteBuffer index out of bounds"), DebugErrorOrigin::FunctionReturn);
        if (Code == Op::ByteBufferGet)
            R[I.A] = VmValue::FromByte(static_cast<uint8_t>(Buffer->Data[Index]));
        else
        {
            auto Byte = char(Integer(R[I.A], 255));
            Buffer->Owner->WriteRange(Index, 1).front() = Byte;
        }
        return false;
    }

    static FEATHER_NOINLINE std::uint64_t OpByteBuffer(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                       const VmValue* K)
    {
        if (ExecuteByteBuffer(D, Ip, R))
            FEATHER_TAIL_RESUME();
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpCallArrayMethod(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                            const VmValue* K)
    {
        D->Fetched = Ip;
        const auto& I = *Ip;
        {
            auto* Window = R + I.BC.B;
            auto& Array = *Window->AsScriptObject();
            auto Result =
                ScriptObject::ArrayMethod::Invoke(Array, ArrayMembers::Methods[I.BC.C], {Window + 1, I.Flags});
            D->Store(I.A, Result);
        }
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpCallBuiltin(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                        const VmValue* K)
    {
        if (D->Machine.CollectionPending)
        {
            D->Fetched = Ip;
            D->Current->SavedIp = Ip + 1;
            D->Machine.CollectGarbageIfSafe();
        }
        D->Fetched = Ip;
        D->CallBuiltin(*Ip);
        R = D->R;
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t SlowArrayAccess(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                          const VmValue* K)
    {
        D->Fetched = Ip;
        const auto& I = *Ip;
        auto& Array = *R[I.BC.B].AsScriptObject();
        auto Key = D->Checked(R[I.BC.C]);
        auto Index = Key.IsNumeric() ? Array.GetArrayIndex(Key.NumericValue()) : std::nullopt;
        if (!Index)
            RaiseErrorText(D, "invalid array index");
        if (I.Code == Op::ArrayGet)
            R[I.A] = D->Checked(Array.Elements().Get(*Index));
        else if (I.Flags & Instruction::Proven)
            Array.CommitArrayWrite(*Index, D->Checked(R[I.A]));
        else
            D->Checked(Array.SetArrayValue(*Index, R[I.A]));
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpArrayGet(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                     const VmValue* K)
    {
        const auto& I = *Ip;
        auto& Array = *R[I.BC.B].AsScriptObject();
        const auto Key = R[I.BC.C];
        if (!Key.IsNumber()) [[unlikely]]
            FEATHER_MUSTTAIL return SlowArrayAccess(D, Ip, R, K);
        const double N = Key.AsNumber();
        const auto Index = static_cast<std::size_t>(N);
        if (N < 0 || Index >= Array.Elements().Size || static_cast<double>(Index) != N) [[unlikely]]
            FEATHER_MUSTTAIL return SlowArrayAccess(D, Ip, R, K);
        const auto V = Array.Elements().Get(Index);
        if (V.IsRaised()) [[unlikely]]
            FEATHER_MUSTTAIL return SlowArrayAccess(D, Ip, R, K);
        R[I.A] = V;
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpArraySet(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                     const VmValue* K)
    {
        const auto& I = *Ip;
        auto& Array = *R[I.BC.B].AsScriptObject();
        const auto Key = R[I.BC.C];
        const auto Val = R[I.A];
        if (!(I.Flags & Instruction::Proven) || !Key.IsNumber() || Val.IsRaised()) [[unlikely]]
            FEATHER_MUSTTAIL return SlowArrayAccess(D, Ip, R, K);
        const double N = Key.AsNumber();
        const auto Index = static_cast<std::size_t>(N);
        if (N < 0 || Index >= Array.Elements().Size || static_cast<double>(Index) != N) [[unlikely]]
            FEATHER_MUSTTAIL return SlowArrayAccess(D, Ip, R, K);
        if (Array.NeedsWriteBarrier(Val) ||
            (Array.Elements().StoreMask != Array.ElementMask &&
             !(Array.Elements().StoreMask & TypeBit(Val.ValueTypeTag())))) [[unlikely]]
            FEATHER_MUSTTAIL return SlowArrayAccess(D, Ip, R, K);
        Array.Elements().Set(Index, Val);
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE void ExecuteSlotAccess(Vm::Dispatch* D, const Instruction* Ip, VmValue* R)
    {
        D->Fetched = Ip;
        const auto& I = *Ip;
        const auto Receiver = R[I.BC.B];
        if ((I.Flags & Instruction::CheckReceiver) && Receiver.IsNull())
            RaiseErrorText(D, "value has no members", DebugErrorOrigin::Operation);
        auto& Object = *Receiver.AsScriptObject();
        const auto& Runtime = *D->Context;
        if (I.Code == Op::LoadSlot || (I.Flags & Instruction::Proven))
        {
            auto Field = Runtime.Fields[I.BC.C];
            if (Field.Offset == UINT32_MAX)
                Field = Object.Shape->Locations[Runtime.Function->GetOwner()->FieldSlots[I.BC.C]];
            if (I.Code == Op::LoadSlot)
                R[I.A] = D->Checked(Object.ReadSlot(Field));
            else
                Object.WriteSlot(Field, R[I.A]);
        }
        else
        {
            const auto Slot = Runtime.Function->GetOwner()->FieldSlots[I.BC.C];
            auto Value = D->Checked(R[I.A]);
            D->Checked(Object.StoreClassSlot(Slot, Value));
        }
    }

    static FEATHER_NOINLINE std::uint64_t SlowSlotAccess(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                         const VmValue* K)
    {
        ExecuteSlotAccess(D, Ip, R);
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpLoadSlot(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                     const VmValue* K)
    {
        const auto& I = *Ip;
        const auto Receiver = R[I.BC.B];
        if ((I.Flags & Instruction::CheckReceiver) && Receiver.IsNull()) [[unlikely]]
            FEATHER_TAIL_SLOW(SlowIdNoMembers);
        auto& Object = *Receiver.AsScriptObject();
        auto Field = D->Context->Fields[I.BC.C];
        if (Field.Offset == UINT32_MAX) [[unlikely]]
            Field = Object.Shape->Locations[D->Context->Function->GetOwner()->FieldSlots[I.BC.C]];
        const auto V = Object.ReadSlot(Field);
        if (V.IsRaised()) [[unlikely]]
            FEATHER_MUSTTAIL return SlowSlotAccess(D, Ip, R, K);
        R[I.A] = V;
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpStoreSlot(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                      const VmValue* K)
    {
        const auto& I = *Ip;
        const auto Receiver = R[I.BC.B];
        if (!(I.Flags & Instruction::Proven)) [[unlikely]]
            FEATHER_MUSTTAIL return SlowSlotAccess(D, Ip, R, K);
        if ((I.Flags & Instruction::CheckReceiver) && Receiver.IsNull()) [[unlikely]]
            FEATHER_TAIL_SLOW(SlowIdNoMembers);
        auto& Object = *Receiver.AsScriptObject();
        const auto Val = R[I.A];
        if (Object.NeedsWriteBarrier(Val)) [[unlikely]]
            FEATHER_MUSTTAIL return SlowSlotAccess(D, Ip, R, K);
        auto Field = D->Context->Fields[I.BC.C];
        if (Field.Offset == UINT32_MAX) [[unlikely]]
            Field = Object.Shape->Locations[D->Context->Function->GetOwner()->FieldSlots[I.BC.C]];
        WriteStorage(reinterpret_cast<std::byte*>(Object.Slots()) + Field.Offset, Field.Kind, Val);
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    template <Op Operation>
    static FEATHER_NOINLINE std::uint64_t SlowArithmetic(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                         const VmValue* K)
    {
        constexpr bool Immediate = Operation == Op::AddConst || Operation == Op::SubConst || Operation == Op::MulConst;
        D->Fetched = Ip;
        const auto& I = *Ip;
        D->ArithmeticSlow(I, R[I.BC.B], Immediate ? K[I.BC.C] : R[I.BC.C]);
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    template <Op Operation>
    static FEATHER_NOINLINE std::uint64_t OpArithmetic(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                       const VmValue* K)
    {
        constexpr bool Immediate = Operation == Op::AddConst || Operation == Op::SubConst || Operation == Op::MulConst;
        const auto& I = *Ip;
        const auto Left = R[I.BC.B];
        const auto Right = Immediate ? K[I.BC.C] : R[I.BC.C];
        if (Left.IsNumber() && Right.IsNumber()) [[likely]]
        {
            R[I.A] = VmValue::FromNumber(ArithmeticResult(Operation, Left.AsNumber(), Right.AsNumber()));
            FEATHER_TAIL_NEXT(Ip + 1);
        }
        FEATHER_MUSTTAIL return SlowArithmetic<Operation>(D, Ip, R, K);
    }

    template <bool Inclusive>
    static FEATHER_NOINLINE std::uint64_t SlowLess(Vm::Dispatch* D, const Instruction* Ip, VmValue* R, const VmValue* K)
    {
        D->Fetched = Ip;
        const auto& I = *Ip;
        R[I.A] = VmValue::FromBool(D->LessSlow<Inclusive>(R[I.BC.B], R[I.BC.C]));
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    template <bool Inclusive>
    static FEATHER_NOINLINE std::uint64_t OpLess(Vm::Dispatch* D, const Instruction* Ip, VmValue* R, const VmValue* K)
    {
        const auto& I = *Ip;
        const auto Left = R[I.BC.B], Right = R[I.BC.C];
        if (Left.IsNumber() && Right.IsNumber()) [[likely]]
        {
            R[I.A] = VmValue::FromBool(Inclusive ? Left.AsNumber() <= Right.AsNumber()
                                                 : Left.AsNumber() < Right.AsNumber());
            FEATHER_TAIL_NEXT(Ip + 1);
        }
        FEATHER_MUSTTAIL return SlowLess<Inclusive>(D, Ip, R, K);
    }

    template <bool Negated>
    static FEATHER_NOINLINE std::uint64_t SlowEqual(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                    const VmValue* K)
    {
        D->Fetched = Ip;
        const auto& I = *Ip;
        const auto Left = D->Checked(R[I.BC.B]);
        R[I.A] = VmValue::FromBool(Left.Equals(D->Checked(R[I.BC.C])) != Negated);
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    template <bool Negated>
    static FEATHER_NOINLINE std::uint64_t OpEqual(Vm::Dispatch* D, const Instruction* Ip, VmValue* R, const VmValue* K)
    {
        const auto& I = *Ip;
        const auto Left = R[I.BC.B], Right = R[I.BC.C];
        if (Left.IsNumber() && Right.IsNumber())
        {
            R[I.A] = VmValue::FromBool((Left.AsNumber() == Right.AsNumber()) != Negated);
            FEATHER_TAIL_NEXT(Ip + 1);
        }
        if (Left.IsBool() && Right.IsBool())
        {
            R[I.A] = VmValue::FromBool((Left.AsBool() == Right.AsBool()) != Negated);
            FEATHER_TAIL_NEXT(Ip + 1);
        }
        FEATHER_MUSTTAIL return SlowEqual<Negated>(D, Ip, R, K);
    }

    template <bool ConstRight>
    static FEATHER_NOINLINE std::uint64_t SlowBranchLess(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                         const VmValue* K)
    {
        D->Fetched = Ip;
        const auto& I = *Ip;
        const auto Right = ConstRight ? K[I.BC.B] : R[I.BC.B];
        const bool Taken = I.Flags & Instruction::Inclusive ? D->LessSlow<true>(R[I.A], Right)
                                                            : D->LessSlow<false>(R[I.A], Right);
        const Instruction* Next = Ip + 1;
        if (Taken != bool(I.Flags & Instruction::Invert))
        {
            const auto Delta = std::bit_cast<std::int16_t>(I.BC.C);
            Next += Delta;
            if (Delta < 0 && D->Machine.CollectionPending) [[unlikely]]
                FEATHER_MUSTTAIL return GcPoll(D, Next, R, K);
        }
        FEATHER_TAIL_NEXT(Next);
    }

    template <bool ConstRight>
    static FEATHER_NOINLINE std::uint64_t OpBranchLess(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                       const VmValue* K)
    {
        const auto& I = *Ip;
        const auto Left = R[I.A];
        const auto Right = ConstRight ? K[I.BC.B] : R[I.BC.B];
        if (Left.IsNumber() && Right.IsNumber()) [[likely]]
        {
            const bool Taken = I.Flags & Instruction::Inclusive ? Left.AsNumber() <= Right.AsNumber()
                                                                : Left.AsNumber() < Right.AsNumber();
            const Instruction* Next = Ip + 1;
            if (Taken != bool(I.Flags & Instruction::Invert))
            {
                const auto Delta = std::bit_cast<std::int16_t>(I.BC.C);
                Next += Delta;
                if (Delta < 0 && D->Machine.CollectionPending) [[unlikely]]
                    FEATHER_MUSTTAIL return GcPoll(D, Next, R, K);
            }
            FEATHER_TAIL_NEXT(Next);
        }
        FEATHER_MUSTTAIL return SlowBranchLess<ConstRight>(D, Ip, R, K);
    }

    template <bool NotEqual>
    static FEATHER_NOINLINE std::uint64_t SlowBranchEqual(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                          const VmValue* K)
    {
        D->Fetched = Ip;
        const auto& I = *Ip;
        const auto Left = D->Checked(R[I.A]);
        const bool Equal = Left.Equals(D->Checked(R[I.BC.B]));
        const Instruction* Next = Ip + 1;
        if (Equal != (NotEqual != bool(I.Flags & Instruction::Invert)))
        {
            const auto Delta = std::bit_cast<std::int16_t>(I.BC.C);
            Next += Delta;
            if (Delta < 0 && D->Machine.CollectionPending) [[unlikely]]
                FEATHER_MUSTTAIL return GcPoll(D, Next, R, K);
        }
        FEATHER_TAIL_NEXT(Next);
    }

    template <bool NotEqual>
    static FEATHER_NOINLINE std::uint64_t OpBranchEqual(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                        const VmValue* K)
    {
        const auto& I = *Ip;
        const auto Left = R[I.A], Right = R[I.BC.B];
        bool Equal;
        if (Left.IsBool() && Right.IsBool())
            Equal = Left.AsBool() == Right.AsBool();
        else if (Left.IsNumber() && Right.IsNumber())
            Equal = Left.AsNumber() == Right.AsNumber();
        else
            FEATHER_MUSTTAIL return SlowBranchEqual<NotEqual>(D, Ip, R, K);
        const Instruction* Next = Ip + 1;
        if (Equal != (NotEqual != bool(I.Flags & Instruction::Invert)))
        {
            const auto Delta = std::bit_cast<std::int16_t>(I.BC.C);
            Next += Delta;
            if (Delta < 0 && D->Machine.CollectionPending) [[unlikely]]
                FEATHER_MUSTTAIL return GcPoll(D, Next, R, K);
        }
        FEATHER_TAIL_NEXT(Next);
    }

    static FEATHER_NOINLINE std::uint64_t OpJump(Vm::Dispatch* D, const Instruction* Ip, VmValue* R, const VmValue* K)
    {
        const auto Delta = Ip->sBx;
        const Instruction* Next = Ip + 1 + Delta;
        if (Delta < 0 && D->Machine.CollectionPending) [[unlikely]]
            FEATHER_MUSTTAIL return GcPoll(D, Next, R, K);
        FEATHER_TAIL_NEXT(Next);
    }

    template <bool OnTrue>
    static FEATHER_NOINLINE std::uint64_t OpJumpIf(Vm::Dispatch* D, const Instruction* Ip, VmValue* R, const VmValue* K)
    {
        const auto V = R[Ip->A];
        if (V.IsRaised()) [[unlikely]]
            FEATHER_TAIL_SLOW(SlowIdRaiseRegA);
        const Instruction* Next = Ip + 1;
        if (V.IsTruthy() == OnTrue)
        {
            const auto Delta = Ip->sBx;
            Next += Delta;
            if (Delta < 0 && D->Machine.CollectionPending) [[unlikely]]
                FEATHER_MUSTTAIL return GcPoll(D, Next, R, K);
        }
        FEATHER_TAIL_NEXT(Next);
    }

    static FEATHER_NOINLINE std::uint64_t SlowIncBranch(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                        const VmValue* K)
    {
        D->Fetched = Ip;
        const auto& I = *Ip;
        auto& Counter = R[I.A];
        if (!Counter.IsNumeric())
        {
            D->Checked(Counter);
            RaiseErrorText(D, "invalid operands");
        }
        const double NextVal = Counter.NumericValue() + 1;
        const Instruction* Next = Ip + 1;
        if (NextVal < K[I.BC.B].NumericValue())
        {
            Counter = VmValue::FromNumberRaw(NextVal);
            const auto Delta = std::bit_cast<std::int16_t>(I.BC.C);
            Next += Delta;
            if (Delta < 0 && D->Machine.CollectionPending) [[unlikely]]
                FEATHER_MUSTTAIL return GcPoll(D, Next, R, K);
        }
        else
            Counter = VmValue::FromNumber(NextVal);
        FEATHER_TAIL_NEXT(Next);
    }

    static FEATHER_NOINLINE std::uint64_t OpIncrementBranchLessConst(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                                     const VmValue* K)
    {
        const auto& I = *Ip;
        auto& Counter = R[I.A];
        if (!Counter.IsNumber()) [[unlikely]]
            FEATHER_MUSTTAIL return SlowIncBranch(D, Ip, R, K);
        const double NextVal = Counter.AsNumber() + 1;
        const Instruction* Next = Ip + 1;
        if (NextVal < K[I.BC.B].NumericValue())
        {
            Counter = VmValue::FromNumberRaw(NextVal);
            const auto Delta = std::bit_cast<std::int16_t>(I.BC.C);
            Next += Delta;
            if (Delta < 0 && D->Machine.CollectionPending) [[unlikely]]
                FEATHER_MUSTTAIL return GcPoll(D, Next, R, K);
        }
        else
            Counter = VmValue::FromNumber(NextVal);
        FEATHER_TAIL_NEXT(Next);
    }

    static FEATHER_NOINLINE std::uint64_t SlowMinAssign(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                        const VmValue* K)
    {
        D->Fetched = Ip;
        const auto& I = *Ip;
        if (D->LessSlow<false>(R[I.BC.B], R[I.A]))
            R[I.A] = R[I.BC.B];
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpMinAssign(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                      const VmValue* K)
    {
        const auto& I = *Ip;
        auto& Best = R[I.A];
        const auto Candidate = R[I.BC.B];
        if (Best.IsNumber() && Candidate.IsNumber()) [[likely]]
        {
            if (Candidate.AsNumber() < Best.AsNumber())
                Best = Candidate;
            FEATHER_TAIL_NEXT(Ip + 1);
        }
        FEATHER_MUSTTAIL return SlowMinAssign(D, Ip, R, K);
    }

    static FEATHER_NOINLINE std::uint64_t OpCallDirect(Vm::Dispatch* D, const Instruction* Ip, VmValue*,
                                                       const VmValue* K)
    {
        D->Fetched = Ip;
        if (D->Machine.CollectionPending) [[unlikely]]
        {
            D->Current->SavedIp = Ip + 1;
            D->Machine.CollectGarbageIfSafe();
        }
        const auto& I = *Ip;
        D->EnterScript(I, *K[I.BC.B].NativeBox()->Script, {I.A, I.A, I.BC.C}, false);
        FEATHER_TAIL_RESUME();
    }

    static FEATHER_NOINLINE std::uint64_t OpCallGeneric(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                        const VmValue* K)
    {
        D->Fetched = Ip;
        const auto& I = *Ip;
        const auto Window = ScriptCallWindow::Decode(I, R);
        const auto Callable = D->CallTarget(I, Window);
        if (Callable.IsNativeObject() && Callable.NativeBox()->Script)
        {
            if (D->Machine.CollectionPending) [[unlikely]]
            {
                D->Current->SavedIp = Ip + 1;
                D->Machine.CollectGarbageIfSafe();
            }
            D->EnterScript(I, *Callable.NativeBox()->Script, Window, false);
            FEATHER_TAIL_RESUME();
        }
        if (I.Code == Op::CallMethod && D->TryArrayAdd(I))
            FEATHER_TAIL_NEXT(Ip + 1);
        if (D->Machine.CollectionPending) [[unlikely]]
        {
            D->Current->SavedIp = Ip + 1;
            D->Machine.CollectGarbageIfSafe();
        }
        const auto Base = D->Current->LocalsBase + Window.Base;
        D->ResumeIp = Ip + 1;
        const auto Action = I.Flags & Instruction::Discard ? Continuation::Discard : Continuation::Result;
        D->CallSlow(I, Base, D->Current->LocalsBase + Window.First, Window.Count, Action, Callable);
        if (D->Machine.CollectionPending) [[unlikely]]
        {
            D->Fetched = D->ResumeIp;
            D->Current->SavedIp = D->ResumeIp + 1;
            D->Machine.CollectGarbageIfSafe();
        }
        FEATHER_TAIL_RESUME();
    }

    static FEATHER_NOINLINE std::uint64_t OpReturn(Vm::Dispatch* D, const Instruction* Ip, VmValue*, const VmValue*)
    {
        D->Fetched = Ip;
        auto Returned = D->ReturnValue(*Ip);
        auto& Finished = D->Leave(Returned);
        if (D->Frames.empty())
        {
            D->TailResult = D->FinishRun(Finished, Returned, D->TailOuterRun);
            return 0;
        }
        FEATHER_TAIL_RESUME();
    }

    template <Op Operation>
    static FEATHER_NOINLINE std::uint64_t SlowIndex(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                    const VmValue* K)
    {
        D->Fetched = Ip;
        if (D->FastIndex<Operation>(*Ip, R))
            FEATHER_TAIL_NEXT(Ip + 1);
        D->ResumeIp = Ip + 1;
        D->MemberSlow(*Ip);
        FEATHER_TAIL_RESUME();
    }

    template <Op Operation>
    static FEATHER_NOINLINE std::uint64_t OpIndex(Vm::Dispatch* D, const Instruction* Ip, VmValue* R, const VmValue* K)
    {
        const auto& I = *Ip;
        const auto Receiver = R[I.BC.B];
        const auto Key = R[I.BC.C];
        if (!Receiver.IsScriptObject() || !Key.IsNumber()) [[unlikely]]
            FEATHER_MUSTTAIL return SlowIndex<Operation>(D, Ip, R, K);
        auto& Object = *Receiver.AsScriptObject();
        if (!Object.IsArray()) [[unlikely]]
            FEATHER_MUSTTAIL return SlowIndex<Operation>(D, Ip, R, K);
        double Number = Key.AsNumber();
        if constexpr (Operation == Op::GetIndexOffset)
            Number += std::bit_cast<std::int8_t>(I.Flags);
        const auto Index = static_cast<std::size_t>(Number);
        if (Number < 0 || Index >= Object.Elements().Size || static_cast<double>(Index) != Number) [[unlikely]]
            FEATHER_MUSTTAIL return SlowIndex<Operation>(D, Ip, R, K);
        if constexpr (Operation == Op::SetIndex)
        {
            const auto Val = R[I.A];
            if (Val.IsRaised() || Object.NeedsWriteBarrier(Val) ||
                (Object.ElementMask != UINT8_MAX && !(Object.ElementMask & TypeBit(Val.ValueTypeTag()))) ||
                (Object.Elements().StoreMask != Object.ElementMask &&
                 !(Object.Elements().StoreMask & TypeBit(Val.ValueTypeTag())))) [[unlikely]]
                FEATHER_MUSTTAIL return SlowIndex<Operation>(D, Ip, R, K);
            Object.Elements().Set(Index, Val);
        }
        else
        {
            const auto V = Object.Elements().Get(Index);
            if (V.IsRaised()) [[unlikely]]
                FEATHER_MUSTTAIL return SlowIndex<Operation>(D, Ip, R, K);
            R[I.A] = V;
        }
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t SlowSetFieldBarrier(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                              const VmValue* K)
    {
        auto& Object = *R[Ip->BC.B].AsScriptObject();
        Object.WriteBarrier(R[Ip->A]);
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpGetField(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                     const VmValue* K)
    {
        const auto& I = *Ip;
        const auto Receiver = R[I.BC.B];
        const auto& Fields = D->Context->ShapeCache;
        if (Receiver.IsScriptObject() && !Fields.empty()) [[likely]]
        {
            const auto& Cache = Fields[static_cast<std::uint32_t>(Ip - D->Context->Code)];
            auto& Object = *Receiver.AsScriptObject();
            if (Cache.Shape && Object.Shape == Cache.Shape) [[likely]]
            {
                auto* Slot = reinterpret_cast<std::byte*>(Object.Slots()) + Cache.Index;
                const auto V = ReadStorage(Slot, Cache.FieldKind);
                if (V.IsRaised()) [[unlikely]]
                    FEATHER_MUSTTAIL return SlowMember(D, Ip, R, K);
                R[I.A] = V;
                FEATHER_TAIL_NEXT(Ip + 1);
            }
        }
        FEATHER_MUSTTAIL return SlowMember(D, Ip, R, K);
    }

    static FEATHER_NOINLINE std::uint64_t OpSetField(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                     const VmValue* K)
    {
        const auto& I = *Ip;
        const auto Receiver = R[I.BC.B];
        const auto& Fields = D->Context->ShapeCache;
        if (Receiver.IsScriptObject() && !Fields.empty()) [[likely]]
        {
            const auto& Cache = Fields[static_cast<std::uint32_t>(Ip - D->Context->Code)];
            auto& Object = *Receiver.AsScriptObject();
            if (Cache.Shape && Object.Shape == Cache.Shape) [[likely]]
            {
                const auto Input = R[I.A];
                const auto Type = Input.ValueTypeTag();
                if (!Input.IsRaised() && (Cache.AcceptedTypes & TypeBit(Type))) [[likely]]
                {
                    auto* Slot = reinterpret_cast<std::byte*>(Object.Slots()) + Cache.Index;
                    WriteStorage(Slot, Cache.FieldKind, Input);
                    if (Object.NeedsWriteBarrier(Input)) [[unlikely]]
                        FEATHER_MUSTTAIL return SlowSetFieldBarrier(D, Ip, R, K);
                    FEATHER_TAIL_NEXT(Ip + 1);
                }
            }
        }
        FEATHER_MUSTTAIL return SlowMember(D, Ip, R, K);
    }

    static FEATHER_NOINLINE void ResolveNativeSlow(Vm::Dispatch* D, VmValue Receiver, VmValue Key,
                                                   Codegen::ExportSite& Site)
    {
        auto* Native = Receiver.AsNativeObject();
        if (NativeModuleBuilder::IsNamespace(*Native))
        {
            if (auto* Member = Native->FindDataMember(std::string(Key.AsString())))
            {
                auto Target = D->Machine.ImportValue(*Member);
                if (!Target.IsRaised())
                    Site = {Receiver, Target};
            }
        }
        else if (Native->GetRepresentedClass() != nullptr)
        {
            auto Member = Native->GetMember(Value::String(std::string(Key.AsString())));
            if (!Member.IsError())
            {
                auto Target = D->Machine.ImportValue(Member);
                if (!Target.IsRaised())
                    Site = {Receiver, Target};
            }
        }
    }

    static FEATHER_NOINLINE std::uint64_t OpResolveNative(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                          const VmValue* K)
    {
        D->Fetched = Ip;
        const auto& I = *Ip;
        auto Receiver = D->Checked(R[I.BC.B]);
        auto& Site = D->Context->ExportSites[static_cast<std::uint32_t>(Ip - D->Context->Code)];
        if (Receiver.IsNativeObject() && Site.Namespace.Bits != Receiver.Bits)
            ResolveNativeSlow(D, Receiver, K[I.BC.C], Site);
        if (!Site.Namespace.IsNull() && Site.Namespace.Bits == Receiver.Bits)
        {
            R[I.A] = VmValue::Null();
            R[I.A + 1] = Site.Callable;
            FEATHER_TAIL_NEXT(Ip + 1);
        }
        auto Lookup = I;
        Lookup.Code = Op::ResolveMethod;
        D->ResumeIp = Ip + 1;
        D->MemberSlow(Lookup);
        FEATHER_TAIL_RESUME();
    }

    static FEATHER_NOINLINE std::uint64_t SlowLoadImport(Vm::Dispatch* D, const Instruction* Ip, VmValue*,
                                                         const VmValue*)
    {
        D->Fetched = Ip;
        D->Raise(Value::Error("module function is not initialized"));
    }

    static FEATHER_NOINLINE std::uint64_t OpLoadImport(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                       const VmValue* K)
    {
        const auto V = D->Context->Imports[Ip->Bx];
        if (V.IsNull()) [[unlikely]]
            FEATHER_TAIL_SLOW(SlowIdLoadImport);
        R[Ip->A] = V;
        FEATHER_TAIL_NEXT(Ip + 1);
    }

    static FEATHER_NOINLINE std::uint64_t OpResolveMethod(Vm::Dispatch* D, const Instruction* Ip, VmValue* R,
                                                          const VmValue* K)
    {
        const auto& I = *Ip;
        const auto Receiver = R[I.BC.B];
        const auto& Methods = D->Context->MethodCache;
        if (Receiver.IsScriptObject() && !Methods.empty()) [[likely]]
        {
            const auto& Cache = Methods[static_cast<std::uint32_t>(Ip - D->Context->Code)];
            auto& Object = *Receiver.AsScriptObject();
            VmValue Target;
            if (Object.Shape)
                Target = FindCachedMethod(Cache, Object.Shape->MethodKey);
            else if (Object.IsArray())
                Target = FindCachedMethod(Cache, &ArrayMethodReceiver);
            if (!Target.IsNull()) [[likely]]
            {
                if (I.A + 1u != I.BC.B)
                    R[I.A + 1] = Receiver;
                R[I.A] = Target;
                FEATHER_TAIL_NEXT(Ip + 1);
            }
        }
        FEATHER_MUSTTAIL return SlowMember(D, Ip, R, K);
    }

    static constexpr std::array<Handler, 256> BuildTable() noexcept
    {
        std::array<Handler, 256> T{};
        for (auto& Entry : T)
            Entry = &SlowRare;
        auto Set = [&](Op Code, Handler Fn) { T[static_cast<std::uint8_t>(Code)] = Fn; };
        Set(Op::Move, &OpMove);
        Set(Op::LoadConst, &OpLoadConst);
        Set(Op::LoadNull, &OpLoadNull);
        Set(Op::LoadBool, &OpLoadBool);
        Set(Op::CheckType, &SlowCheckType);
        Set(Op::Cast, &SlowCheckType);
        Set(Op::GetGlobal, &OpGetGlobal);
        Set(Op::Mod, &SlowNumericBinary);
        Set(Op::BitAnd, &SlowNumericBinary);
        Set(Op::BitOr, &SlowNumericBinary);
        Set(Op::BitXor, &SlowNumericBinary);
        Set(Op::ShiftLeft, &SlowNumericBinary);
        Set(Op::ShiftRight, &SlowNumericBinary);
        Set(Op::NumBin, &OpNumBin);
        Set(Op::NumCmp, &OpNumCmp);
        Set(Op::ArrayAppend, &OpArrayAppend);
        Set(Op::IsBuiltinBuffer, &OpIsBuiltinBuffer);
        Set(Op::ConcatStrings, &OpConcatStrings);
        Set(Op::StringByteAt, &OpStringByteAt);
        Set(Op::CheckStringReceiver, &OpCheckStringReceiver);
        Set(Op::StringLength, &OpStringLength);
        Set(Op::ByteBufferLength, &OpByteBuffer);
        Set(Op::ByteBufferGet, &OpByteBuffer);
        Set(Op::ByteBufferSet, &OpByteBuffer);
        Set(Op::CallArrayMethod, &OpCallArrayMethod);
        Set(Op::CallStringMethod, &OpCallBuiltin);
        Set(Op::CallBufferMethod, &OpCallBuiltin);
        Set(Op::ArrayLength, &OpArrayLength);
        Set(Op::ArrayGet, &OpArrayGet);
        Set(Op::ArraySet, &OpArraySet);
        Set(Op::NumNeg, &OpNumNeg);
        Set(Op::ByteToNum, &OpByteToNum);
        Set(Op::CheckNonNull, &OpCheckNonNull);
        Set(Op::LoadSlot, &OpLoadSlot);
        Set(Op::StoreSlot, &OpStoreSlot);
        Set(Op::Add, &OpArithmetic<Op::Add>);
        Set(Op::Sub, &OpArithmetic<Op::Sub>);
        Set(Op::Mul, &OpArithmetic<Op::Mul>);
        Set(Op::Div, &OpArithmetic<Op::Div>);
        Set(Op::AddConst, &OpArithmetic<Op::AddConst>);
        Set(Op::SubConst, &OpArithmetic<Op::SubConst>);
        Set(Op::MulConst, &OpArithmetic<Op::MulConst>);
        Set(Op::LessEqual, &OpLess<true>);
        Set(Op::Less, &OpLess<false>);
        Set(Op::Equal, &OpEqual<false>);
        Set(Op::NotEqual, &OpEqual<true>);
        Set(Op::BranchLess, &OpBranchLess<false>);
        Set(Op::BranchLessConst, &OpBranchLess<true>);
        Set(Op::BranchEqual, &OpBranchEqual<false>);
        Set(Op::BranchNotEqual, &OpBranchEqual<true>);
        Set(Op::Jump, &OpJump);
        Set(Op::JumpIfFalse, &OpJumpIf<false>);
        Set(Op::JumpIfTrue, &OpJumpIf<true>);
        Set(Op::CallDirect, &OpCallDirect);
        Set(Op::CallScalar, &OpCallGeneric);
        Set(Op::CallVirtual, &OpCallGeneric);
        Set(Op::Call, &OpCallGeneric);
        Set(Op::CallGlobal, &OpCallGeneric);
        Set(Op::CallMethod, &OpCallGeneric);
        Set(Op::ReturnNull, &OpReturn);
        Set(Op::Return, &OpReturn);
        Set(Op::MinAssign, &OpMinAssign);
        Set(Op::IncrementBranchLessConst, &OpIncrementBranchLessConst);
        Set(Op::GetIndexOffset, &OpIndex<Op::GetIndexOffset>);
        Set(Op::GetIndex, &OpIndex<Op::GetIndex>);
        Set(Op::SetIndex, &OpIndex<Op::SetIndex>);
        Set(Op::GetField, &OpGetField);
        Set(Op::SetField, &OpSetField);
        Set(Op::ResolveNative, &OpResolveNative);
        Set(Op::LoadImport, &OpLoadImport);
        Set(Op::ResolveMethod, &OpResolveMethod);
        return T;
    }

#undef FEATHER_TAIL_NEXT
#undef FEATHER_TAIL_RESUME
#undef FEATHER_TAIL_SLOW
};

const std::array<Vm::Dispatch::TailOps::Handler, 4> Vm::Dispatch::TailOps::SlowTable = {
    &Vm::Dispatch::TailOps::SlowRaiseRegA,
    &Vm::Dispatch::TailOps::SlowRaiseRegB,
    &Vm::Dispatch::TailOps::SlowNoMembers,
    &Vm::Dispatch::TailOps::SlowLoadImport,
};

const std::array<Vm::Dispatch::TailOps::Handler, 256> Vm::Dispatch::TailOps::Table =
    Vm::Dispatch::TailOps::BuildTable();

Value Vm::Dispatch::RunTailCall(bool OuterRun)
{
    TailOuterRun = OuterRun;
    const Instruction* Ip = ResumeIp;
    if (Machine.CollectionPending) [[unlikely]]
    {
        Fetched = Ip;
        Current->SavedIp = Ip + 1;
        Machine.CollectGarbageIfSafe();
    }
    TailOps::Table[static_cast<std::uint8_t>(Ip->Code)](this, Ip, R, Context->Constants);
    return std::move(TailResult);
}
#endif

template <bool SingleStep, bool UseNative> Value Vm::Dispatch::Run(bool OuterRun, FeatherStepResult* Step)
{
    if (!Context->Code)
    {
        if constexpr (!UseNative)
            throw std::runtime_error(
                "bytecode-free .fnc cannot run in interpreter/debugger mode; recompile with --keep-bytecode");
#if FEATHER_ENABLE_CODEGEN
        else if (!HasNative(*Context))
            throw std::runtime_error(
                "bytecode-free .fnc cannot run without AOT native entry; recompile with --keep-bytecode");
#endif
    }
    bool Stepped = false;
#if FEATHER_ENABLE_CODEGEN
    bool ResumeCold = false;
#endif
    const bool UnlimitedBudget = Machine.InstructionsRemaining == std::numeric_limits<std::size_t>::max();
#if FEATHER_ENABLE_DEBUGGER
    const bool ObserveDispatch = !UnlimitedBudget || (Machine.DebugController && Machine.DebugCallbackSuppression == 0);
#else
    const bool ObserveDispatch = !UnlimitedBudget;
#endif
#if FEATHER_HAS_MUSTTAIL
    if constexpr (!SingleStep && !UseNative)
    {
        if (!ObserveDispatch)
            return RunTailCall(OuterRun);
    }
#endif
    // A budget or debugger observes every instruction. Otherwise poll the VM's live collection flag directly.
    const bool& Poll = ObserveDispatch ? ObserveDispatch : Machine.CollectionPending;
ResumeFrame:
    if (!Context->Code)
    {
        if constexpr (!UseNative)
            throw std::runtime_error(
                "bytecode-free .fnc cannot run in interpreter/debugger mode; recompile with --keep-bytecode");
#if FEATHER_ENABLE_CODEGEN
        else if (!HasNative(*Context))
            throw std::runtime_error(
                "bytecode-free .fnc cannot run without AOT native entry; recompile with --keep-bytecode");
#endif
    }
    if constexpr (SingleStep)
    {
        if (Stepped)
        {
            *Step = {static_cast<uint32_t>(ResumeIp - Context->Code), FeatherContinue, 0};
            return {};
        }
        Stepped = true;
    }
    const auto* Ip = ResumeIp;
#if FEATHER_ENABLE_CODEGEN
    bool Compiled = UseNative && HasNative(*Context);
    FeatherNativeActivation Activation{this,
                                       static_cast<uint32_t>(std::min<size_t>(FrameStack::Limit - Frames.size(), 64u))};
#endif
#if FEATHER_ENABLE_JIT
    auto Warm = [&]
    {
        if (UseNative && !Compiled)
            Compiled = Machine.Lifetime->Jit.Warm(*Context, &Machine.CollectionPending) != nullptr;
    };
    if constexpr (UseNative)
    {
        if (Ip == Context->Code)
            Warm();
    }
#endif
    auto* Registers = R;
    const auto* Constants = Context->Constants;
    const auto& Runtime = *Context;
#if FEATHER_ENABLE_CODEGEN
    if (ResumeCold)
    {
        ResumeCold = false;
        Fetched = Ip;
        Current->SavedIp = Ip + 1;
        Machine.MaybeCollectGarbage();
        goto InterpretSite;
    }
#endif
    for (;;)
    {
        Fetched = Ip;
        if (Poll) [[unlikely]]
            Observe(UnlimitedBudget);
#if FEATHER_ENABLE_CODEGEN
        if constexpr (UseNative)
        {
            if (Compiled && (!Machine.CollectionPending || !Runtime.Code) &&
                Runtime.NativeEntries[Runtime.Code ? SitePc() : 0u])
            {
                const auto Exit = RunNative(Activation, Runtime.Code ? SitePc() : 0u);
                if (Exit == FEATHER_NATIVE_TAIL_EXIT)
                {
                    ResumeCold = false;
                    NativeTail = false;
                    goto ResumeFrame;
                }
                if (Exit == FEATHER_NATIVE_RETURN_EXIT)
                {
                    auto Returned = ReturnNativeValue(VmValue{Activation.ReturnValue});
                    auto& Finished = Leave(Returned);
                    if (Frames.empty())
                    {
                        if constexpr (SingleStep)
                        {
                            if (Finished.Flags & Frame::SlowReturnMask)
                                ReleaseExtras(Finished, 1);
                            *Step = {0, FeatherReturned, Returned.Bits};
                            return {};
                        }
                        return FinishRun(Finished, Returned, OuterRun);
                    }
                    goto ResumeFrame;
                }
                if (Exit == FEATHER_NATIVE_TRANSFER)
                {
                    if (Execution.NativeException)
                        std::rethrow_exception(std::exchange(Execution.NativeException, {}));
                    ResumeCold = !NativeTail;
                    NativeTail = false;
                    goto ResumeFrame;
                }
                if (!Runtime.Code)
                    throw std::runtime_error(
                        "bytecode-free .fnc attempted interpreter fallback; recompile with --keep-bytecode");
                Registers = R;
                // Interpret the missed PC through normal dispatch so FastIndex and the VM site caches stay in play.
                Fetched = Ip = Runtime.Code + Exit;
                Current->SavedIp = Ip + 1;
                if (!Machine.CollectionPending && (Ip->Code == Op::Return || Ip->Code == Op::ReturnNull))
                {
                    auto Returned = ReturnValue(*Ip);
                    auto& Finished = Leave(Returned);
                    if (Frames.empty())
                    {
                        if constexpr (SingleStep)
                        {
                            if (Finished.Flags & Frame::SlowReturnMask)
                                ReleaseExtras(Finished, 1);
                            *Step = {0, FeatherReturned, Returned.Bits};
                            return {};
                        }
                        return FinishRun(Finished, Returned, OuterRun);
                    }
                    goto ResumeFrame;
                }
                if (Ip->Code != Op::Return && Ip->Code != Op::ReturnNull &&
                    Codegen::FallbackStats::Track(IsAotFunction(&Runtime))) [[unlikely]]
                    Codegen::FallbackStats::Instance().RecordDeoptExit(Ip->Code);
                Machine.MaybeCollectGarbage();
            }
        }
    InterpretSite:
#endif
        if (!Runtime.Code)
            throw std::runtime_error(
                "bytecode-free .fnc cannot run in interpreter/debugger mode; recompile with --keep-bytecode");
        const auto& I = *Ip++;
        const auto Instruction = I.Code;
#if FEATHER_ENABLE_CODEGEN
        if (Codegen::FallbackStats::Track(IsAotFunction(&Runtime))) [[unlikely]]
            Codegen::FallbackStats::Instance().RecordInterpreted(Instruction);
#endif
        switch (Instruction)
        {
        case Op::Move:
            Registers[I.A] = Checked(Registers[I.BC.B]);
            break;
        case Op::LoadConst:
            Registers[I.A] = Constants[I.Bx];
            break;
        case Op::LoadNull:
            Registers[I.A] = VmValue::Null();
            break;
        case Op::LoadBool:
            Registers[I.A] = VmValue::FromBool(I.BC.B != 0);
            break;
        case Op::CheckType:
        case Op::Cast:
        {
            auto Input = Checked(Registers[I.A]);
            auto& Guard = Runtime.TypeGuards[I.Bx];
            auto* Env = Guard.Open ? FrameTypeEnvironment(*Current, Registers) : nullptr;
            if (MatchesGuard(Guard, Input, Env))
                break;
            Rare(I);
            break;
        }
        case Op::GetGlobal:
        {
            auto& Cache = Runtime.GlobalCache;
            if (Cache.empty() || !Cache[SitePc()])
            {
                Rare(I);
                break;
            }
            Registers[I.A] = Checked(*Cache[SitePc()]);
            break;
        }
        case Op::Mod:
        case Op::BitAnd:
        case Op::BitOr:
        case Op::BitXor:
        case Op::ShiftLeft:
        case Op::ShiftRight:
        {
            auto L = Checked(Registers[I.BC.B]);
            auto R = Checked(Registers[I.BC.C]);
            auto Result = NumericBinary(L.Bits, R.Bits, static_cast<unsigned>(Instruction));
            if (Result == UINT64_MAX)
                Raise(Value::Error("invalid operands"));
            Registers[I.A] = VmValue{Result};
            break;
        }
        case Op::NumBin:
        {
            auto O = static_cast<Op>(I.Flags);
            double L = Registers[I.BC.B].AsNumber(), R = Registers[I.BC.C].AsNumber();
            Registers[I.A] =
                O >= Op::Mod ? VmValue{IntegerOrModulo(L, R, O)} : VmValue::FromNumber(ArithmeticResult(O, L, R));
            break;
        }
        case Op::NumCmp:
        {
            double L = Registers[I.BC.B].AsNumber(), R = Registers[I.BC.C].AsNumber();
            auto O = static_cast<Op>(I.Flags);
            Registers[I.A] = VmValue::FromBool(O == Op::Equal      ? L == R
                                               : O == Op::NotEqual ? L != R
                                               : O == Op::Less     ? L < R
                                                                   : L <= R);
            break;
        }
        case Op::ArrayAppend:
        {
            auto& Array = *Registers[I.A].AsScriptObject();
            auto Value = Checked(Registers[I.BC.B]);
            if (!(I.Flags & Instruction::Proven) && !Array.AcceptsElement(Value))
                Raise(Value::Error("invalid array element"));
            Array.CommitArrayAppend(Value);
            break;
        }
        case Op::IsBuiltinBuffer:
        {
            auto Self = Checked(Registers[I.BC.B]);
            Registers[I.A] =
                VmValue::FromBool(Self.IsNativeObject() && Self.NativeBox()->Memory == VmNativeBox::MemoryKind::Buffer);
            break;
        }
        case Op::ConcatStrings:
            Registers[I.A] = Machine.ConcatStrings(Registers + I.BC.B, I.BC.C);
            break;
        case Op::StringByteAt:
            ReadStringByte(I);
            break;
        case Op::CheckStringReceiver:
            if (!Checked(Registers[I.A]).IsString())
                Raise(Value::Error("value has no members"), DebugErrorOrigin::Operation);
            break;
        case Op::StringLength:
            Registers[I.A] = VmValue::FromNumberRaw(double(Registers[I.BC.B].StringBox()->Length));
            break;
        case Op::ByteBufferLength:
        case Op::ByteBufferGet:
        case Op::ByteBufferSet:
        {
            auto Self = Checked(Registers[I.BC.B]);
            auto* Buffer = Self.IsNativeObject() ? Self.NativeBox()->GetBuffer() : nullptr;
            if (!Buffer && Instruction == Op::ByteBufferLength)
            {
                auto Lookup = I;
                Lookup.Code = Op::GetField;
                ResumeIp = Ip;
                MemberSlow(Lookup);
                goto ResumeFrame;
            }
            if (!Buffer)
                Raise(Value::Error("value has no members"), DebugErrorOrigin::Operation);
            if (Instruction == Op::ByteBufferLength)
            {
                Registers[I.A] = VmValue::FromNumberRaw(double(Buffer->Size));
                break;
            }
            auto Integer = [&](VmValue V, size_t Limit)
            {
                Checked(V);
                double N = V.NumericValue();
                if (!V.IsNumeric() || !(N >= 0 && N <= double(Limit)) || std::trunc(N) != N)
                    Raise(Value::Error("ByteBuffer integer out of range"), DebugErrorOrigin::FunctionReturn);
                return size_t(N);
            };
            auto Index = Integer(Registers[I.BC.C], Buffer->Size);
            if (Index == Buffer->Size)
                Raise(Value::Error("ByteBuffer index out of bounds"), DebugErrorOrigin::FunctionReturn);
            if (Instruction == Op::ByteBufferGet)
                Registers[I.A] = VmValue::FromByte(static_cast<uint8_t>(Buffer->Data[Index]));
            else
            {
                auto Byte = char(Integer(Registers[I.A], 255));
                Buffer->Owner->WriteRange(Index, 1).front() = Byte;
            }
            break;
        }
        case Op::CallArrayMethod:
        {
            auto* Window = Registers + I.BC.B;
            auto& Array = *Window->AsScriptObject();
            auto Result =
                ScriptObject::ArrayMethod::Invoke(Array, ArrayMembers::Methods[I.BC.C], {Window + 1, I.Flags});
            Store(I.A, Result);
            break;
        }
        case Op::CallStringMethod:
        case Op::CallBufferMethod:
            CallBuiltin(I);
            break;
        case Op::ArrayLength:
            Registers[I.A] =
                VmValue::FromNumberRaw(static_cast<double>(Registers[I.BC.B].AsScriptObject()->Elements().Size));
            break;
        case Op::ArrayGet:
        case Op::ArraySet:
        {
            auto& Array = *Registers[I.BC.B].AsScriptObject();
            auto Key = Checked(Registers[I.BC.C]);
            auto Index = Key.IsNumeric() ? Array.GetArrayIndex(Key.NumericValue()) : std::nullopt;
            if (!Index)
                Raise(Value::Error("invalid array index"));
            if (Instruction == Op::ArrayGet)
                Registers[I.A] = Checked(Array.Elements().Get(*Index));
            else if (I.Flags & Instruction::Proven)
                Array.CommitArrayWrite(*Index, Checked(Registers[I.A]));
            else
                Checked(Array.SetArrayValue(*Index, Registers[I.A]));
            break;
        }
        case Op::NumNeg:
            Registers[I.A] = VmValue::FromNumber(-Registers[I.BC.B].AsNumber());
            break;
        case Op::ByteToNum:
            Registers[I.A] = VmValue::FromNumberRaw(Registers[I.BC.B].AsByte());
            break;
        case Op::CheckNonNull:
            // The verifier already proved a nullable class receiver.
            if (Registers[I.A].IsNull()) [[unlikely]]
                Raise(Value::Error("value has no members"), DebugErrorOrigin::Operation);
            break;
        case Op::LoadSlot:
        case Op::StoreSlot:
        {
            const auto Receiver = Registers[I.BC.B];
            if ((I.Flags & Instruction::CheckReceiver) && Receiver.IsNull()) [[unlikely]]
                Raise(Value::Error("value has no members"), DebugErrorOrigin::Operation);
            auto& Object = *Receiver.AsScriptObject();
            if (Instruction == Op::LoadSlot || (I.Flags & Instruction::Proven))
            {
                auto Field = Runtime.Fields[I.BC.C];
                if (Field.Offset == UINT32_MAX)
                    Field = Object.Shape->Locations[Runtime.Function->GetOwner()->FieldSlots[I.BC.C]];
                if (Instruction == Op::LoadSlot)
                    Registers[I.A] = Checked(Object.ReadSlot(Field));
                else
                    Object.WriteSlot(Field, Registers[I.A]);
            }
            else
            {
                const auto Slot = Runtime.Function->GetOwner()->FieldSlots[I.BC.C];
                auto Value = Checked(Registers[I.A]);
                Checked(Object.StoreClassSlot(Slot, Value));
#if FEATHER_ENABLE_CODEGEN
                RuntimeBridge::CacheSlot(Runtime, SitePc(), Object, Slot, Value);
#endif
            }
            break;
        }
        case Op::Add:
            Arithmetic<Op::Add>(I, Registers, Constants);
            break;
        case Op::Sub:
            Arithmetic<Op::Sub>(I, Registers, Constants);
            break;
        case Op::Mul:
            Arithmetic<Op::Mul>(I, Registers, Constants);
            break;
        case Op::Div:
            Arithmetic<Op::Div>(I, Registers, Constants);
            break;
        case Op::AddConst:
            Arithmetic<Op::AddConst>(I, Registers, Constants);
            break;
        case Op::SubConst:
            Arithmetic<Op::SubConst>(I, Registers, Constants);
            break;
        case Op::MulConst:
            Arithmetic<Op::MulConst>(I, Registers, Constants);
            break;
        case Op::LessEqual:
            Registers[I.A] = VmValue::FromBool(Less<true>(Registers[I.BC.B], Registers[I.BC.C]));
            break;
        case Op::Less:
            Registers[I.A] = VmValue::FromBool(Less(Registers[I.BC.B], Registers[I.BC.C]));
            break;
        case Op::Equal:
        case Op::NotEqual:
        {
            const auto& Left = Checked(Registers[I.BC.B]);
            Registers[I.A] =
                VmValue::FromBool(Left.Equals(Checked(Registers[I.BC.C])) != (Instruction == Op::NotEqual));
            break;
        }
        case Op::BranchLess:
        case Op::BranchLessConst:
        {
            const auto& Right = Instruction == Op::BranchLessConst ? Constants[I.BC.B] : Registers[I.BC.B];
            const bool Taken =
                I.Flags & Instruction::Inclusive ? Less<true>(Registers[I.A], Right) : Less(Registers[I.A], Right);
            if (Taken != bool(I.Flags & Instruction::Invert))
                Ip += std::bit_cast<std::int16_t>(I.BC.C);
            break;
        }
        case Op::BranchEqual:
        case Op::BranchNotEqual:
        {
            const auto& Left = Registers[I.A];
            const auto& Right = Registers[I.BC.B];
            bool Equal;
            if (Left.IsBool() && Right.IsBool())
                Equal = Left.AsBool() == Right.AsBool();
            else if (Left.IsNumber() && Right.IsNumber())
                Equal = Left.AsNumber() == Right.AsNumber();
            else
            {
                Checked(Left);
                Equal = Left.Equals(Checked(Right));
            }
            if (Equal != ((Instruction == Op::BranchNotEqual) != bool(I.Flags & Instruction::Invert)))
                Ip += std::bit_cast<std::int16_t>(I.BC.C);
            break;
        }
        case Op::Jump:
            Ip += I.sBx;
            break;
        case Op::JumpIfFalse:
        case Op::JumpIfTrue:
            if (Checked(Registers[I.A]).IsTruthy() == (Instruction == Op::JumpIfTrue))
                Ip += I.sBx;
            break;
        case Op::CallDirect:
            // Verified local function constants are bound to script runtimes by BindConstants.
            EnterScript(I, *Constants[I.BC.B].NativeBox()->Script, {I.A, I.A, I.BC.C}, ObserveDispatch);
            goto ResumeFrame;
        case Op::CallScalar:
        case Op::CallVirtual:
        case Op::Call:
        case Op::CallGlobal:
        case Op::CallMethod:
        {
            const auto Window = ScriptCallWindow::Decode(I, Registers);
            const auto Callable = CallTarget(I, Window);
            if (Callable.IsNativeObject() && Callable.NativeBox()->Script)
            {
                EnterScript(I, *Callable.NativeBox()->Script, Window, ObserveDispatch);
                goto ResumeFrame;
            }
            if (Instruction == Op::CallMethod && TryArrayAdd(I))
                break;
            const auto Base = Current->LocalsBase + Window.Base;
            ResumeIp = Ip;
            const auto Action = I.Flags & Instruction::Discard ? Continuation::Discard : Continuation::Result;
            CallSlow(I, Base, Current->LocalsBase + Window.First, Window.Count, Action, Callable);
            goto ResumeFrame;
        }
        case Op::ReturnNull:
        case Op::Return:
        {
            auto Returned = ReturnValue(I);
            auto& Finished = Leave(Returned);
            if (Frames.empty())
            {
                if constexpr (SingleStep)
                {
                    if (Finished.Flags & Frame::SlowReturnMask)
                        ReleaseExtras(Finished, 1);
                    *Step = {0, FeatherReturned, Returned.Bits};
                    return {};
                }
                return FinishRun(Finished, Returned, OuterRun);
            }
            goto ResumeFrame;
        }
        case Op::MinAssign:
        {
            auto& Best = Registers[I.A];
            const auto& Candidate = Registers[I.BC.B];
            if (Best.IsNumber() && Candidate.IsNumber())
                Best = Candidate.AsNumber() < Best.AsNumber() ? Candidate : Best;
            else if (Less(Candidate, Best))
                Best = Candidate;
            break;
        }
        case Op::IncrementBranchLessConst:
        {
            auto& Counter = Registers[I.A];
            const auto& Limit = Constants[I.BC.B];
            if (!Counter.IsNumeric())
            {
                Checked(Counter);
                Raise(Value::Error("invalid operands"));
            }
            const double Next = Counter.NumericValue() + 1;
            if (Next < Limit.NumericValue())
            {
                Counter = VmValue::FromNumberRaw(Next); // The ordered comparison excludes NaN.
                Ip += std::bit_cast<std::int16_t>(I.BC.C);
            }
            else
                Counter = VmValue::FromNumber(Next);
            break;
        }
        case Op::GetIndexOffset:
            if (FastIndex<Op::GetIndexOffset>(I, Registers))
                break;
            ResumeIp = Ip;
            MemberSlow(I);
            goto ResumeFrame;
        case Op::GetIndex:
            if (FastIndex<Op::GetIndex>(I, Registers))
                break;
            ResumeIp = Ip;
            MemberSlow(I);
            goto ResumeFrame;
        case Op::SetIndex:
            if (FastIndex<Op::SetIndex>(I, Registers))
                break;
            ResumeIp = Ip;
            MemberSlow(I);
            goto ResumeFrame;
        case Op::GetField:
        case Op::SetField:
        {
            const auto& Receiver = Registers[I.BC.B];
            auto& Fields = Runtime.ShapeCache;
            if (Receiver.IsScriptObject() && !Fields.empty())
            {
                const auto& Cache = Fields[SitePc()];
                auto& Object = *Receiver.AsScriptObject();
                if (Cache.Shape && Object.Shape == Cache.Shape)
                {
                    auto* Slot = reinterpret_cast<std::byte*>(Object.Slots()) + Cache.Index;
                    if (Instruction == Op::GetField)
                    {
                        Registers[I.A] = Checked(ReadStorage(Slot, Cache.FieldKind));
                        break;
                    }
                    const auto Input = Registers[I.A];
                    const auto Type = Input.ValueTypeTag();
                    if (Cache.AcceptedTypes & TypeBit(Type))
                    {
                        WriteStorage(Slot, Cache.FieldKind, Checked(Input));
                        if (Type == ValueType::Object || Type == ValueType::String)
                            Object.WriteBarrier(Input);
                        break;
                    }
                }
            }
            ResumeIp = Ip;
            MemberSlow(I);
            goto ResumeFrame;
        }
        case Op::ResolveNative:
        {
            auto Receiver = Checked(Registers[I.BC.B]);
            auto& Site = Runtime.ExportSites[SitePc()];
            if (Receiver.IsNativeObject() && Site.Namespace.Bits != Receiver.Bits)
            {
                auto* Native = Receiver.AsNativeObject();
                if (NativeModuleBuilder::IsNamespace(*Native))
                {
                    if (auto* Member = Native->FindDataMember(std::string(Constants[I.BC.C].AsString())))
                    {
                        auto Target = Machine.ImportValue(*Member);
                        if (!Target.IsRaised())
                            Site = {Receiver, Target};
                    }
                }
                else if (Native->GetRepresentedClass() != nullptr)
                {
                    auto Member = Native->GetMember(Value::String(std::string(Constants[I.BC.C].AsString())));
                    if (!Member.IsError())
                    {
                        auto Target = Machine.ImportValue(Member);
                        if (!Target.IsRaised())
                            Site = {Receiver, Target};
                    }
                }
            }
            if (!Site.Namespace.IsNull() && Site.Namespace.Bits == Receiver.Bits)
            {
                Registers[I.A] = VmValue::Null();
                Registers[I.A + 1] = Site.Callable;
                break;
            }
            auto Lookup = I;
            Lookup.Code = Op::ResolveMethod;
            ResumeIp = Ip;
            MemberSlow(Lookup);
            goto ResumeFrame;
        }
        case Op::LoadImport:
            if (Runtime.Imports[I.Bx].IsNull())
                Raise(Value::Error("module function is not initialized"));
            Registers[I.A] = Runtime.Imports[I.Bx];
            break;
        case Op::ResolveMethod:
        {
            const auto& Receiver = Registers[I.BC.B];
            auto& Methods = Runtime.MethodCache;
            if (Receiver.IsScriptObject() && !Methods.empty())
            {
                const auto& Cache = Methods[SitePc()];
                auto& Object = *Receiver.AsScriptObject();
                VmValue Target;
                if (Object.Shape)
                {
                    Target = FindCachedMethod(Cache, Object.Shape->MethodKey);
                }
                else if (Object.IsArray())
                    Target = FindCachedMethod(Cache, &ArrayMethodReceiver);
                if (!Target.IsNull())
                {
                    if (I.A + 1u != I.BC.B)
                        Registers[I.A + 1] = Receiver;
                    Registers[I.A] = Target;
                    break;
                }
            }
            ResumeIp = Ip;
            MemberSlow(I);
            goto ResumeFrame;
        }
        default:
            Rare(I);
            break;
        }
        if constexpr (SingleStep)
        {
            ResumeIp = Ip;
            goto ResumeFrame;
        }
#if FEATHER_ENABLE_JIT
        if constexpr (UseNative)
        {
            if (Ip <= Fetched)
                Warm();
        }
#endif
    }
}

#endif
#if FEATHER_ENABLE_CODEGEN
void RuntimeBridge::CacheSlot(const FunctionRuntime& Runtime, unsigned Pc, ScriptObject& Object, unsigned Slot,
                              VmValue Value)
{
    // Class shapes are unique to an immutable, reified instance layout.
    if (!Runtime.ShapeCache.empty() && Object.Shape)
    {
        auto* Contract = Object.Shape->Class->Fields[Slot];
        auto& Site = Runtime.ShapeCache[Pc];
        if (Site.Shape != Object.Shape)
        {
            auto Mask = Contract->Kind == TypeKind::Primitive || Contract->Kind == TypeKind::Dynamic
                            ? PrimitiveTypeMask(Contract->Name)
                            : 0;
            Site = {Object.Shape, Slot, static_cast<uint8_t>(Mask)};
        }
        if (Value.IsNull())
            Site.AcceptedTypes |= TypeBit(ValueType::Null);
        if (Value.IsScriptObject())
        {
            auto& Input = *Value.AsScriptObject();
            auto* Actual = Input.GetTypeDescriptor();
            if (Actual && (Actual == Contract || &Actual->Base() == Contract ||
                           (Contract->Kind == TypeKind::DeclRef && Contract->Owner &&
                            StableLocalClass(*Contract->Owner, Contract->Name, Input))))
                Site.AcceptedInstance = Actual;
        }
    }
}

void RuntimeBridge::SetStorageHint(ScriptObject& Object, uint32_t Hint)
{
    auto Kind = static_cast<StorageKind>(Hint);
    if (Kind != StorageKind::Runtime && Object.ElementMask == UINT8_MAX)
    {
        Object.Elements().Kind = Kind;
        Object.Elements().StoreMask = TypeBit(Kind == StorageKind::Bool8     ? ValueType::Bool
                                              : Kind == StorageKind::Float64 ? ValueType::Number
                                                                             : ValueType::Byte);
    }
}

static_assert(sizeof(Instruction) == sizeof(uint64_t));

static Instruction ResolveInstruction(const FeatherNativeActivation* A, const FunctionRuntime& Fn, uint32_t Pc) noexcept
{
    if (!Fn.Body->Code.empty() && Pc < Fn.Body->Code.size())
        return Fn.Code[Pc];
    return A ? std::bit_cast<Instruction>(A->EncodedInst) : Instruction{};
}

uint64_t RuntimeBridge::ClosurePrototype(FeatherNativeActivation* A, uint32_t Function, uint32_t Pc, uint32_t Target,
                                         const void* Hidden, uint64_t Self) noexcept
{
    if (!A || !A->Context)
        return UINT64_MAX;
    auto& D = *static_cast<Vm::Dispatch*>(A->Context);
    try
    {
        const auto& Fn = *ActiveConstants(A)[Function].NativeBox()->Script;
        const auto I = ResolveInstruction(A, Fn, Pc);
        auto* Env = static_cast<const TypeDescriptor*>(Hidden);
        if (!Env && VmValue{Self}.IsScriptObject())
            Env = VmValue{Self}.AsScriptObject()->GetTypeDescriptor();
        auto Type = D.Machine.BindType(*Fn.Function->GetOwner(), static_cast<TypeId>(I.Bx), Env);
        auto Literal = std::static_pointer_cast<FunctionObject>(ActiveConstants(A)[Target].NativeBox()->Object);
        auto& Cache = Literal->Runtime.ClosurePrototypes;
        if (auto It = Cache.find(Type); It != Cache.end())
            return It->second.Bits;
        std::vector<VmValue> Empty(Literal->GetBody().CaptureCount);
        auto Prototype = D.Machine.MakeClosure(Literal, Empty, Type);
        Cache.emplace(Type, Prototype);
        return Prototype.Bits;
    }
    catch (...)
    {
        D.Execution.AllocationException = std::current_exception();
        return UINT64_MAX;
    }
}

uint64_t RuntimeBridge::MaterializeClosure(FeatherNativeActivation* A, uint32_t Target, const uint64_t* Captures,
                                           const void* Env) noexcept
{
    auto& D = *static_cast<Vm::Dispatch*>(A->Context);
    try
    {
        auto Function = std::static_pointer_cast<FunctionObject>(ActiveConstants(A)[Target].NativeBox()->Object);
        auto Count = Function->GetBody().CaptureCount;
        return D.Machine
            .MakeClosure(std::move(Function), {reinterpret_cast<const VmValue*>(Captures), Count},
                         static_cast<const TypeDescriptor*>(Env))
            .Bits;
    }
    catch (...)
    {
        D.Execution.AllocationException = std::current_exception();
        return UINT64_MAX;
    }
}

uint32_t RuntimeBridge::TryGrowArray(FeatherNativeActivation* A, uint64_t Owner) noexcept
{
    if (!A || !A->Context)
        return 0;
    const auto Ok = WithNativeRoots(
        A, &Owner, 1,
        [&](Vm& Machine) -> uint64_t
        {
            Machine.MaybeCollectGarbage();
            if (Machine.CollectionPending)
                return 0;
            VmValue{Owner}.AsScriptObject()->GrowArray();
            return 1;
        });
    if (Ok != 1 && Codegen::FallbackStats::Enabled()) [[unlikely]]
        Codegen::FallbackStats::Instance().RecordTryGrowArrayMiss();
    return Ok == 1 ? 1u : 0u;
}

uint32_t RuntimeBridge::Poll(FeatherNativeActivation* A) noexcept
{
    if (!A || !A->Context)
        return 0;
    return WithNativeRoots(A,
                           [](Vm& Machine) -> uint64_t
                           {
                               Machine.MaybeCollectGarbage();
                               return !Machine.CollectionPending;
                           }) == 1;
}

uint64_t RuntimeBridge::ArrayOp(uint32_t Index, uint64_t Self, uint64_t First, uint64_t Second) noexcept
{
    const auto& Method = ArrayMembers::Methods[Index];
    auto& Array = *VmValue{Self}.AsScriptObject();
    const VmValue Args[] = {{First}, {Second}};
    const size_t Count = First == UINT64_MAX ? 0 : Second == UINT64_MAX ? 1 : 2;
    // A native value can re-enter the VM during a contract check. Resume
    // the original call with published roots before checking that value.
    if (!Array.ElementMask && Method.ChecksElement(Count) && Args[Count - 1].IsNativeObject())
        return UINT64_MAX;
    try
    {
        auto Result = ScriptObject::ArrayMethod::Invoke(Array, Method, {Args, Count});
        return Result.IsRaised() ? UINT64_MAX : Result.Bits;
    }
    catch (...)
    {
        return UINT64_MAX; // Resume before the operation to report the failure.
    }
}

static uint64_t FailNativeErrorValue(FeatherNativeActivation* A, Vm& Machine, const FunctionRuntime& Fn, uint32_t Pc,
                                     VmValue Raised)
{
    if (!IsAotFunction(&Fn))
        return UINT64_MAX;
    VmValue Plain = Raised.IsRaised() ? VmValue::FromNative(Raised.NativeBox()) : Raised;
    RuntimeBridge::RecordErrorOrigin(Machine, Fn, Pc, Plain);
    A->PendingError = Plain.Bits;
    return FEATHER_NATIVE_ERROR;
}

static uint64_t FailNativeError(FeatherNativeActivation* A, Vm& Machine, const FunctionRuntime& Fn, uint32_t Pc,
                                const Value& ErrValue)
{
    return FailNativeErrorValue(A, Machine, Fn, Pc, Machine.ImportValue(ErrValue));
}

uint64_t RuntimeBridge::WorkerOp(FeatherNativeActivation* A, uint32_t Function, uint32_t Pc, const void* Hidden,
                                 const uint64_t* Operands, uint32_t Hint) noexcept
{
    if (!A || !A->Context)
        return UINT64_MAX;
    auto& D = *static_cast<Vm::Dispatch*>(A->Context);
    auto* FnPtr = ActiveConstants(A)[Function].NativeBox()->Script;
    const auto& Fn = *FnPtr;
    const auto I = ResolveInstruction(A, Fn, Pc);
    auto FillShapeCache = [&](Vm& Machine, ScriptObject& Object, std::string_view Name, VmValue Stored, bool IsSet)
    {
        if (!Object.Shape || Object.IsArray() || FnPtr->ShapeCache.empty() || Pc >= FnPtr->ShapeCache.size())
            return;
        auto Found = Object.Shape->FieldSlots.find(Name);
        if (Found == Object.Shape->FieldSlots.end())
            return;
        auto* Owner = Object.GetClassModule();
        auto Slot = Found->second;
        auto Field = Owner ? Object.Shape->Layout->Locations[Slot]
                           : FieldLocation{Slot * unsigned(sizeof(VmValue)), StorageKind::Boxed};
        auto& Cache = FnPtr->ShapeCache[Pc];
        Cache = {Object.Shape, Field.Offset, UINT8_MAX};
        Cache.FieldKind = Field.Kind;
        if (Owner)
        {
            const auto* Contract = Object.Shape->Class->Fields[Slot];
            const auto Type = Contract->Text();
            Cache.AcceptedTypes = PrimitiveTypeMask(Type);
            if (IsSet && !Cache.AcceptedTypes)
            {
                if (Machine.Accepts(*Contract, Value{}))
                    Cache.AcceptedTypes = TypeBit(ValueType::Null);
                if (Stored.IsScriptObject() && StableLocalClass(*Owner, Type, *Stored.AsScriptObject()))
                    Cache.AcceptedInstance = Stored.AsScriptObject()->GetTypeDescriptor();
            }
        }
    };
    const auto Result = WithNativeRoots(
        A,
        [&](Vm& Machine) -> uint64_t
        {
            if (I.Code == Op::IsBuiltinBuffer)
            {
                const VmValue Self{Operands[0]};
                if (Self.IsRaised())
                    return FailNativeErrorValue(A, Machine, Fn, Pc, Self);
                const bool IsBuf =
                    Self.IsNativeObject() && Self.NativeBox()->Memory == VmNativeBox::MemoryKind::Buffer;
                return VmValue::FromBool(IsBuf).Bits;
            }
            if (I.Code == Op::CallStringMethod && StringMembers::Methods[I.BC.C].IsQuery())
            {
                const VmValue Self{Operands[0]};
                if (Self.IsRaised())
                    return FailNativeErrorValue(A, Machine, Fn, Pc, Self);
                if (!Self.IsString())
                    return FailNativeError(A, Machine, Fn, Pc, Value::Error("value has no members"));
                ActiveRunGuard Guard(Machine.ActiveNativeCalls);
                std::array<Value, 8> Args;
                for (unsigned J = 0; J < I.Flags; ++J)
                {
                    const VmValue Arg{Operands[J + 1]};
                    if (Arg.IsRaised())
                        return FailNativeErrorValue(A, Machine, Fn, Pc, Arg);
                    Args[J] = Machine.ExportValue(Arg);
                }
                auto Res = StringMembers::Invoke(Machine, Machine.ExportValue(Self), StringMembers::Methods[I.BC.C],
                                                 std::span<const Value>(Args).first(I.Flags));
                return Res.IsError() ? FailNativeError(A, Machine, Fn, Pc, Res) : Machine.ImportValue(Res).Bits;
            }
            if (I.Code == Op::CallArrayMethod)
            {
                const VmValue Self{Operands[0]};
                if (Self.IsRaised())
                    return FailNativeErrorValue(A, Machine, Fn, Pc, Self);
                auto& Array = *Self.AsScriptObject();
                VmValue Args[2];
                for (unsigned J = 0; J < I.Flags; ++J)
                {
                    Args[J] = VmValue{Operands[J + 1]};
                    if (Args[J].IsRaised())
                        return FailNativeErrorValue(A, Machine, Fn, Pc, Args[J]);
                }
                auto Result = ScriptObject::ArrayMethod::Invoke(Array, ArrayMembers::Methods[I.BC.C], {Args, I.Flags});
                return Result.IsRaised() ? FailNativeErrorValue(A, Machine, Fn, Pc, Result) : Result.Bits;
            }
            if (I.Code == Op::LocalRef)
            {
                // Only physical frames have addressable homes.
                if (D.Context != &Fn)
                    return UINT64_MAX;
                auto Ref = D.BorrowLocal(I);
                A->TailReusable = false;
                return Ref.Bits;
            }
            if (I.Code == Op::ReadRef || I.Code == Op::WriteRef)
            {
                bool Write = I.Code == Op::WriteRef;
                const VmValue RefVal{Operands[Write]};
                if (RefVal.IsRaised())
                    return FailNativeErrorValue(A, Machine, Fn, Pc, RefVal);
                auto* Slot = LocalReference::Resolve(RefVal);
                if (!Slot)
                    throw std::runtime_error("byref requires a live local variable");
                if (Write)
                {
                    const VmValue Val{Operands[0]};
                    if (Val.IsRaised())
                        return FailNativeErrorValue(A, Machine, Fn, Pc, Val);
                    auto Stored = Slot->Store(Machine, Val);
                    return Stored.IsRaised() ? FailNativeErrorValue(A, Machine, Fn, Pc, Stored) : Val.Bits;
                }
                auto Loaded = Slot->Load(Machine);
                return Loaded.IsRaised() ? FailNativeErrorValue(A, Machine, Fn, Pc, Loaded) : Loaded.Bits;
            }
            if (I.Code == Op::StoreSlot || I.Code == Op::SetField)
            {
                const VmValue Self{Operands[0]}, Value{Operands[1]};
                if (Self.IsRaised())
                    return FailNativeErrorValue(A, Machine, Fn, Pc, Self);
                if (Value.IsRaised())
                    return FailNativeErrorValue(A, Machine, Fn, Pc, Value);
                if (I.Code == Op::StoreSlot)
                {
                    if (!Self.IsScriptObject())
                        return FailNativeError(A, Machine, Fn, Pc, Value::Error("value has no members"));
                    auto& Object = *Self.AsScriptObject();
                    auto Slot = Fn.Function->GetOwner()->FieldSlot(I.BC.C);
                    const auto* Contract = Object.Shape->Class->Fields.at(Slot);
                    if (!Machine.Accepts(*Contract, Machine.ExportValue(Value)))
                        return FailNativeError(A, Machine, Fn, Pc, Value::Error("expected " + Contract->Text()));
                    CacheSlot(Fn, Pc, Object, Slot, Value);
                    return Value.Bits; // The native barrier and store follow this check.
                }
                auto Key = Fn.Constants[I.BC.C];
                if (Self.IsNativeObject())
                {
                    ActiveRunGuard NativeGuard(Machine.ActiveNativeCalls);
                    auto Res = Self.AsNativeObject()->SetMember(Machine.ExportValue(Key), Machine.ExportValue(Value));
                    return Res.IsError() ? FailNativeError(A, Machine, Fn, Pc, Res) : Machine.ImportValue(Res).Bits;
                }
                if (!Self.IsScriptObject())
                    return FailNativeError(A, Machine, Fn, Pc, Value::Error("value has no members"));
                auto& Object = *Self.AsScriptObject();
                if (Object.IsArray())
                    return FailNativeError(A, Machine, Fn, Pc, Value::Error("array members are read-only"));
                if (Object.Shape && Object.Shape->Class && !Object.Shape->FieldSlots.contains(Key.AsString()))
                {
                    auto* Owner = Object.GetClassModule();
                    const std::string KeyStr(Key.AsString());
                    const bool Known = Owner && (Owner->Classes[Object.GetClassIndex()].Methods.contains(KeyStr) ||
                                                 Owner->Classes[Object.GetClassIndex()].StaticMethods.contains(KeyStr));
                    if (!Known && Owner)
                        if (auto* Hook = Machine.FindScriptMethod(Object, "meta:index_set"))
                        {
                            uint64_t CallWin[4] = {Hook->Bits, Self.Bits, Key.Bits, Value.Bits};
                            uint64_t HookRes = CallAny(A, Function, Pc, CallWin, 4, 0);
                            if (HookRes == FEATHER_NATIVE_ERROR || HookRes == UINT64_MAX)
                                return HookRes;
                            return Value.Bits;
                        }
                }
                auto Result = Object.SetFieldValue(ScriptObject::LookupKey(Key), Value);
                if (Result.IsRaised())
                    return FailNativeErrorValue(A, Machine, Fn, Pc, Result);
                FillShapeCache(Machine, Object, Key.AsString(), Result, true);
                return Result.Bits;
            }
            if (I.Code == Op::PublishDef)
            {
                const auto& Owner = *Fn.Function->GetOwner();
                const auto& Name = Owner.Constants[I.Bx].Text;
                (*FnPtr->Globals)[Name] = Fn.Constants[Owner.Bindings.at(Name).Target];
                return VmValue::NullTag;
            }
            if (I.Code == Op::SetGlobal || I.Code == Op::BindImport)
            {
                const VmValue Val{Operands[0]};
                if (Val.IsRaised())
                    return UINT64_MAX;
                const auto& Owner = *Fn.Function->GetOwner();
                const auto& Name = Owner.Constants[I.Bx].Text;
                if (I.Code == Op::BindImport)
                {
                    Machine.BindImport(Owner, Name, Val);
                }
                auto& Slot = (*FnPtr->Globals)[Name];
                Slot = Val;
                if (!FnPtr->GlobalCache.empty() && Pc < FnPtr->GlobalCache.size())
                    FnPtr->GlobalCache[Pc] = &Slot;
                return VmValue::NullTag;
            }
            if (I.Code == Op::ToByte)
            {
                const VmValue Input{Operands[0]};
                if (Input.IsRaised())
                    return FailNativeErrorValue(A, Machine, Fn, Pc, Input);
                if (!Input.IsNumeric())
                    return FailNativeError(A, Machine, Fn, Pc, Value::Error("invalid operands"));
                try
                {
                    return Machine.ImportValue(Value::Byte(Input.NumericValue())).Bits;
                }
                catch (const std::invalid_argument& E)
                {
                    return FailNativeError(A, Machine, Fn, Pc, Value::Error(E.what()));
                }
            }
            Machine.MaybeCollectGarbage();
            if (I.Code == Op::MakeError)
            {
                const VmValue Message{Operands[0]};
                if (Message.IsRaised() || !Message.IsString())
                    return UINT64_MAX;
                return Machine
                    .ImportValue(Value::FromObject(std::make_shared<ErrorObject>(std::string(Message.AsString()))))
                    .Bits;
            }
            if (I.Code == Op::MakeCallback)
            {
#ifdef FEATHER_ENABLE_FFI
                const VmValue Target{Operands[0]};
                if (Target.IsRaised())
                    return FailNativeErrorValue(A, Machine, Fn, Pc, Target);
                const auto& Expected = Fn.Constants[I.Bx].AsString();
                auto Res = Foreign::CallbackAddress(Machine, Machine.ExportValue(Target), Expected);
                return Res.IsError() ? FailNativeError(A, Machine, Fn, Pc, Res) : Machine.ImportValue(Res).Bits;
#else
                return FailNativeError(A, Machine, Fn, Pc, Value::Error("FFI is disabled"));
#endif
            }
            if (I.Code == Op::MethodRef)
                return Machine
                    .ImportValue(
                        Value::FromObject(std::make_shared<MethodReference>(Machine.ExportValue(Fn.Constants[I.Bx]))))
                    .Bits;
            if (I.Code == Op::ClassValue || I.Code == Op::EnumValue)
            {
                auto Owner = Fn.Function->GetOwner();
                const bool Enum = I.Code == Op::EnumValue;
                const auto& Name = Enum ? Owner->Enums[I.Bx].Name : Owner->Classes[I.Bx].Name;
                auto& Type = *Machine.BuiltinVmModule.AsNativeObject()->GetNativeObjectType();
                Value Object = Enum ? Machine.CreateEnumNamespace(Owner, I.Bx)
                                    : Value::FromObject(std::make_shared<ScriptClassValue>(Type, Owner, I.Bx));
                auto Dot = Name.rfind('.');
                if (Dot != Name.npos)
                {
                    auto Parent = FnPtr->Globals->find(Name.substr(0, Dot));
                    if (Parent == FnPtr->Globals->end() || !Parent->second.IsNativeObject() ||
                        !dynamic_cast<ScriptClassValue*>(Parent->second.AsNativeObject()))
                        return UINT64_MAX;
                    Parent->second.AsNativeObject()->SetGcVisibleMember(Name.substr(Dot + 1), Object);
                }
                return Machine.ImportValue(Object).Bits;
            }
            if (I.Code == Op::CallStringMethod || I.Code == Op::CallBufferMethod)
            {
                const bool String = I.Code == Op::CallStringMethod;
                const VmValue Self{Operands[0]};
                if (Self.IsRaised())
                    return FailNativeErrorValue(A, Machine, Fn, Pc, Self);
                if (String ? !Self.IsString()
                           : !(Self.IsNativeObject() && Self.NativeBox()->Memory == VmNativeBox::MemoryKind::Buffer))
                    return UINT64_MAX;
                ActiveRunGuard Guard(Machine.ActiveNativeCalls);
                std::array<Value, 8> Args;
                for (unsigned J = 0; J < I.Flags; ++J)
                {
                    const VmValue Arg{Operands[J + 1]};
                    if (Arg.IsRaised())
                        return FailNativeErrorValue(A, Machine, Fn, Pc, Arg);
                    Args[J] = Machine.ExportValue(Arg);
                }
                auto Span = std::span<const Value>(Args).first(I.Flags);
                auto Res = String ? StringMembers::Invoke(Machine, Machine.ExportValue(Self),
                                                          StringMembers::Methods[I.BC.C], Span)
                                  : BufferMembers::Invoke(*Self.NativeBox()->Buffer->Owner,
                                                          BufferMembers::Methods[I.BC.C], Span);
                return Res.IsError() ? FailNativeError(A, Machine, Fn, Pc, Res) : Machine.ImportValue(Res).Bits;
            }
            if (I.Code == Op::GetIndex || I.Code == Op::GetIndexOffset || I.Code == Op::SetIndex)
            {
                const bool Set = I.Code == Op::SetIndex;
                const VmValue Stored = Set ? VmValue{Operands[0]} : VmValue{};
                const VmValue Self{Operands[Set ? 1 : 0]};
                const VmValue RawKey{Operands[Set ? 2 : 1]};
                if (Self.IsRaised())
                    return FailNativeErrorValue(A, Machine, Fn, Pc, Self);
                if (RawKey.IsRaised())
                    return FailNativeErrorValue(A, Machine, Fn, Pc, RawKey);
                if (Set && Stored.IsRaised())
                    return FailNativeErrorValue(A, Machine, Fn, Pc, Stored);
                VmValue Key = RawKey;
                if (I.Code == Op::GetIndexOffset)
                {
                    if (!RawKey.IsNumeric())
                        return FailNativeError(A, Machine, Fn, Pc, Value::Error("invalid operands"));
                    Key = VmValue::FromNumber(RawKey.NumericValue() + std::bit_cast<std::int8_t>(I.Flags));
                }
                if (Self.IsString())
                {
                    if (Set || !Key.IsString())
                        return FailNativeError(A, Machine, Fn, Pc, Value::Error("value has no members"));
                    auto Res =
                        StringMembers::Get(Machine, Machine.Lifetime, Machine.ExportValue(Self), Key.AsString());
                    return Res.IsError() ? FailNativeError(A, Machine, Fn, Pc, Res) : Machine.ImportValue(Res).Bits;
                }
                if (Self.IsNativeObject())
                {
                    ActiveRunGuard NativeGuard(Machine.ActiveNativeCalls);
                    auto* Native = Self.AsNativeObject();
                    auto* Class = Native->GetInstanceClass();
                    const char* Hook = Set ? "meta:index_set" : "meta:index";
                    Value SavedKey = Machine.ExportValue(Key);
                    Value Res;
                    if (Class && Class->HasMethod(Hook))
                    {
                        InlineValueBuffer<3> Args(Set ? 3 : 2);
                        Args.Push(Machine.ExportValue(Self));
                        Args.Push(SavedKey);
                        if (Set)
                            Args.Push(Machine.ExportValue(Stored));
                        Res = Class->FindMethod(Hook).AsNativeObject()->Call(Args.Span());
                        if (Set && !Res.IsError())
                            Res = Args.Back();
                    }
                    else
                    {
                        Res = Set ? Native->SetMember(SavedKey, Machine.ExportValue(Stored))
                                  : Native->GetMember(SavedKey);
                    }
                    return Res.IsError() ? FailNativeError(A, Machine, Fn, Pc, Res) : Machine.ImportValue(Res).Bits;
                }
                if (!Self.IsScriptObject())
                    return FailNativeError(A, Machine, Fn, Pc, Value::Error("value has no members"));
                auto& Object = *Self.AsScriptObject();
                auto* Owner = Object.GetClassModule();
                if (Owner && Key.IsString() && !Set)
                {
                    const std::string Name(Key.AsString());
                    if (Machine.FindScriptMethod(Object, Name) ||
                        Owner->Classes[Object.GetClassIndex()].StaticMethods.contains(Name))
                        return FailNativeError(A, Machine, Fn, Pc, Value::Error("method requires a method call"));
                }
                ScriptObject::LookupKey Lookup(Key);
                auto Res = Set ? std::optional(Object.SetFieldValue(Lookup, Stored)) : Object.GetFieldValue(Lookup);
                if (Res && (!Set || !Res->IsRaised()))
                    return Res->Bits;
                if (Owner)
                {
                    bool Known = false;
                    if (Set && Key.IsString())
                    {
                        const std::string KeyStr(Key.AsString());
                        Known = Object.GetFieldValue(Lookup).has_value() ||
                                Owner->Classes[Object.GetClassIndex()].Methods.contains(KeyStr) ||
                                Owner->Classes[Object.GetClassIndex()].StaticMethods.contains(KeyStr);
                    }
                    if (!Known)
                        if (auto* Hook = Machine.FindScriptMethod(Object, Set ? "meta:index_set" : "meta:index"))
                        {
                            uint64_t CallWin[4] = {Hook->Bits, Self.Bits, Key.Bits, Stored.Bits};
                            uint64_t HookRes = CallAny(A, Function, Pc, CallWin, Set ? 4u : 3u, 0);
                            if (HookRes == FEATHER_NATIVE_ERROR || HookRes == UINT64_MAX)
                                return HookRes;
                            return Set ? Stored.Bits : HookRes;
                        }
                }
                if (Res && Res->IsRaised())
                    return FailNativeErrorValue(A, Machine, Fn, Pc, *Res);
                if (!Owner && !Lookup.ToKey())
                    return FailNativeError(A, Machine, Fn, Pc, Value::Error("invalid ScriptObject key"));
                return FailNativeError(
                    A, Machine, Fn, Pc,
                    Value::Error(Object.IsArray() ? "invalid array index or member" : "member does not exist"));
            }
            if (I.Code == Op::BindFactory)
            {
                VmValue Target{Operands[0]};
                if (Target.IsRaised())
                    return FailNativeErrorValue(A, Machine, Fn, Pc, Target);
                auto& Owner = *Fn.Function->GetOwner();
                auto* Env = static_cast<const TypeDescriptor*>(Hidden);
                if (!Env && !Owner.IsClosedType(I.Bx) && Fn.Body->ParameterCount &&
                    VmValue{Operands[1]}.IsScriptObject())
                    Env = VmValue{Operands[1]}.AsScriptObject()->GetTypeDescriptor();
                auto Type = Machine.BindType(Owner, static_cast<TypeId>(I.Bx), Env);
                auto Bound = BindFactory(Machine, Machine.ExportValue(Target), *Type);
                return Bound.IsError() ? FailNativeError(A, Machine, Fn, Pc, Bound) : Machine.ImportValue(Bound).Bits;
            }
            if (I.Code == Op::MakeClosure)
                return MaterializeClosure(A, I.BC.B, Operands, nullptr);
            if (I.Code == Op::ArrayAppend)
            {
                const VmValue Self{Operands[0]}, Val{Operands[1]};
                if (Self.IsRaised())
                    return FailNativeErrorValue(A, Machine, Fn, Pc, Self);
                if (Val.IsRaised())
                    return FailNativeErrorValue(A, Machine, Fn, Pc, Val);
                Machine.MaybeCollectGarbage();
                if (!Self.IsScriptObject() || !Self.AsScriptObject()->IsArray())
                    return FailNativeError(A, Machine, Fn, Pc, Value::Error("value is not an array"));
                if (!Self.AsScriptObject()->AppendArrayValue(Val))
                    return FailNativeError(A, Machine, Fn, Pc, Value::Error("invalid array element"));
                return VmValue::NullTag;
            }
            if (I.Code == Op::NewObject)
                return VmValue::FromScript(Machine.CreateScriptObject()).Bits;
            if (I.Code == Op::NewInstance)
                return VmValue::FromScript(D.NewInstance(Fn, Pc, I.Bx)).Bits;
            if (I.Code == Op::NewArray || I.Code == Op::NewTypedInstance)
            {
                auto* Env = static_cast<const TypeDescriptor*>(Hidden);
                if (!Env && Operands && VmValue{Operands[0]}.IsScriptObject())
                    Env = VmValue{Operands[0]}.AsScriptObject()->GetTypeDescriptor();
                Machine.BindType(*Fn.Function->GetOwner(), static_cast<TypeId>(I.Bx), Env);
                try
                {
                    auto* Object = Machine.AllocateTyped(I.Code, Fn.TypeGuards[I.Bx], false);
                    SetStorageHint(*Object, Hint);
                    return VmValue::FromScript(Object).Bits;
                }
                catch (const std::invalid_argument& E)
                {
                    return FailNativeError(A, Machine, Fn, Pc, Value::Error(E.what()));
                }
            }
            if (I.Code == Op::Negate)
            {
                const VmValue Left{Operands[0]};
                if (Left.IsRaised())
                    return FailNativeErrorValue(A, Machine, Fn, Pc, Left);
                if (!Left.IsNumeric())
                    return FailNativeError(A, Machine, Fn, Pc, Value::Error("invalid operands"));
                return VmValue::FromNumber(-Left.NumericValue()).Bits;
            }
            if (I.Code == Op::Add || I.Code == Op::Sub || I.Code == Op::Mul || I.Code == Op::Div ||
                I.Code == Op::Mod || I.Code == Op::BitAnd || I.Code == Op::BitOr || I.Code == Op::BitXor ||
                I.Code == Op::ShiftLeft || I.Code == Op::ShiftRight || I.Code == Op::AddConst ||
                I.Code == Op::SubConst || I.Code == Op::MulConst || I.Code == Op::Less || I.Code == Op::LessEqual)
            {
                const VmValue Left{Operands[0]}, Right{Operands[1]};
                if (Left.IsRaised())
                    return FailNativeErrorValue(A, Machine, Fn, Pc, Left);
                if (Right.IsRaised())
                    return FailNativeErrorValue(A, Machine, Fn, Pc, Right);
                if (I.Code == Op::Less || I.Code == Op::LessEqual)
                {
                    if (!Left.IsNumeric() || !Right.IsNumeric())
                        return FailNativeError(A, Machine, Fn, Pc, Value::Error("invalid operands"));
                    return VmValue::FromBool(I.Code == Op::Less ? Left.NumericValue() < Right.NumericValue()
                                                                : Left.NumericValue() <= Right.NumericValue())
                        .Bits;
                }
                if (Left.IsNumeric() && Right.IsNumeric())
                {
                    if (I.Code == Op::Mod || I.Code == Op::BitAnd || I.Code == Op::BitOr || I.Code == Op::BitXor ||
                        I.Code == Op::ShiftLeft || I.Code == Op::ShiftRight)
                        return IntegerOrModulo(Left.NumericValue(), Right.NumericValue(), I.Code);
                    return VmValue::FromNumber(ArithmeticResult(I.Code, Left.NumericValue(), Right.NumericValue()))
                        .Bits;
                }
                if (I.Code == Op::Add && Left.IsString() && Right.IsString())
                {
                    std::string Combined;
                    auto L = Left.StringBox()->View(), R = Right.StringBox()->View();
                    Combined.reserve(L.size() + R.size());
                    Combined.append(L);
                    Combined.append(R);
                    return Machine.ImportValue(Value::String(std::move(Combined))).Bits;
                }
                return FailNativeError(A, Machine, Fn, Pc, Value::Error("invalid operands"));
            }
            return UINT64_MAX;
        });
    if (Codegen::FallbackStats::Track(IsAotFunction(&Fn))) [[unlikely]]
        Codegen::FallbackStats::Instance().RecordWorkerOp(I.Code, Result != UINT64_MAX);
    return Result;
}

uint64_t RuntimeBridge::TryNewTyped(FeatherNativeActivation* A, uint32_t Function, uint32_t Pc, const void* Hidden,
                                    uint64_t Self, uint32_t Hint) noexcept
{
    auto& D = *static_cast<Vm::Dispatch*>(A->Context);
    if (D.Machine.CollectionPending)
    {
        if (Codegen::FallbackStats::Enabled()) [[unlikely]]
            Codegen::FallbackStats::Instance().RecordTryNewTypedMiss();
        return UINT64_MAX;
    }
    auto* Runtime = ActiveConstants(A)[Function].NativeBox()->Script;
    const auto I = ResolveInstruction(A, *Runtime, Pc);
    auto& Guard = Runtime->TypeGuards[I.Bx];
    auto* Env = static_cast<const TypeDescriptor*>(Hidden);
    if (Guard.Open && !Env && VmValue{Self}.IsScriptObject())
        Env = VmValue{Self}.AsScriptObject()->GetTypeDescriptor();
    try
    {
        if (!Guard.Expected || (Guard.Open && Guard.Environment != Env))
            D.Machine.BindType(*Guard.Owner, Guard.Id, Env);
        auto* Object = D.Machine.AllocateTyped(I.Code, Guard, true);
        if (!Object)
            return UINT64_MAX;
        SetStorageHint(*Object, Hint);
        return VmValue::FromScript(Object).Bits;
    }
    catch (...)
    {
        return UINT64_MAX;
    }
}

uint64_t RuntimeBridge::TryNewInstance(FeatherNativeActivation* A, uint32_t Function, uint32_t Pc) noexcept
{
    auto& D = *static_cast<Vm::Dispatch*>(A->Context);
    const auto* Runtime = ActiveConstants(A)[Function].NativeBox()->Script;
    if (Runtime->Allocations.empty())
        return UINT64_MAX;
    auto* Binding = Runtime->Allocations[Pc];
    if (!Binding || D.Machine.CollectionPending)
    {
        if (Codegen::FallbackStats::Enabled()) [[unlikely]]
            Codegen::FallbackStats::Instance().RecordTryNewInstanceMiss();
        return UINT64_MAX;
    }
    // An allocation may request the next collection. Only a subsequent
    // allocation or published safepoint can service it on this owner thread.
    try
    {
        auto* Instance = D.Machine.AllocateInstance(*Binding, true);
        return Instance ? VmValue::FromScript(Instance).Bits : UINT64_MAX;
    }
    catch (const std::bad_alloc&)
    {
        return UINT64_MAX;
    }
}

// Host type queries may re-enter the VM. Only validate script values here.
static bool NativeArgument(Vm& Machine, const FunctionRuntime& Fn, unsigned Index, VmValue Arg, VmValue First,
                           const VmNativeBox* Callable)
{
    if (Arg.IsRaised())
        return false;
    if (Index < Fn.Body->ParameterTypes.size() && Fn.Body->ParameterTypes[Index].starts_with("byref "))
    {
        auto* Ref = LocalReference::Resolve(Arg);
        if (!Ref || !Ref->In(Machine))
            return false;
    }
    if (!Fn.CheckParameters)
        return true;
    auto* Env = Callable ? Callable->ClosureEnvironment : nullptr;
    if (!Env && First.IsScriptObject())
        Env = First.AsScriptObject()->GetTypeDescriptor();
    return ParameterProven(Fn, Index, Arg, Env) || !CheckArgumentSlow(Machine, Fn, Index, Arg, Env).IsError();
}

#if FEATHER_ENABLE_JIT
const Jit::NativeFunction* Jit::ResolveCall(FeatherNativeActivation* A, const VmValue* Constants, const VmValue* Window,
                                            unsigned Count) noexcept
{
    if (!A || !A->Context)
        return nullptr;
    if (!Window->IsNativeObject() || Window->IsRaised())
        return nullptr;
    auto* Box = Window->NativeBox();
    auto* Function = CallablePrototype(Box->Object.get());
    if (!Function)
        return nullptr;
    const auto& Target = Function->Runtime;
    auto* Native = Target.Sites.Native;
    if (Constants ? Target.Constants != Constants : (!Box->Script || Target.Body->CaptureCount))
        return nullptr;
    if (!Native || !Native->DirectEntry || Target.Body->ParameterCount != Count ||
        (!Target.Body->CaptureCount && Box->ClosureEnvironment) || (Target.Body->CaptureCount && !Box->Captures))
        return nullptr;
    try
    {
        for (unsigned J = 0; J < Count; ++J)
            if (!NativeArgument(A->Context->Machine, Target, J, Window[J + 1], Window[1], Box))
                return nullptr;
        return Native;
    }
    catch (...)
    {
        return nullptr;
    }
}
#endif

uint32_t RuntimeBridge::AcceptsParameter(FeatherNativeActivation* A, uint32_t Function, uint32_t Index, uint64_t Bits,
                                         uint64_t FirstArgument, const void* CallableBox) noexcept
{
    if (!A || !A->Context)
        return 0;
    auto& D = *static_cast<Vm::Dispatch*>(A->Context);
    const auto& Fn = *ActiveConstants(A)[Function].NativeBox()->Script;
    try
    {
        const auto Ok = NativeArgument(D.Machine, Fn, Index, VmValue{Bits}, VmValue{FirstArgument},
                                       static_cast<const VmNativeBox*>(CallableBox));
        if (!Ok && Codegen::FallbackStats::Track(IsAotFunction(&Fn))) [[unlikely]]
            Codegen::FallbackStats::Instance().RecordAcceptsParamMiss();
        return Ok;
    }
    catch (...)
    {
        return 0;
    }
}

uint64_t RuntimeBridge::LookupVirtual(FeatherNativeActivation* A, uint32_t Function, uint32_t Pc,
                                      uint64_t Receiver) noexcept
{
    if (!A || !A->Context || !A->Constants)
        return UINT64_MAX;
    auto& D = *static_cast<Vm::Dispatch*>(A->Context);
    const auto& Entry = ActiveConstants(A)[Function];
    if (!Entry.IsNativeObject() || !Entry.NativeBox()->Script)
        return UINT64_MAX;
    const auto& Fn = *Entry.NativeBox()->Script;
    VmValue Self{Receiver};
    if (!Self.IsScriptObject())
        return UINT64_MAX;
    auto& Object = *Self.AsScriptObject();
    if (!Object.Shape)
        return UINT64_MAX;
    try
    {
        const auto I = ResolveInstruction(A, Fn, Pc);
        if (I.Code != Op::CallVirtual)
            return UINT64_MAX;
        const auto Result = D.LookupVirtualTarget(Fn, Pc, Object, I.BC.B);
        if (Result == UINT64_MAX && Codegen::FallbackStats::Track(IsAotFunction(&Fn))) [[unlikely]]
            Codegen::FallbackStats::Instance().RecordLookupVirtualMiss();
        return Result;
    }
    catch (...)
    {
        return UINT64_MAX;
    }
}

uint64_t RuntimeBridge::LoadGlobalSlow(FeatherNativeActivation* A, uint32_t Function, uint32_t Pc,
                                       uint32_t NameIndex) noexcept
{
    if (!A || !A->Context || !A->Constants)
        return UINT64_MAX;
    const auto Entry = ActiveConstants(A)[Function];
    if (!Entry.IsNativeObject() || !Entry.NativeBox()->Script)
        return UINT64_MAX;
    auto* Fn = Entry.NativeBox()->Script;
    try
    {
        const auto& Name = Fn->Function->GetOwner()->Constants[NameIndex].Text;
        auto It = Fn->Globals->find(Name);
        if (It == Fn->Globals->end())
            return FailNativeError(A, static_cast<Vm::Dispatch*>(A->Context)->Machine, *Fn, Pc,
                                   Value::Error("undefined global"));
        if (It->second.IsRaised())
            return FailNativeErrorValue(A, static_cast<Vm::Dispatch*>(A->Context)->Machine, *Fn, Pc, It->second);
        if (!Fn->GlobalCache.empty() && Pc < Fn->GlobalCache.size())
            Fn->GlobalCache[Pc] = &It->second;
        return It->second.Bits;
    }
    catch (...)
    {
        return UINT64_MAX;
    }
}

uint64_t RuntimeBridge::ResolveMethodSlow(FeatherNativeActivation* A, uint32_t Function, uint32_t Pc, uint64_t Receiver,
                                          uint64_t* Second) noexcept
{
    if (!A || !A->Context || !A->Constants || !Second)
        return UINT64_MAX;
    const auto Entry = ActiveConstants(A)[Function];
    if (!Entry.IsNativeObject() || !Entry.NativeBox()->Script)
        return UINT64_MAX;
    auto* Fn = Entry.NativeBox()->Script;
    if (!Fn->Body->Code.empty() && Pc >= Fn->Body->Code.size())
        return UINT64_MAX;
    const auto I = ResolveInstruction(A, *Fn, Pc);
    const bool Virtual = I.Flags != 0;
    const VmValue Key = Fn->Constants[I.BC.C];
    const VmValue Self{Receiver};
    return WithNativeRoots(
        A, &Receiver, 1,
        [&](Vm& Machine) -> uint64_t
        {
            if (Self.IsRaised())
                return FailNativeErrorValue(A, Machine, *Fn, Pc, Self);
            Machine.MaybeCollectGarbage();
            if (Self.IsString() && !Virtual)
            {
                auto Res = StringMembers::Get(Machine, Machine.Lifetime, Machine.ExportValue(Self), Key.AsString());
                if (Res.IsError())
                    return FailNativeError(A, Machine, *Fn, Pc, Res);
                *Second = Machine.ImportValue(Res).Bits;
                return VmValue::NullTag;
            }
            if (Self.ValueTypeTag() != ValueType::Object)
                return FailNativeError(A, Machine, *Fn, Pc,
                                       Value::Error(Virtual ? "invalid method receiver" : "value has no members"));
            if (Self.IsNativeObject())
            {
                auto* Native = Self.AsNativeObject();
                const std::string Name(Key.AsString());
                if (auto* Class = Native->GetInstanceClass())
                {
                    if (!Fn->MethodCache.empty() && Pc < Fn->MethodCache.size())
                    {
                        auto Hit = FindCachedMethod(Fn->MethodCache[Pc], Class);
                        if (!Hit.IsNull())
                        {
                            *Second = Receiver;
                            return Hit.Bits;
                        }
                    }
                    if (Class->HasMethod(Name))
                    {
                        auto Target = Machine.ImportValue(Class->FindMethod(Name));
                        if (Class->GetMethods().contains(Name) && !Fn->MethodCache.empty() &&
                            Pc < Fn->MethodCache.size())
                            CacheMethod(Fn->MethodCache[Pc], Class, Target);
                        *Second = Receiver;
                        return Target.Bits;
                    }
                }
                if (Virtual)
                    return FailNativeError(A, Machine, *Fn, Pc, Value::Error("invalid method receiver"));
                if (const auto* Member = Native->FindDataMember(Name))
                {
                    if (Member->IsError())
                        return FailNativeError(A, Machine, *Fn, Pc, *Member);
                    *Second = Machine.ImportValue(*Member).Bits;
                    return VmValue::NullTag;
                }
                ActiveRunGuard NativeGuard(Machine.ActiveNativeCalls);
                auto Res = Native->GetMember(Machine.ExportValue(Key));
                if (Res.IsError())
                    return FailNativeError(A, Machine, *Fn, Pc, Res);
                *Second = Machine.ImportValue(Res).Bits;
                return VmValue::NullTag;
            }
            auto& Object = *Self.AsScriptObject();
            if (!Virtual && Object.IsArray())
            {
                if (auto MethodInfo = ArrayMembers::Find(Key.AsString()))
                {
                    auto Target = Machine.ImportValue(Value::FromObject(
                        std::make_shared<ScriptObject::ArrayMethod::Prepared>(Machine, *MethodInfo)));
                    Target.NativeBox()->PreparedArrayAdd = MethodInfo->Action == ArrayMembers::Operation::Add;
                    if (!Fn->MethodCache.empty() && Pc < Fn->MethodCache.size())
                        CacheMethod(Fn->MethodCache[Pc], &ArrayMethodReceiver, Target);
                    *Second = Receiver;
                    return Target.Bits;
                }
            }
            if (auto* Owner = Object.GetClassModule(); Owner && Key.IsString())
            {
                const std::string Name(Key.AsString());
                if (Virtual || !Name.starts_with("meta:"))
                {
                    if (const auto* Target = Machine.FindScriptMethod(Object, Name))
                    {
                        if (Target->NativeBox()->Script->Rooted && !Fn->MethodCache.empty() &&
                            Pc < Fn->MethodCache.size())
                            CacheMethod(Fn->MethodCache[Pc], Object.Shape->MethodKey, *Target);
                        *Second = Receiver;
                        return Target->Bits;
                    }
                }
                if (Owner->Classes[Object.GetClassIndex()].StaticMethods.contains(Name))
                    return FailNativeError(A, Machine, *Fn, Pc, Value::Error("method requires a method call"));
            }
            if (Virtual)
                return FailNativeError(A, Machine, *Fn, Pc, Value::Error("invalid method receiver"));
            auto Res = Object.GetFieldValue(ScriptObject::LookupKey(Key));
            if (Res)
            {
                if (Res->IsRaised())
                    return FailNativeErrorValue(A, Machine, *Fn, Pc, *Res);
                *Second = Res->Bits;
                return VmValue::NullTag;
            }
            if (auto* Owner = Object.GetClassModule())
                if (auto* Hook = Machine.FindScriptMethod(Object, "meta:index"))
                {
                    uint64_t CallWin[3] = {Hook->Bits, Receiver, Key.Bits};
                    uint64_t HookRes = CallAny(A, Function, Pc, CallWin, 3, 0);
                    if (HookRes == FEATHER_NATIVE_ERROR || HookRes == UINT64_MAX)
                        return HookRes;
                    *Second = HookRes;
                    return VmValue::NullTag;
                }
            return FailNativeError(
                A, Machine, *Fn, Pc,
                Value::Error(Object.IsArray() ? "invalid array index or member" : "member does not exist"));
        });
}

uint64_t RuntimeBridge::GetMemberSlow(FeatherNativeActivation* A, uint32_t Function, uint32_t Pc,
                                      uint64_t Receiver) noexcept
{
    if (!A || !A->Context || !A->Constants)
        return UINT64_MAX;
    const auto Entry = ActiveConstants(A)[Function];
    if (!Entry.IsNativeObject() || !Entry.NativeBox()->Script)
        return UINT64_MAX;
    auto* Fn = Entry.NativeBox()->Script;
    if (!Fn->Body->Code.empty() && Pc >= Fn->Body->Code.size())
        return UINT64_MAX;
    const auto I = ResolveInstruction(A, *Fn, Pc);
    const VmValue Key = Fn->Constants[I.BC.C];
    const VmValue Self{Receiver};
    return WithNativeRoots(
        A, &Receiver, 1,
        [&](Vm& Machine) -> uint64_t
        {
            if (Self.IsRaised())
                return FailNativeErrorValue(A, Machine, *Fn, Pc, Self);
            Machine.MaybeCollectGarbage();
            if (Self.IsString())
            {
                auto Res = StringMembers::Get(Machine, Machine.Lifetime, Machine.ExportValue(Self), Key.AsString());
                return Res.IsError() ? FailNativeError(A, Machine, *Fn, Pc, Res) : Machine.ImportValue(Res).Bits;
            }
            if (Self.ValueTypeTag() != ValueType::Object)
                return FailNativeError(A, Machine, *Fn, Pc, Value::Error("value has no members"));
            if (Self.IsNativeObject())
            {
                auto* Native = Self.AsNativeObject();
                const std::string Name(Key.AsString());
                if (const auto* Member = Native->FindDataMember(Name))
                    return Member->IsError() ? FailNativeError(A, Machine, *Fn, Pc, *Member)
                                             : Machine.ImportValue(*Member).Bits;
                ActiveRunGuard NativeGuard(Machine.ActiveNativeCalls);
                auto Res = Native->GetMember(Machine.ExportValue(Key));
                return Res.IsError() ? FailNativeError(A, Machine, *Fn, Pc, Res) : Machine.ImportValue(Res).Bits;
            }
            auto& Object = *Self.AsScriptObject();
            auto* Owner = Object.GetClassModule();
            if (Owner)
            {
                const std::string Name(Key.AsString());
                if (Machine.FindScriptMethod(Object, Name) ||
                    Owner->Classes[Object.GetClassIndex()].StaticMethods.contains(Name))
                    return FailNativeError(A, Machine, *Fn, Pc, Value::Error("method requires a method call"));
            }
            auto Res = Object.GetFieldValue(ScriptObject::LookupKey(Key));
            if (!Res)
            {
                if (Owner)
                    if (auto* Hook = Machine.FindScriptMethod(Object, "meta:index"))
                    {
                        uint64_t CallWin[3] = {Hook->Bits, Receiver, Key.Bits};
                        return CallAny(A, Function, Pc, CallWin, 3, 0);
                    }
                return FailNativeError(
                    A, Machine, *Fn, Pc,
                    Value::Error(Object.IsArray() ? "invalid array index or member" : "member does not exist"));
            }
            if (Res->IsRaised())
                return FailNativeErrorValue(A, Machine, *Fn, Pc, *Res);
            if (Object.Shape && !Object.IsArray() && !Fn->ShapeCache.empty() && Pc < Fn->ShapeCache.size())
            {
                auto Found = Object.Shape->FieldSlots.find(std::string_view(Key.AsString()));
                if (Found != Object.Shape->FieldSlots.end())
                {
                    auto Slot = Found->second;
                    auto Field = Owner ? Object.Shape->Layout->Locations[Slot]
                                       : FieldLocation{Slot * unsigned(sizeof(VmValue)), StorageKind::Boxed};
                    auto& Cache = Fn->ShapeCache[Pc];
                    Cache = {Object.Shape, Field.Offset, UINT8_MAX};
                    Cache.FieldKind = Field.Kind;
                    if (Owner)
                    {
                        const auto* Contract = Object.Shape->Class->Fields[Slot];
                        Cache.AcceptedTypes = PrimitiveTypeMask(Contract->Text());
                    }
                }
            }
            return Res->Bits;
        });
}

void RuntimeBridge::RecordErrorOrigin(Vm& Machine, const FunctionRuntime& Fn, uint32_t Pc, VmValue Imported)
{
    if (!Imported.IsNativeObject())
        return;
    if (auto* Obj = dynamic_cast<ErrorObject*>(Imported.AsNativeObject()))
    {
        auto Found = Machine.ErrorLocations.find(Obj);
        if (Found == Machine.ErrorLocations.end() || Found->second.Lifetime.expired())
        {
            if (auto* Entry = LocationEntryAt(*Fn.Body, Pc))
                Machine.ErrorLocations.insert_or_assign(Obj, Vm::ErrorOrigin{Imported.NativeBox()->Object, Entry->Source});
        }
    }
}

uint64_t RuntimeBridge::PrepareThrow(FeatherNativeActivation* A, uint32_t Function, uint32_t Pc,
                                     uint64_t ValueBits) noexcept
{
    if (!A || !A->Context || !A->Constants)
        return UINT64_MAX;
    const auto Entry = ActiveConstants(A)[Function];
    if (!Entry.IsNativeObject() || !Entry.NativeBox()->Script)
        return UINT64_MAX;
    const auto& Fn = *Entry.NativeBox()->Script;
    return WithNativeRoots(
        A, &ValueBits, 1,
        [&](Vm& Machine) -> uint64_t
        {
            VmValue Err{ValueBits};
            if (Err.IsRaised())
                Err = VmValue::FromNative(Err.NativeBox());
            if (!Err.IsNativeObject() || Err.AsNativeObject()->GetObjectType() != ObjectType::Error)
                Err = Machine.ImportValue(Value::Error("throw requires Error"));
            if (Err.IsRaised())
                Err = VmValue::FromNative(Err.NativeBox());
            RecordErrorOrigin(Machine, Fn, Pc, Err);
            A->PendingError = Err.Bits;
            return Err.Bits;
        });
}

uint32_t RuntimeBridge::WarmShapeCache(FeatherNativeActivation* A, uint32_t Function, uint32_t Pc,
                                       uint64_t Receiver) noexcept
{
    if (!A || !A->Context || !A->Constants)
        return 0;
    const auto Entry = ActiveConstants(A)[Function];
    if (!Entry.IsNativeObject() || !Entry.NativeBox()->Script)
        return 0;
    auto* Fn = Entry.NativeBox()->Script;
    if ((!Fn->Body->Code.empty() && Pc >= Fn->Body->Code.size()) || Fn->ShapeCache.empty() ||
        Pc >= Fn->ShapeCache.size())
        return 0;
    const VmValue Self{Receiver};
    if (!Self.IsScriptObject())
        return 0;
    auto& Object = *Self.AsScriptObject();
    if (!Object.Shape || Object.IsArray())
        return 0;
    const auto I = ResolveInstruction(A, *Fn, Pc);
    const VmValue Key = Fn->Constants[I.BC.C];
    if (!Key.IsString())
        return 0;
    auto Found = Object.Shape->FieldSlots.find(Key.AsString());
    if (Found == Object.Shape->FieldSlots.end())
        return 0;
    auto* Owner = Object.GetClassModule();
    auto Slot = Found->second;
    auto Field = Owner ? Object.Shape->Layout->Locations[Slot]
                       : FieldLocation{Slot * unsigned(sizeof(VmValue)), StorageKind::Boxed};
    auto& Cache = Fn->ShapeCache[Pc];
    Cache = {Object.Shape, Field.Offset, UINT8_MAX};
    Cache.FieldKind = Field.Kind;
    if (Owner)
    {
        auto& Machine = static_cast<Vm::Dispatch*>(A->Context)->Machine;
        const auto* Contract = Object.Shape->Class->Fields[Slot];
        const auto Type = Contract->Text();
        Cache.AcceptedTypes = PrimitiveTypeMask(Type);
        if (!Cache.AcceptedTypes && Machine.Accepts(*Contract, Value{}))
            Cache.AcceptedTypes = TypeBit(ValueType::Null);
    }
    return 1;
}

uint64_t RuntimeBridge::ResolveExportSlow(FeatherNativeActivation* A, uint32_t Function, uint32_t Pc,
                                          uint64_t Receiver, uint32_t ScalarSig) noexcept
{
    if (!A || !A->Context || !A->Constants)
        return UINT64_MAX;
    const auto Entry = ActiveConstants(A)[Function];
    if (!Entry.IsNativeObject() || !Entry.NativeBox()->Script)
        return UINT64_MAX;
    auto* Fn = Entry.NativeBox()->Script;
    if ((!Fn->Body->Code.empty() && Pc >= Fn->Body->Code.size()) || Fn->ExportSites.empty() ||
        Pc >= Fn->ExportSites.size())
        return UINT64_MAX;
    const auto I = ResolveInstruction(A, *Fn, Pc);
    const VmValue Self{Receiver};
    const auto Result = WithNativeRoots(
        A, &Receiver, 1,
        [&](Vm& Machine) -> uint64_t
        {
            if (Self.IsRaised())
                return FailNativeErrorValue(A, Machine, *Fn, Pc, Self);
            auto& Site = Fn->ExportSites[Pc];
            if (Self.IsNativeObject() && Site.Namespace.Bits != Self.Bits)
            {
                auto* Native = Self.AsNativeObject();
                const std::string MemberName(Fn->Constants[I.BC.C].AsString());
                VmValue Target;
                bool Found = false;
                if (NativeModuleBuilder::IsNamespace(*Native))
                {
                    if (auto* Member = Native->FindDataMember(MemberName))
                    {
                        Target = Machine.ImportValue(*Member);
                        Found = !Target.IsRaised();
                    }
                }
                else if (Native->GetRepresentedClass() != nullptr)
                {
                    ActiveRunGuard NativeGuard(Machine.ActiveNativeCalls);
                    auto Member = Native->GetMember(Value::String(MemberName));
                    if (!Member.IsError())
                    {
                        Target = Machine.ImportValue(Member);
                        Found = !Target.IsRaised();
                    }
                }
                if (Found)
                {
                    Site.Namespace = Self;
                    Site.Callable = Target;
                    Site.FastEntry = nullptr;
                    if (Target.IsNativeObject() && Target.NativeBox()->FastNative)
                    {
                        const auto* Fast = Target.NativeBox()->FastNative;
                        if (ScalarSig != UINT32_MAX)
                        {
                            if (Fast->Signature == ScalarSig)
                                Site.FastEntry = reinterpret_cast<void*>(Fast->Entry);
                        }
                        else if (!Fn->Body->Code.empty())
                        {
                            for (unsigned Next = Pc + 1; Next < Fn->Body->Code.size(); ++Next)
                            {
                                const auto& N = Fn->Code[Next];
                                if (N.Code == Op::CallScalar && N.A == I.A)
                                {
                                    if (Fast->Signature == N.BC.B)
                                        Site.FastEntry = reinterpret_cast<void*>(Fast->Entry);
                                    break;
                                }
                                if (Bytecode::Describe(N.Code).Control != Bytecode::Flow::Next)
                                    break;
                            }
                        }
                    }
                }
            }
            if (!Site.Namespace.IsNull() && Site.Namespace.Bits == Self.Bits)
                return Site.Callable.Bits;
            return UINT64_MAX;
        });
    if (Result == UINT64_MAX && !static_cast<Vm::Dispatch*>(A->Context)->Execution.AllocationException &&
        !A->PendingError)
        return GetMemberSlow(A, Function, Pc, Receiver);
    return Result;
}

uint64_t RuntimeBridge::CastSlow(FeatherNativeActivation* A, uint32_t Function, uint32_t Pc, uint64_t ValueBits,
                                 const void* Hidden, uint64_t ReceiverBits) noexcept
{
    if (!A || !A->Context || !A->Constants)
        return UINT64_MAX;
    const auto Entry = ActiveConstants(A)[Function];
    if (!Entry.IsNativeObject() || !Entry.NativeBox()->Script)
        return UINT64_MAX;
    const auto& Fn = *Entry.NativeBox()->Script;
    if (!Fn.Body->Code.empty() && Pc >= Fn.Body->Code.size())
        return UINT64_MAX;
    const auto I = ResolveInstruction(A, Fn, Pc);
    const auto& Owner = *Fn.Function->GetOwner();
    auto& Machine = static_cast<Vm::Dispatch*>(A->Context)->Machine;
    const VmValue Raw{ValueBits};
    if (Raw.IsRaised())
        return FailNativeErrorValue(A, Machine, Fn, Pc, Raw);
    const auto* Env = static_cast<const TypeDescriptor*>(Hidden);
    const VmValue Receiver{ReceiverBits};
    if (!Env && !Owner.IsClosedType(static_cast<TypeId>(I.Bx)) && Receiver.IsScriptObject())
        Env = Receiver.AsScriptObject()->GetTypeDescriptor();
    try
    {
        auto* Type = Machine.BindType(Owner, static_cast<TypeId>(I.Bx), Env);
        auto Input = Machine.ExportValue(Raw);
        if (Machine.Accepts(*Type, Input))
            return ValueBits;
        if (I.Code == Op::CheckType)
            return FailNativeError(A, Machine, Fn, Pc, Value::Error("expected " + Type->Text()));
        if (I.Code != Op::Cast)
            return UINT64_MAX;
        if (Type->Kind == TypeKind::Primitive)
        {
            if (Type->Name == "string")
            {
                switch (Input.GetType())
                {
                case ValueType::Null:
                    return Machine.ImportValue(Value::String("")).Bits;
                case ValueType::Bool:
                    return Machine.ImportValue(Value::String(Input.AsBool() ? "true" : "false")).Bits;
                case ValueType::Byte:
                    return Machine.ImportValue(Value::String(std::to_string(Input.AsByte()))).Bits;
                case ValueType::Number:
                {
                    double Num = Input.AsNumber();
                    if (std::isnan(Num))
                        return Machine.ImportValue(Value::String("NaN")).Bits;
                    if (std::isinf(Num))
                        return Machine.ImportValue(Value::String(Num < 0 ? "-Infinity" : "Infinity")).Bits;
                    if (Num == 0.0)
                        Num = 0.0;
                    char Buf[64];
                    auto [Ptr, Ec] = std::to_chars(Buf, Buf + sizeof Buf, Num);
                    if (Ec != std::errc{})
                        return FailNativeError(A, Machine, Fn, Pc, Value::Error("cannot cast number to string"));
                    return Machine.ImportValue(Value::String(std::string(Buf, Ptr))).Bits;
                }
                default:
                    return FailNativeError(A, Machine, Fn, Pc, Value::Error("expected string"));
                }
            }
            if (Type->Name == "number")
            {
                if (Input.GetType() == ValueType::Byte)
                    return VmValue::FromNumber(static_cast<double>(Input.AsByte())).Bits;
                if (Input.GetType() == ValueType::String)
                {
                    if (auto Parsed = TextConversions::ParseDecimal(Input.AsString()))
                        return Machine.ImportValue(*Parsed).Bits;
                    return FailNativeError(A, Machine, Fn, Pc, Value::Error("expected number"));
                }
                return FailNativeError(A, Machine, Fn, Pc, Value::Error("expected number"));
            }
            if (Type->Name == "byte")
            {
                if (Input.GetType() == ValueType::Number)
                {
                    try
                    {
                        return Machine.ImportValue(Value::Byte(Input.AsNumber())).Bits;
                    }
                    catch (const std::invalid_argument& E)
                    {
                        return FailNativeError(A, Machine, Fn, Pc, Value::Error(E.what()));
                    }
                }
                if (Input.GetType() == ValueType::String)
                {
                    if (auto Parsed = TextConversions::ParseInteger(Input.AsString(), true, 10))
                        return Machine.ImportValue(*Parsed).Bits;
                    return FailNativeError(A, Machine, Fn, Pc, Value::Error("expected byte"));
                }
                return FailNativeError(A, Machine, Fn, Pc, Value::Error("expected byte"));
            }
            if (Type->Name == "bool")
            {
                switch (Input.GetType())
                {
                case ValueType::Null:
                    return VmValue::FromBool(false).Bits;
                case ValueType::Number:
                    return VmValue::FromBool(Input.AsNumber() != 0.0 && !std::isnan(Input.AsNumber())).Bits;
                case ValueType::Byte:
                    return VmValue::FromBool(Input.AsByte() != 0).Bits;
                case ValueType::String:
                {
                    const auto& S = Input.AsString();
                    return VmValue::FromBool(!S.empty() && S != "false").Bits;
                }
                case ValueType::Object:
                    return VmValue::FromBool(true).Bits;
                default:
                    return VmValue::FromBool(false).Bits;
                }
            }
        }
        return FailNativeError(A, Machine, Fn, Pc, Value::Error("expected " + Type->Text()));
    }
    catch (...)
    {
        return UINT64_MAX;
    }
}

void RuntimeBridge::RaiseRuntimeError(FeatherNativeActivation* A, uint32_t Function, uint32_t Pc,
                                      uint32_t Kind) noexcept
{
    if (!A || !A->Context || !A->Constants)
        return;
    const auto Entry = ActiveConstants(A)[Function];
    if (!Entry.IsNativeObject() || !Entry.NativeBox()->Script)
        return;
    const auto& Fn = *Entry.NativeBox()->Script;
    auto& Machine = static_cast<Vm::Dispatch*>(A->Context)->Machine;
    const char* Message = "runtime error";
    switch (Kind)
    {
    case FEATHER_ERR_NULL_MEMBER:
        Message = "value has no members";
        break;
    case FEATHER_ERR_ARRAY_INDEX:
        Message = "invalid array index";
        break;
    case FEATHER_ERR_BUFFER_INDEX:
        Message = "ByteBuffer index out of bounds";
        break;
    case FEATHER_ERR_BUFFER_RANGE:
        Message = "ByteBuffer integer out of range";
        break;
    case FEATHER_ERR_STRING_INDEX:
        Message = "string.ByteAt byte range out of bounds";
        break;
    case FEATHER_ERR_IMPORT_UNINIT:
        Message = "module function is not initialized";
        break;
    case FEATHER_ERR_DIV_BY_ZERO:
        Message = "division by zero";
        break;
    case FEATHER_ERR_ARRAY_ELEMENT:
        Message = "invalid array element";
        break;
    case FEATHER_ERR_TYPE_MISMATCH:
        Message = "type mismatch";
        break;
    default:
        break;
    }
    auto Imported = Machine.ImportValue(Value::Error(Message));
    if (Imported.IsRaised())
        Imported = VmValue::FromNative(Imported.NativeBox());
    RecordErrorOrigin(Machine, Fn, Pc, Imported);
    A->PendingError = Imported.Bits;
}

uint64_t RuntimeBridge::CheckFieldStoreSlow(FeatherNativeActivation* A, uint32_t Function, uint32_t GuardPc,
                                            uint32_t StorePc, uint64_t SelfBits, uint64_t ValueBits) noexcept
{
    if (!A || !A->Context || !A->Constants)
        return UINT64_MAX;
    const auto Entry = ActiveConstants(A)[Function];
    if (!Entry.IsNativeObject() || !Entry.NativeBox()->Script)
        return UINT64_MAX;
    auto* Fn = Entry.NativeBox()->Script;
    if (!Fn->Body->Code.empty() && StorePc >= Fn->Body->Code.size())
        return UINT64_MAX;
    auto& Machine = static_cast<Vm::Dispatch*>(A->Context)->Machine;
    const VmValue Self{SelfBits}, Val{ValueBits};
    if (Self.IsRaised())
        return FailNativeErrorValue(A, Machine, *Fn, StorePc, Self);
    if (Val.IsRaised())
        return FailNativeErrorValue(A, Machine, *Fn, StorePc, Val);
    if (!Self.IsScriptObject())
        return FailNativeError(A, Machine, *Fn, StorePc, Value::Error("value has no members"));
    auto& Object = *Self.AsScriptObject();
    auto* Owner = Object.GetClassModule();
    if (!Owner)
        return ValueBits; // Plain open objects accept any value.
    const auto I = ResolveInstruction(A, *Fn, StorePc);
    const VmValue Key = Fn->Constants[I.BC.C];
    if (!Key.IsString() || !Object.Shape)
        return UINT64_MAX;
    auto Found = Object.Shape->FieldSlots.find(Key.AsString());
    if (Found == Object.Shape->FieldSlots.end())
        return UINT64_MAX;
    const auto Slot = Found->second;
    const auto* Contract = Object.Shape->Class->Fields.at(Slot);
    if (!Machine.Accepts(*Contract, Machine.ExportValue(Val)))
        return FailNativeError(A, Machine, *Fn, StorePc, Value::Error("expected " + Contract->Text()));
    if (!Fn->ShapeCache.empty() && GuardPc < Fn->ShapeCache.size())
    {
        auto& Cache = Fn->ShapeCache[GuardPc];
        if (Cache.Shape == Object.Shape)
        {
            const auto Type = Contract->Text();
            if (Val.IsScriptObject() && StableLocalClass(*Owner, Type, *Val.AsScriptObject()))
                Cache.AcceptedInstance = Val.AsScriptObject()->GetTypeDescriptor();
            else if (Val.IsNull())
                Cache.AcceptedTypes |= TypeBit(ValueType::Null);
        }
    }
    return ValueBits;
}

uint64_t RuntimeBridge::CallVirtualSlow(FeatherNativeActivation* A, uint32_t Function, uint32_t Pc,
                                        const uint64_t* Args, uint32_t Count) noexcept
{
    if (!A || !A->Context || !A->Constants || !Args || Count == 0)
        return UINT64_MAX;
    const auto Entry = ActiveConstants(A)[Function];
    if (!Entry.IsNativeObject() || !Entry.NativeBox()->Script)
        return UINT64_MAX;
    const auto& Fn = *Entry.NativeBox()->Script;
    if (!Fn.Body->Code.empty() && Pc >= Fn.Body->Code.size())
        return UINT64_MAX;
    auto& D = *static_cast<Vm::Dispatch*>(A->Context);
    auto& Machine = D.Machine;
    const VmValue Self{Args[0]};
    if (Self.IsRaised())
        return FailNativeErrorValue(A, Machine, Fn, Pc, Self);
    if (!Self.IsScriptObject())
        return FailNativeError(A, Machine, Fn, Pc, Value::Error("value has no members"));
    auto& Object = *Self.AsScriptObject();
    if (!Object.Shape)
        return FailNativeError(A, Machine, Fn, Pc, Value::Error("invalid method receiver"));
    uint64_t Target = UINT64_MAX;
    try
    {
        const auto I = ResolveInstruction(A, Fn, Pc);
        if (I.Code != Op::CallVirtual)
            return UINT64_MAX;
        Target = D.LookupVirtualTarget(Fn, Pc, Object, I.BC.B);
    }
    catch (...)
    {
        return UINT64_MAX;
    }
    if (Target == UINT64_MAX)
        return FailNativeError(A, Machine, Fn, Pc, Value::Error("invalid method receiver"));
    std::vector<uint64_t> Window;
    Window.reserve(1 + Count);
    Window.push_back(Target);
    Window.insert(Window.end(), Args, Args + Count);
    return CallAny(A, Function, Pc, Window.data(), static_cast<uint32_t>(Window.size()), 0);
}

uint64_t RuntimeBridge::CallForeignSlow(FeatherNativeActivation* A, uint32_t Function, uint32_t Pc, uint64_t* Args,
                                        uint32_t Count) noexcept
{
#ifdef FEATHER_ENABLE_FFI
    if (!A || !A->Context || !A->Constants)
        return UINT64_MAX;
    const auto Entry = ActiveConstants(A)[Function];
    if (!Entry.IsNativeObject() || !Entry.NativeBox()->Script)
        return UINT64_MAX;
    auto* Fn = Entry.NativeBox()->Script;
    if ((!Fn->Body->Code.empty() && Pc >= Fn->Body->Code.size()) || !Fn->ForeignSites)
        return UINT64_MAX;
    const auto I = ResolveInstruction(A, *Fn, Pc);
    return WithNativeRoots(
        A, Args, Count,
        [&](Vm& Machine) -> uint64_t
        {
            auto& Site = Fn->ForeignSites[I.BC.B];
            Site.Depth = &Machine.ActiveNativeCalls;
            ActiveRunGuard Guard(Machine.ActiveNativeCalls);
            VmValue Out;
            auto Result = Foreign::Invoke(Machine, Site, std::string(Fn->Constants[I.BC.B].AsString()),
                                          {reinterpret_cast<VmValue*>(Args), Count}, I.Flags != 0, Out);
            if (Result.IsRaised())
                return FailNativeErrorValue(A, Machine, *Fn, Pc, Result);
            return Out.Bits;
        });
#else
    (void)A;
    (void)Function;
    (void)Pc;
    (void)Args;
    (void)Count;
    return UINT64_MAX;
#endif
}

void RuntimeBridge::RaiseParamError(FeatherNativeActivation* A, uint32_t Function, uint32_t Pc, uint32_t Target,
                                    uint32_t Param, uint64_t ReceiverBits, const void* ClosurePtr) noexcept
{
    if (!A || !A->Context || !A->Constants)
        return;
    const auto CallerEntry = ActiveConstants(A)[Function];
    const auto TargetEntry = ActiveConstants(A)[Target];
    if (!CallerEntry.IsNativeObject() || !CallerEntry.NativeBox()->Script || !TargetEntry.IsNativeObject() ||
        !TargetEntry.NativeBox()->Script)
        return;
    const auto& CallerFn = *CallerEntry.NativeBox()->Script;
    const auto& TargetFn = *TargetEntry.NativeBox()->Script;
    auto& Machine = static_cast<Vm::Dispatch*>(A->Context)->Machine;
    std::string Expected = Param < TargetFn.Body->ParameterTypes.size() ? TargetFn.Body->ParameterTypes[Param]
                                                                        : std::string("valid argument");
    if (auto* Owner = TargetFn.Function->GetOwner().get();
        Owner && TargetFn.Body->DeclaredType && Param < TargetFn.Body->ParameterCount)
    {
        const auto& Sig = Owner->Types[*TargetFn.Body->DeclaredType];
        if (Param < Sig.Children.size())
        {
            const TypeDescriptor* Env = nullptr;
            if (ClosurePtr)
                Env = static_cast<const VmNativeBox*>(ClosurePtr)->ClosureEnvironment;
            if (!Env && VmValue{ReceiverBits}.IsScriptObject())
                Env = VmValue{ReceiverBits}.AsScriptObject()->GetTypeDescriptor();
            try
            {
                if (auto* Bound = Machine.BindType(*Owner, Sig.Children[Param], Env))
                    Expected = Bound->Text();
            }
            catch (...)
            {
            }
        }
    }
    auto Imported = Machine.ImportValue(Value::Error("expected " + Expected));
    if (Imported.IsRaised())
        Imported = VmValue::FromNative(Imported.NativeBox());
    RecordErrorOrigin(Machine, CallerFn, Pc, Imported);
    A->PendingError = Imported.Bits;
}

uint64_t RuntimeBridge::CallAny(FeatherNativeActivation* A, uint32_t Function, uint32_t Pc, const uint64_t* Window,
                                uint32_t Count, uint32_t Method) noexcept
{
    if (!A || !A->Context || !A->Constants || !Window)
        return UINT64_MAX;
    static thread_local uint32_t CallAnyDepth = 0;
    if (CallAnyDepth >= 64)
        return UINT64_MAX;
    const auto Entry = ActiveConstants(A)[Function];
    if (!Entry.IsNativeObject() || !Entry.NativeBox()->Script)
        return UINT64_MAX;
    const auto& Fn = *Entry.NativeBox()->Script;
    if (!IsAotFunction(&Fn) && A->DepthBudget < 2)
        return UINT64_MAX;
    if (!Fn.Body->Code.empty() && Pc >= Fn.Body->Code.size())
        return UINT64_MAX;
    const auto I = ResolveInstruction(A, Fn, Pc);
    const unsigned Head = Method && VmValue{Window[0]}.IsNull();
    // SSA supplies default operands to workers, but reflection and the caller
    // window describe only the arguments actually present at this bytecode PC.
    if (I.Code == Op::Call || I.Code == Op::CallGlobal || I.Code == Op::CallDirect)
        Count = std::min<uint32_t>(Count, Head + 1u + I.BC.C);
    if (Head >= Count)
        return UINT64_MAX;
    auto& D = *static_cast<Vm::Dispatch*>(A->Context);
    auto FailError = [&](Vm& Machine, const Value& ErrValue) -> uint64_t
    {
        auto Imported = Machine.ImportValue(ErrValue);
        if (Imported.IsRaised())
            Imported = VmValue::FromNative(Imported.NativeBox());
        RecordErrorOrigin(Machine, Fn, Pc, Imported);
        A->PendingError = Imported.Bits;
        return FEATHER_NATIVE_ERROR;
    };
    return WithNativeRoots(
        A, Window, Count,
        [&](Vm& Machine) -> uint64_t
        {
            VmValue Callable{Window[Head]};
            if (Callable.IsRaised())
            {
                auto Plain = VmValue::FromNative(Callable.NativeBox());
                RecordErrorOrigin(Machine, Fn, Pc, Plain);
                A->PendingError = Plain.Bits;
                return FEATHER_NATIVE_ERROR;
            }
            for (unsigned J = Head + 1; J < Count; ++J)
            {
                VmValue Arg{Window[J]};
                if (Arg.IsRaised())
                {
                    auto Plain = VmValue::FromNative(Arg.NativeBox());
                    RecordErrorOrigin(Machine, Fn, Pc, Plain);
                    A->PendingError = Plain.Bits;
                    return FEATHER_NATIVE_ERROR;
                }
            }
            Machine.MaybeCollectGarbage();
            const unsigned ArgCount = Count - Head - 1;
            const auto* RawArgs = reinterpret_cast<const VmValue*>(Window + Head + 1);
            if (Callable.IsNativeObject())
            {
                auto* Box = Callable.NativeBox();
                auto* Native = Box->Object.get();
                if (const auto* Fast = Box->FastNative;
                    Fast && (I.Code != Op::CallScalar || I.BC.B == Fast->Signature))
                {
                    VmValue Out;
                    ActiveRunGuard Guard(Machine.ActiveNativeCalls);
                    if (Fast->TryInvoke(Fast->Entry, RawArgs, ArgCount, Out))
                        return Out.Bits;
                }
                if (const auto Raw = Box->GetRawNative(); Raw && I.Code != Op::CallScalar)
                {
                    VmValue Out;
                    ActiveRunGuard Guard(Machine.ActiveNativeCalls);
                    if (Raw(Machine, RawArgs, ArgCount, Out))
                        return Out.Bits;
                }
                if (auto* Prepared = dynamic_cast<ScriptObject::ArrayMethod::Prepared*>(Native))
                {
                    ActiveRunGuard Guard(Machine.ActiveNativeCalls);
                    auto Res = Prepared->CallWindow({RawArgs, ArgCount});
                    return Res.IsError() ? FailError(Machine, Res) : Machine.ImportValue(Res).Bits;
                }
                if (dynamic_cast<FunctionArgumentsFunction*>(Native))
                {
                    if (D.Context != &Fn)
                        return UINT64_MAX;
                    InlineValueBuffer<8> Args(ArgCount);
                    for (unsigned J = 0; J < ArgCount; ++J)
                        Args.Push(Machine.ExportValue(RawArgs[J]));
                    auto Res = Machine.CallNative(*Native, Args.Span());
                    return Res.IsError() ? FailError(Machine, Res) : Machine.ImportValue(Res).Bits;
                }
                if (!ClosureObject::FromObject(Native) && !Native->HasFlag(Object::Flag::ScriptFunction) &&
                    !dynamic_cast<GenericFactory*>(Native) && !dynamic_cast<BoundFunction*>(Native) &&
                    !dynamic_cast<InvokeFunction*>(Native))
                {
                    if (!Native->IsCallable())
                        return FailError(Machine, Value::Error("value is not callable"));
                    InlineValueBuffer<8> Args(ArgCount);
                    for (unsigned J = 0; J < ArgCount; ++J)
                        Args.Push(Machine.ExportValue(RawArgs[J]));
                    ActiveRunGuard DepthGuard(CallAnyDepth);
                    auto Res = Machine.CallNative(*Native, Args.Span());
                    return Res.IsError() ? FailError(Machine, Res) : Machine.ImportValue(Res).Bits;
                }
            }
            // 通用路径：支持脚本函数/闭包、GenericFactory、BoundFunction、InvokeFunction 与 meta:call。
            const TypeDescriptor* Environment = nullptr;
            Value Target = Machine.ExportValue(Callable);
            std::vector<Value> Args;
            Args.reserve(ArgCount);
            for (unsigned J = 0; J < ArgCount; ++J)
                Args.push_back(Machine.ExportValue(RawArgs[J]));
            std::vector<RootHandle> Roots;
            Roots.push_back(Machine.AddToRoot(Target));
            for (const auto& Arg : Args)
                Roots.push_back(Machine.AddToRoot(Arg));
            for (unsigned Depth = 0; Depth < 64; ++Depth)
            {
                if (Target.GetType() != ValueType::Object)
                    return FailError(Machine, Value::Error("value is not callable"));
                if (Target.IsScriptObject())
                {
                    auto* Meta = Machine.FindScriptMethod(*Target.AsScriptObject(), "meta:call");
                    if (!Meta)
                        return FailError(Machine, Value::Error("value is not callable"));
                    Args.insert(Args.begin(), Target);
                    Target = Machine.ExportValue(*Meta);
                    Roots.push_back(Machine.AddToRoot(Target));
                }
                auto* Native = Target.AsNativeObject().get();
                if (!Native->IsCallable())
                    return FailError(Machine, Value::Error("value is not callable"));
                if (auto* Factory = dynamic_cast<GenericFactory*>(Native))
                {
                    Environment = &Factory->Environment();
                    Target = Factory->Target();
                    Roots.push_back(Machine.AddToRoot(Target));
                    continue;
                }
                if (auto* Bound = dynamic_cast<BoundFunction*>(Native))
                {
                    Target = Bound->Expand(Args);
                    Roots.push_back(Machine.AddToRoot(Target));
                    for (const auto& Arg : Args)
                        Roots.push_back(Machine.AddToRoot(Arg));
                    continue;
                }
                if (dynamic_cast<InvokeFunction*>(Native))
                {
                    if (Depth == 63)
                        return FailError(Machine, Value::Error("Invoke forwarding limit exceeded"));
                    if (auto Failure = InvokeFunction::Expand(Args, Target, Args); Failure.IsError())
                        return FailError(Machine, Failure);
                    Roots.push_back(Machine.AddToRoot(Target));
                    for (const auto& Arg : Args)
                        Roots.push_back(Machine.AddToRoot(Arg));
                    continue;
                }
                if (dynamic_cast<FunctionArgumentsFunction*>(Native))
                {
                    if (D.Context != &Fn)
                        return UINT64_MAX;
                    auto Res = Machine.CallNative(*Native, Args);
                    return Res.IsError() ? FailError(Machine, Res) : Machine.ImportValue(Res).Bits;
                }
                auto* Closure = ClosureObject::FromObject(Native);
                if (Closure || Native->HasFlag(Object::Flag::ScriptFunction))
                {
                    const uint32_t Consumed =
                        D.Execution.NativeEntryBudget > A->DepthBudget ? D.Execution.NativeEntryBudget - A->DepthBudget
                                                                       : 0u;
                    if (TotalFrameDepth(&D.Execution) + Consumed >= FrameStack::Limit)
                    {
                        if (!Machine.FaultLocation)
                        {
                            if (auto Source = LocationAt(*Fn.Body, Pc))
                            {
                                Source->ModuleId = Fn.Instance ? Fn.Instance->Id : std::string{};
                                Machine.FaultLocation = Source;
                            }
                        }
                        D.Execution.AllocationException =
                            std::make_exception_ptr(std::runtime_error("VM call depth exceeded"));
                        return UINT64_MAX;
                    }
                    struct RestoreNativeDepth
                    {
                        uint32_t& DepthSlot;
                        uint32_t SavedDepth;
                        uint32_t& BudgetSlot;
                        uint32_t SavedBudget;
                        ~RestoreNativeDepth()
                        {
                            DepthSlot = SavedDepth;
                            BudgetSlot = SavedBudget;
                        }
                    } DepthRestore{D.Execution.NativeDepth, D.Execution.NativeDepth, A->DepthBudget, A->DepthBudget};
                    D.Execution.NativeDepth += Consumed;
                    ExecutionState SubExec;
                    SubExec.GcParent = &D.Execution;
                    auto FunctionVal = Closure ? Value::FromObject(Closure->Function) : Target;
                    InitializeFrame(Machine, SubExec, Machine.ImportValue(FunctionVal), Args, Closure);
                    auto& Frame = SubExec.Frames.back();
                    if (Environment)
                    {
                        Frame.Flags |= Frame::HasTypeEnvironment;
                        Frame.EnsureExtras().Environment = Environment;
                    }
                    if (Frame.Runtime->CheckParameters)
                    {
                        auto CheckErr = CheckArguments(Machine, *Frame.Runtime, Frame.OriginalArguments(SubExec.Values),
                                                       FrameTypeEnvironment(Frame, SubExec.Values.data()));
                        if (CheckErr.IsError())
                            return FailError(Machine, CheckErr);
                    }
                    ActiveRunGuard DepthGuard(CallAnyDepth);
                    auto Res = Machine.Execute(SubExec, true);
                    return Res.IsError() ? FailError(Machine, Res) : Machine.ImportValue(Res).Bits;
                }
                struct RestoreEnv
                {
                    const TypeDescriptor*& Slot;
                    const TypeDescriptor* Saved;

                    ~RestoreEnv()
                    {
                        Slot = Saved;
                    }
                } GuardEnv{Machine.NativeEnvironment, std::exchange(Machine.NativeEnvironment, Environment)};

                ActiveRunGuard DepthGuard(CallAnyDepth);
                auto Res = Machine.CallNative(*Native, Args);
                return Res.IsError() ? FailError(Machine, Res) : Machine.ImportValue(Res).Bits;
            }
            return FailError(Machine, Value::Error("Invoke forwarding limit exceeded"));
        });
}

// 原生尾调用蹦床：符合条件时原地替换当前物理帧并返回 FEATHER_NATIVE_TAIL_EXIT；
// 否则经 CallAny 执行并返回 FEATHER_NATIVE_RETURN_EXIT 或 FEATHER_NATIVE_ERROR_EXIT。
uint32_t RuntimeBridge::PrepareTailCall(FeatherNativeActivation* A, uint32_t Function, uint32_t Pc,
                                        const uint64_t* Window, uint32_t Count, uint32_t Method) noexcept
{
    if (!A || !A->Context || !A->Constants || !Window)
        return Pc;
    const auto Entry = ActiveConstants(A)[Function];
    if (!Entry.IsNativeObject() || !Entry.NativeBox()->Script)
        return Pc;
    const auto& Fn = *Entry.NativeBox()->Script;
    const auto I = ResolveInstruction(A, Fn, Pc);
    const unsigned Head = Method && VmValue{Window[0]}.IsNull();
    // SSA supplies default operands to workers, but reflection and the caller
    // window describe only the arguments actually present at this bytecode PC.
    if (I.Code == Op::Call || I.Code == Op::CallGlobal || I.Code == Op::CallDirect)
        Count = std::min<uint32_t>(Count, Head + 1u + I.BC.C);
    if (Head >= Count)
        return Pc;
    auto& D = *static_cast<Vm::Dispatch*>(A->Context);
    uint32_t Outcome = UINT32_MAX;
    WithNativeRoots(
        A, Window, Count,
        [&](Vm& Machine) -> uint64_t
        {
            const VmValue Callable{Window[Head]};
            if (Callable.IsRaised())
            {
                FailNativeErrorValue(A, Machine, Fn, Pc, Callable);
                Outcome = FEATHER_NATIVE_ERROR_EXIT;
                return 0;
            }
            const unsigned ArgCount = Count - Head - 1;
            const auto* RawArgs = reinterpret_cast<const VmValue*>(Window + Head + 1);
            for (unsigned J = 0; J < ArgCount; ++J)
            {
                if (RawArgs[J].IsRaised())
                {
                    FailNativeErrorValue(A, Machine, Fn, Pc, RawArgs[J]);
                    Outcome = FEATHER_NATIVE_ERROR_EXIT;
                    return 0;
                }
            }
            Machine.MaybeCollectGarbage();
#ifndef FEATHER_TYPE_CONTRACTS
            if (A->TailReusable && !(D.Current->Flags & Frame::SlowReturnMask) && Callable.IsNativeObject())
            {
                auto* Native = Callable.AsNativeObject();
                if (!ClosureObject::FromObject(Native))
                    if (auto* FnObj = FunctionObject::FromObject(Native))
                    {
                        const auto& Callee = FnObj->Runtime;
#if FEATHER_ENABLE_AOT
                        if (Callee.AotEntry && !Callee.Body->CaptureCount && ArgCount == Callee.SimpleArity)
                        {
                            if (Callee.CheckParameters && !(I.Flags & Instruction::ArgumentsProven))
                            {
                                auto CheckErr = CheckArguments(Machine, Callee, {RawArgs, ArgCount}, nullptr);
                                if (CheckErr.IsError())
                                {
                                    FailNativeError(A, Machine, Fn, Pc, CheckErr);
                                    Outcome = FEATHER_NATIVE_ERROR_EXIT;
                                    return 0;
                                }
                            }
                            std::array<VmValue, 16> InlineArgs;
                            std::vector<VmValue> Overflow;
                            const VmValue* SrcArgs = nullptr;
                            if (ArgCount <= InlineArgs.size())
                            {
                                for (unsigned J = 0; J < ArgCount; ++J)
                                    InlineArgs[J] = RawArgs[J];
                                SrcArgs = InlineArgs.data();
                            }
                            else
                            {
                                Overflow.assign(RawArgs, RawArgs + ArgCount);
                                SrcArgs = Overflow.data();
                            }
                            const auto Locals = D.Current->LocalsBase;
                            const auto End = std::size_t{Locals} + Callee.RegisterCount;
                            if (End > D.Values.size())
                                D.Values.resize(End);
                            for (unsigned J = 0; J < ArgCount; ++J)
                                D.Values[Locals + J] = SrcArgs[J];
                            FrameStack::Clear(D.Values, Locals + ArgCount, Locals + Callee.EntryClearEnd);
                            D.Current->Runtime = D.Context = &Callee;
                            D.Current->SavedIp = Callee.Code ? Callee.Code + 1 : nullptr;
                            D.ResumeIp = Callee.Code;
                            D.R = D.Values.data() + Locals;
                            A->Constants = Callee.Constants;
                            Outcome = FEATHER_NATIVE_TAIL_EXIT;
                            return 0;
                        }
#endif
                    }
            }
#endif
            return 0;
        });
    if (Outcome != UINT32_MAX)
        return Outcome;
    auto Res = CallAny(A, Function, Pc, Window, Count, Method);
    if (Res == FEATHER_NATIVE_ERROR)
        return FEATHER_NATIVE_ERROR_EXIT;
    if (Res == UINT64_MAX)
        return D.Execution.AllocationException ? FEATHER_NATIVE_TRANSFER : Pc;
    A->ReturnValue = Res;
    return FEATHER_NATIVE_RETURN_EXIT;
}

#if FEATHER_ENABLE_INTERPRETER
// JIT/AOT 去优化退出准备：将编译态下的直接/内联调用帧参数与寄存器快照暂存到 DirectValues，供 ResumeDirect
// 重建解释器帧栈。
uint64_t* RuntimeBridge::BeginDirectExit(FeatherNativeActivation* A, uint32_t Function, uint32_t Pc,
                                         const void* ClosureBox) noexcept
{
    if (!A)
        return nullptr; // A replayable callback resumes through its ordinary VM entry.
    auto& E = A->Context->Execution;
    if (E.NativeException)
        return nullptr;
    try
    {
        // Save the original actuals separately from mutable locals.
        auto* Target = ActiveConstants(A)[Function].NativeBox()->Script;
        const auto& Body = *Target->Body;
        const auto* Closure =
            ClosureBox ? ClosureObject::FromObject(static_cast<const VmNativeBox*>(ClosureBox)->Object.get()) : nullptr;
        auto Offset = E.DirectValues.size();
        E.DirectValues.resize(Offset + Body.ParameterCount + Body.MaxRegisters, VmValue::NullTag);
        E.DirectFrames.push_back({Target, Pc, Body.ParameterCount, Closure, Offset});
        return E.DirectValues.data() + Offset;
    }
    catch (...)
    {
        E.NativeException = std::current_exception();
        return nullptr;
    }
}

// 按逆序将 DirectFrames 中的编译态帧逐层还原为解释器物理 Frame，并交回目标 PC 继续执行。
uint32_t RuntimeBridge::ResumeDirect(FeatherNativeActivation* A, uint32_t CallPc) noexcept
{
    auto& E = A->Context->Execution;
    if (CallPc == FEATHER_NATIVE_TRANSFER)
    {
        if (E.NativeException)
        {
            E.DirectFrames.clear();
            E.DirectValues.clear();
            return FEATHER_NATIVE_TRANSFER;
        }
        if (E.DirectFrames.empty())
            return 0;
        auto& Top = E.DirectFrames.back();
        auto* Buffer = E.DirectValues.data() + Top.Offset;
        auto& D = *static_cast<Vm::Dispatch*>(A->Context);
        std::copy(Buffer + Top.Arguments, E.DirectValues.data() + E.DirectValues.size(),
                  reinterpret_cast<uint64_t*>(D.R));
        E.DirectValues.resize(Top.Offset);
        CallPc = Top.Pc;
        E.DirectFrames.pop_back();
        if (E.DirectFrames.empty())
            return CallPc;
    }
    for (auto J = E.DirectFrames.size(); J && !E.NativeException; --J)
    {
        auto& S = E.DirectFrames[J - 1];
        auto* Buffer = E.DirectValues.data() + S.Offset;
        auto* Window = static_cast<uint64_t*>(RestoreFrame(A, CallPc, S.Target, Buffer, S.Arguments, S.Closure));
        if (!Window)
            break;
        std::copy(Buffer + S.Arguments, E.DirectValues.data() + E.DirectValues.size(), Window);
        E.DirectValues.resize(S.Offset);
        CallPc = S.Pc;
    }
    E.DirectFrames.clear();
    E.DirectValues.clear();
    auto& D = *static_cast<Vm::Dispatch*>(A->Context);
    if (!E.NativeException && D.Context->Code && Codegen::FallbackStats::Track(IsAotFunction(D.Context))) [[unlikely]]
        Codegen::FallbackStats::Instance().RecordResumeDirect(D.Context->Code[CallPc].Code);
    return E.NativeException ? FEATHER_NATIVE_TRANSFER : ResumeAt(A, CallPc);
}

uint32_t RuntimeBridge::ResumeAt(FeatherNativeActivation* A, uint32_t Pc) noexcept
{
    auto& D = *static_cast<Vm::Dispatch*>(A->Context);
    try
    {
        if (D.Context->Code)
        {
            D.ResumeIp = D.Fetched = D.Context->Code + Pc;
            D.Current->SavedIp = D.Fetched + 1;
        }
        else
        {
            D.ResumeIp = D.Fetched = nullptr;
            D.Current->SavedIp = nullptr;
            D.Execution.NativeException = std::make_exception_ptr(
                std::runtime_error("bytecode-free .fnc attempted interpreter fallback; recompile with --keep-bytecode"));
        }
    }
    catch (...)
    {
        D.Execution.NativeException = std::current_exception();
    }
    return FEATHER_NATIVE_TRANSFER;
}

void* RuntimeBridge::RestoreInline(FeatherNativeActivation* A, uint32_t CallPc, uint32_t Function,
                                   const uint64_t* Arguments, uint32_t Count) noexcept
{
    return RestoreFrame(A, CallPc, ActiveConstants(A)[Function].NativeBox()->Script, Arguments, Count, nullptr);
}

// 将单个编译期内联帧或直接帧精确重建为解释器 Frame（含尾调用帧替换与闭包恢复），确保异常展开与调试栈一致。
void* RuntimeBridge::RestoreFrame(FeatherNativeActivation* A, uint32_t CallPc, const FunctionRuntime* Target,
                                  const uint64_t* Arguments, uint32_t Count, const ClosureObject* Closure) noexcept
{
    auto& D = *static_cast<Vm::Dispatch*>(A->Context);
    ResumeAt(A, CallPc);
    if (D.Execution.NativeException)
        return nullptr;
    try
    {
        const auto& I = *D.Fetched;
        auto W = ScriptCallWindow::Decode(I, D.R);
        // The suspended inline caller can omit the consumed method head.
        if (I.Code == Op::CallMethod)
            W.First = W.Base + 1 + (Count == I.BC.C);
        // SSA supplies default operands to workers, but reflection and the caller
        // window describe only the arguments actually present at this bytecode PC.
        if (I.Code == Op::Call || I.Code == Op::CallGlobal || I.Code == Op::CallDirect)
            Count = I.BC.C;
        W.Count = Count;
        if (!Closure && I.Code == Op::Call && Target->Body->CaptureCount && D.R[W.Base].IsNativeObject())
        {
            auto* Candidate = ClosureObject::FromObject(D.R[W.Base].AsNativeObject());
            if (Candidate && &Candidate->Function->Runtime == Target)
                Closure = Candidate;
        }
        for (unsigned J = 0; J < Count; ++J)
            D.R[W.First + J] = VmValue{Arguments[J]};
        const auto Base = D.Current->LocalsBase;
        if (!Closure && !Target->Body->CaptureCount && (I.Flags & Instruction::Tail))
        {
            // Recreate the same logical stack as dispatch, including tail-frame replacement.
            auto VerifiedCall = I;
            VerifiedCall.Flags |= Instruction::ArgumentsProven;
            D.EnterScript(VerifiedCall, *Target, W, false);
            return D.R;
        }
        D.Enter(*Target, Base + W.Base, Base + W.First, Count,
                I.Flags & Instruction::Discard ? Frame::Continuation::Discard : Frame::Continuation::Result, I.A,
                nullptr, Closure, true, true);
        return D.R;
    }
    catch (...)
    {
        D.Execution.NativeException = std::current_exception();
        return nullptr;
    }
}

uint32_t RuntimeBridge::UnwindAt(FeatherNativeActivation* A, uint32_t Pc) noexcept
{
    auto& D = *static_cast<Vm::Dispatch*>(A->Context);
    if (D.Context->Code && Codegen::FallbackStats::Track(IsAotFunction(D.Context))) [[unlikely]]
        Codegen::FallbackStats::Instance().RecordUnwindAt(D.Context->Code[Pc].Code);
    ResumeAt(A, Pc);
    if (!D.Execution.NativeException)
    {
        try
        {
            D.Rare(*D.Fetched);
        }
        catch (...)
        {
            D.Execution.NativeException = std::current_exception();
        }
    }
    return FEATHER_NATIVE_TRANSFER;
}

void* RuntimeBridge::ReleaseInline(FeatherNativeActivation* A, uint32_t Count) noexcept
{
    auto& D = *static_cast<Vm::Dispatch*>(A->Context);
    while (Count--)
    {
        ReleaseExtras(D.Frames.back(), D.Frames.size());
        D.Frames.Pop();
    }
    D.SyncFrame();
    return D.R;
}

void* RuntimeBridge::StepState(FeatherNativeActivation* A, uint32_t Pc, const uint64_t* Roots, uint32_t Count,
                               uint32_t PollOnly, uint32_t* Next) noexcept
{
    auto& D = *static_cast<Vm::Dispatch*>(A->Context);
    FeatherRootSpan Span{D.Execution.NativeRoots, Roots, Count};

    struct Restore
    {
        ExecutionState& Execution;
        const FeatherRootSpan* Parent;

        ~Restore()
        {
            Execution.NativeRoots = Parent;
        }
    } RestoreRoots{D.Execution, Span.Parent};

    D.Execution.NativeRoots = &Span;
    if (PollOnly)
    {
        try
        {
            D.Machine.MaybeCollectGarbage();
            return D.R;
        }
        catch (...)
        {
            D.Execution.NativeException = std::current_exception();
            return nullptr;
        }
    }
    if (D.Context->Code && Codegen::FallbackStats::Track(IsAotFunction(D.Context))) [[unlikely]]
        Codegen::FallbackStats::Instance().RecordStepState(D.Context->Code[Pc].Code, false);
    ResumeAt(A, Pc);
    if (D.Execution.NativeException)
        return nullptr;
    try
    {
        D.Machine.MaybeCollectGarbage();
        auto& I = *D.Fetched;
        *Next = Pc + 1;
        if (I.Code == Op::ArrayAppend)
        {
            if (!D.R[I.A].AsScriptObject()->AppendArrayValue(D.Checked(D.R[I.BC.B])))
                D.Raise(Value::Error("invalid array element"));
            return D.R;
        }
        if (I.Code == Op::CallStringMethod || I.Code == Op::CallBufferMethod)
        {
            D.CallBuiltin(I);
            return D.R;
        }
        if (I.Code == Op::NewInstance)
        {
            D.R[I.A] = VmValue::FromScript(D.NewInstance(*D.Context, Pc));
            return D.R;
        }
        if (I.Code == Op::NewArray || I.Code == Op::NewObject || I.Code == Op::NewTypedInstance)
        {
            D.Rare(I);
            return D.R;
        }
        if (Bytecode::IsFixedCall(I.Code) || I.Code == Op::CallScalar || I.Code == Op::Call ||
            I.Code == Op::CallMethod || I.Code == Op::CallGlobal)
        {
            const auto W = ScriptCallWindow::Decode(I, D.R);
            auto Target = D.CallTarget(I, W);
            if (Target.IsNativeObject() && Target.NativeBox()->Script)
                return D.FrameCall(*Target.NativeBox()->Script, W, A->DepthBudget);
        }
        auto Depth = D.Frames.size();
        auto Runtime = D.Context;
        FeatherStepResult Result{};
        D.Run<true>(false, &Result);
        if (D.Frames.size() != Depth || D.Context != Runtime)
            return nullptr;
        *Next = Result.NextPc;
        return D.R;
    }
    catch (...)
    {
        D.PublishFaultPc();
        D.Execution.NativeException = std::current_exception();
        return nullptr;
    }
}
#else
static void RecordDisabledInterpreterFallback(FeatherNativeActivation* A) noexcept
{
    if (!A || !A->Context)
        return;
    auto& E = A->Context->Execution;
    if (!E.NativeException && !E.AllocationException)
        E.NativeException = std::make_exception_ptr(
            std::runtime_error("interpreter fallback is disabled in libfeather_runtime"));
}

uint64_t* RuntimeBridge::BeginDirectExit(FeatherNativeActivation* A, uint32_t, uint32_t, const void*) noexcept
{
    RecordDisabledInterpreterFallback(A);
    return nullptr;
}

uint32_t RuntimeBridge::ResumeDirect(FeatherNativeActivation* A, uint32_t) noexcept
{
    RecordDisabledInterpreterFallback(A);
    return FEATHER_NATIVE_TRANSFER;
}

uint32_t RuntimeBridge::ResumeAt(FeatherNativeActivation* A, uint32_t) noexcept
{
    RecordDisabledInterpreterFallback(A);
    return FEATHER_NATIVE_TRANSFER;
}

void* RuntimeBridge::RestoreInline(FeatherNativeActivation* A, uint32_t, uint32_t, const uint64_t*, uint32_t) noexcept
{
    RecordDisabledInterpreterFallback(A);
    return nullptr;
}

uint32_t RuntimeBridge::UnwindAt(FeatherNativeActivation* A, uint32_t) noexcept
{
    RecordDisabledInterpreterFallback(A);
    return FEATHER_NATIVE_TRANSFER;
}

void* RuntimeBridge::ReleaseInline(FeatherNativeActivation* A, uint32_t) noexcept
{
    RecordDisabledInterpreterFallback(A);
    return nullptr;
}

void* RuntimeBridge::StepState(FeatherNativeActivation* A, uint32_t, const uint64_t* Roots, uint32_t Count,
                               uint32_t PollOnly, uint32_t*) noexcept
{
    if (!PollOnly)
    {
        RecordDisabledInterpreterFallback(A);
        return nullptr;
    }
    auto& D = *static_cast<Vm::Dispatch*>(A->Context);
    FeatherRootSpan Span{D.Execution.NativeRoots, Roots, Count};

    struct Restore
    {
        ExecutionState& Execution;
        const FeatherRootSpan* Parent;

        ~Restore()
        {
            Execution.NativeRoots = Parent;
        }
    } RestoreRoots{D.Execution, Span.Parent};

    D.Execution.NativeRoots = &Span;
    try
    {
        D.Machine.MaybeCollectGarbage();
        return D.R;
    }
    catch (...)
    {
        D.PublishFaultPc();
        D.Execution.NativeException = std::current_exception();
        return nullptr;
    }
}

Value Vm::Dispatch::RunNativeLoop(bool OuterRun)
{
    for (;;)
    {
        if (!HasNative(*Context))
            throw std::runtime_error("interpreter is disabled; function has no AOT native entry");
        if (Machine.CollectionPending) [[unlikely]]
            Machine.CollectGarbageIfSafe();
        FeatherNativeActivation Activation{this,
                                           static_cast<uint32_t>(std::min<size_t>(FrameStack::Limit - Frames.size(),
                                                                                  64u))};
        const auto Exit = RunNative(Activation, 0u);
        if (Exit == FEATHER_NATIVE_TAIL_EXIT)
        {
            NativeTail = false;
            continue;
        }
        if (Exit == FEATHER_NATIVE_RETURN_EXIT)
        {
            auto Returned = ReturnNativeValue(VmValue{Activation.ReturnValue});
            auto& Finished = Leave(Returned);
            if (Frames.empty())
                return FinishRun(Finished, Returned, OuterRun);
            continue;
        }
        if (Exit == FEATHER_NATIVE_TRANSFER)
        {
            if (Execution.NativeException)
                std::rethrow_exception(std::exchange(Execution.NativeException, {}));
            NativeTail = false;
            continue;
        }
        throw std::runtime_error("interpreter is disabled; bytecode-free .fnc attempted interpreter fallback");
    }
}
#endif

#endif

// VM 执行总入口：管理外层运行计数、指令配额、JIT 回调预算与活跃执行栈切换，并在循环中捕获 ScriptFault 完成 try/catch
// 栈展开。
Value Vm::Execute(ExecutionState& Execution, bool CheckedCallback)
{
    if (ActiveRuns == 0)
    {
        FaultLocation.reset();
        FaultException = {};
        FaultObject = nullptr;
        for (auto It = ErrorLocations.begin(); It != ErrorLocations.end();)
        {
            if (It->second.Lifetime.expired())
                It = ErrorLocations.erase(It);
            else
                ++It;
        }
    }
    const bool OuterRun = ActiveRuns == 0;
    if (OuterRun)
    {
        InstructionsRemaining = InstructionLimit;
    }
    std::optional<ActiveRunGuard> Guard;
    if (!Execution.GcParent)
        Guard.emplace(ActiveRuns);
#if FEATHER_ENABLE_JIT
    auto& Budget = Lifetime->CallbackBudget;

    struct RestoreBudget
    {
        uint32_t& Slot;
        uint32_t Previous;

        ~RestoreBudget()
        {
            Slot = Previous;
        }
    } CallbackScope{Budget, Budget};

    Budget = 0;
    bool CompiledCallbacks = GetJitMode() != JitMode::Off;
#if FEATHER_ENABLE_AOT
    CompiledCallbacks |= Lifetime->HasAot;
#endif
    if (CompiledCallbacks && !HasDebugger() && InstructionsRemaining == SIZE_MAX &&
        ActiveRuns + GcSuppressionDepth < 64)
        Budget = 64 - ActiveRuns - GcSuppressionDepth;
#endif
    auto* PreviousExecution = ActiveExecution;
    ActiveExecution = &Execution;

    struct RestoreExecution
    {
        ExecutionState*& Target;
        ExecutionState* Previous;

        ~RestoreExecution()
        {
            Target = Previous;
        }
    } Restore{ActiveExecution, PreviousExecution};

    auto& Frames = Execution.Frames;
    auto& Values = Execution.Values;
    auto& CallArguments = Execution.CallArguments;
    Dispatch D{{*this, Execution}, Frames, Values, CallArguments};
    D.SyncFrame();
    D.ResumeIp = D.Context->Code;
    D.Fetched = D.ResumeIp;
    try
    {
        if (!CheckedCallback && D.Context->CheckParameters)
        {
            auto Error = CheckArguments(*this, *D.Context, D.Current->OriginalArguments(Values),
                                        FrameTypeEnvironment(*D.Current, D.R));
            if (Error.IsError())
            {
                D.ReportError(ImportValue(Error), DebugErrorOrigin::Operation);
#if FEATHER_ENABLE_DEBUGGER
                if (OuterRun)
                    NotifyDebugExecutionFinished(true);
#endif
                return Error;
            }
        }
        for (;;)
        {
            try
            {
#if FEATHER_ENABLE_INTERPRETER
#if FEATHER_ENABLE_AOT
                if (Lifetime->HasAot && !HasDebugger() && InstructionsRemaining == std::numeric_limits<size_t>::max())
                    return D.Run<false, true>(OuterRun);
#endif
#if FEATHER_ENABLE_JIT
                if (!HasDebugger() && InstructionsRemaining == std::numeric_limits<size_t>::max() &&
                    Lifetime->Jit.CurrentMode() != JitMode::Off)
                    return D.Run<false, true>(OuterRun);
#endif
                return D.Run(OuterRun);
#else
                if (InstructionsRemaining != std::numeric_limits<size_t>::max())
                    throw std::runtime_error("instruction budget requires interpreter support");
                return D.RunNativeLoop(OuterRun);
#endif
            }
            catch (ScriptFault& Fault)
            {
                CallArguments.clear();
                bool Handled = false;
                while (!Frames.empty())
                {
                    auto& Frame = Frames.back();
                    const auto& Regions = Frame.Runtime->Body->Handlers;
                    auto H = std::find_if(Regions.rbegin(), Regions.rend(), [&](const auto& Range)
                                          { return Frame.SitePc() >= Range.Start && Frame.SitePc() < Range.End; });
                    if (H != Regions.rend())
                    {
                        FrameStack::Clear(Values,
                                          Frame.LocalsBase + Frame.Runtime->Body->LocalCount + H->LiveTemporaries,
                                          Frame.Extent());
                        Fault.Error = VmValue::FromNative(Fault.Error.NativeBox());
                        Values[Frame.LocalsBase + H->CatchLocal] = Fault.Error;
                        D.SyncFrame();
                        D.ResumeIp = Frame.Runtime->Code + H->CatchPc;
                        Handled = true;
                        break;
                    }
                    if (Frame.Flags & Frame::SlowReturnMask)
                        ReleaseExtras(Frame, Frames.size());
                    FrameStack::Clear(Values, Frame.ReturnBase(), Frame.Extent());
                    Frames.Pop();
                }
                if (!Handled)
                {
#if FEATHER_ENABLE_DEBUGGER
                    if (OuterRun)
                        NotifyDebugExecutionFinished(true);
#endif
                    return ExportValue(Fault.Error);
                }
            }
        }
    }
    catch (const std::exception& Fault)
    {
        D.PublishFaultPc();
        auto Thrown = std::current_exception();
        if (FaultObject != &Fault || !FaultLocation)
        {
            FaultLocation = D.InstructionLocation();
        }
        FaultObject = &Fault;
        FaultException = std::move(Thrown);
#if FEATHER_ENABLE_DEBUGGER
        if (OuterRun)
            NotifyDebugExecutionFinished(true);
#endif
        throw;
    }
    catch (...)
    {
        D.PublishFaultPc();
        auto Thrown = std::current_exception();
        if (FaultException != Thrown || !FaultLocation)
        {
            FaultLocation = D.InstructionLocation();
        }
        FaultObject = nullptr;
        FaultException = std::move(Thrown);
#if FEATHER_ENABLE_DEBUGGER
        if (OuterRun)
            NotifyDebugExecutionFinished(true);
#endif
        throw;
    }
}

#if FEATHER_ENABLE_DEBUGGER
void Vm::ReachDebugSafePoint(ExecutionState& Execution)
{
    auto Controller = DebugController;
    ActiveRunGuard Guard(DebugCallbackSuppression);
    try
    {
        VmDebugContext Context(this, &Execution);
        Controller->OnSafePoint(Context);
    }
    catch (...)
    {
        if (DebugController == Controller)
            DebugController.reset();
    }
}

void Vm::ReachDebugError(ExecutionState& Execution, const Value& Error, DebugErrorOrigin Origin,
                         std::size_t InstructionPc)
{
    if (DebugCallbackSuppression != 0)
        return;
    auto Controller = DebugController;
    if (!Controller)
        return;
    ActiveRunGuard Guard(DebugCallbackSuppression);
    try
    {
        VmDebugContext Context(this, &Execution, InstructionPc);
        Controller->OnError(Context, Error, Origin);
    }
    catch (...)
    {
        if (DebugController == Controller)
            DebugController.reset();
    }
}

void Vm::NotifyDebugExecutionFinished(bool Faulted)
{
    if (DebugCallbackSuppression != 0)
        return;
    auto Controller = DebugController;
    if (!Controller)
        return;
    ActiveRunGuard Guard(DebugCallbackSuppression);
    try
    {
        Controller->OnExecutionFinished(Faulted);
    }
    catch (...)
    {
        if (DebugController == Controller)
            DebugController.reset();
    }
}
#endif

Value ReadLocalReference(const Value& V)
{
    return LocalReference::Read(V);
}

} // namespace Feather
