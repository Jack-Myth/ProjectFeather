#pragma once

#include "VmValue.hpp"
#include "../Codegen/Sites.h"
#include "../Codegen/RuntimeAbi.h"
#if FEATHER_ENABLE_AOT
#include "../Aot/Format.h"
#endif
#include <algorithm>

#include <unordered_set>

namespace Feather {
bool AcceptsReflectionType(std::string_view Type, const Value& Input);
namespace Codegen { struct ReplayPlan; }

inline VmValue* ScriptObject::FindDictionarySlot(const VmString& Key) noexcept {
    auto Found = Members->find(Key);
    return Found == Members->end() ? nullptr : &Found->second;
}

inline bool ScriptObject::NeedsWriteBarrier(VmValue Input) const noexcept {
    return Input.IsScriptObject() && Age == ScriptAge::Old;
}

inline void ScriptObject::WriteBarrier(VmValue Input) noexcept {
    if (NeedsWriteBarrier(Input)) [[unlikely]] Owner->Remember(this);
}

inline void ScriptObject::AppendArrayValue(VmValue Input) {
    WriteBarrier(Input);
    Elements->push_back(Input);
#if FEATHER_ENABLE_CODEGEN
    // ArrayAdd changes the count and may relocate data. Publish both for the next native guard.
    ArrayView = {Elements->data(), Elements->size()};
#endif
}

inline std::optional<std::size_t> ScriptObject::GetArrayIndex(double Key) const {
    // Ordered range checks reject NaN and infinity before the integer conversion.
    if (!(Key >= 0 && Key < static_cast<double>(static_cast<std::ptrdiff_t>(Elements->size())))) return {};
    const auto Index = static_cast<std::ptrdiff_t>(Key);
    if (static_cast<double>(Index) != Key) return {};
    return Index;
}

struct ObjectShape {
    static constexpr std::size_t MaxFields = 64;
    static constexpr std::size_t MaxTransitions = 32;
    static constexpr std::size_t MaxVmShapes = 65536;

    std::unordered_map<ScriptObject::Key, std::uint32_t, ScriptObject::KeyHash, std::equal_to<>> FieldSlots;
    std::unordered_map<ScriptObject::Key, ObjectShape*, ScriptObject::KeyHash, std::equal_to<>> Transitions;
};

// Interpreter and native calls share this argument window, including the implicit method receiver.
struct ScriptCallWindow {
    unsigned Base, First, Count;

    static ScriptCallWindow Decode(const Instruction& I, const VmValue* Registers) {
        if (I.Code == Op::CallGlobal) return {I.A, I.A, I.BC.C};
        const unsigned Base = I.BC.B;
        const bool Method = I.Code == Op::CallMethod;
        const bool Field = Method && Registers[Base].IsNull();
        return {Base, Base + 1 + Field, I.BC.C + unsigned(Method && !Field)};
    }
};

namespace Jit {
struct NativeFunction;
using ReplayEntry = uint64_t (*)(VmValue* Window, uint32_t DepthBudget, const bool* CollectFlag);
using NativeEntry = uint32_t (*)(VmValue* Registers, FeatherNativeActivation* State);
}
class FunctionObject;
struct FunctionRuntime {
#if FEATHER_ENABLE_AOT
    mutable FeatherAotEntry AotEntry = nullptr;
    mutable std::shared_ptr<void> AotBinding;
#endif
#if FEATHER_ENABLE_JIT
    mutable unsigned Heat = 0;
    mutable bool CompileAttempted = false;
    mutable const Jit::NativeFunction* Native = nullptr;
#endif
    static FEATHER_API std::unique_ptr<std::uint64_t[]> AnalyzeRegisters(const FunctionPrototype& Body);
    FunctionRuntime(const FunctionObject* Function, const FunctionPrototype& Body, bool Writes, bool Rooted)
        : Function(Function), Body(&Body), Code(Body.Code.data()), RegisterCount(Body.MaxRegisters),
          SimpleArity(Rooted && !Writes && !Body.CaptureCount ? Body.ParameterCount : SIZE_MAX),
          WritesParameters(Writes), Rooted(Rooted), Initialized(AnalyzeRegisters(Body)) {}
    const FunctionObject* Function;
    const FunctionPrototype* Body;
    const Instruction* Code;
    const VmValue* Constants = nullptr;
    std::unordered_map<std::string, VmValue>* Globals = nullptr;
    ModuleInstance* Instance = nullptr;
    std::uint32_t RegisterCount;
    // Exact arity for calls that can borrow their arguments without further setup.
    std::size_t SimpleArity;
    bool WritesParameters;
    bool Rooted;
    // Indexed by reachable instruction PC. All paths to that PC agree on the materialized slots.
    // A null table selects eager clearing, including for hand-written code that reads an unwritten slot.
    std::unique_ptr<std::uint64_t[]> Initialized;

    mutable std::vector<Codegen::ShapeSite> ShapeCache;
    mutable std::vector<Codegen::LocalCastCache> CastShapes;
    mutable std::vector<Codegen::MethodSite> MethodCache;
    mutable std::vector<VmValue*> GlobalCache;
#if FEATHER_ENABLE_CODEGEN
    mutable Codegen::SiteView Sites;
    mutable std::vector<uint32_t> FieldBindings;
    Codegen::ReplayPlan BindNativeSites() const;
#endif
    uint32_t FieldBinding(uint32_t Pc) const {
#if FEATHER_ENABLE_CODEGEN
        if (!FieldBindings.empty()) return FieldBindings[Pc];
#endif
        return Pc;
    }
#if FEATHER_ENABLE_JIT
    mutable Jit::ReplayEntry Replay = nullptr;
    mutable Jit::ReplayEntry Pure = nullptr;
#endif
};

class FunctionObject : public NativeObject {
public:
    FunctionObject(std::shared_ptr<Module> Owner, std::shared_ptr<FunctionPrototype> Body, bool WritesParameters, bool Rooted = false)
        : Runtime(this, *Body, WritesParameters, Rooted), Owner(std::move(Owner)), Body(std::move(Body)) {
        Flags |= static_cast<std::uint8_t>(Flag::ScriptFunction);
    }
    FunctionRuntime Runtime;
    bool RegisteredForGc = false;
    FunctionObject(const FunctionObject&) = delete;
    FunctionObject& operator=(const FunctionObject&) = delete;
    static FunctionObject* FromObject(Object* Input) noexcept {
        return Input->HasFlag(Flag::ScriptFunction) ? static_cast<FunctionObject*>(Input) : nullptr;
    }
    ObjectType GetObjectType() const override { return ObjectType::Function; }
    bool IsCallable() const override { return true; }
    const FunctionPrototype& GetBody() const { return *Body; }
    const std::shared_ptr<Module>& GetOwner() const { return Owner; }
private:
    std::shared_ptr<Module> Owner;
    std::shared_ptr<FunctionPrototype> Body;
};

class ClosureObject final : public NativeObject {
public:
    ClosureObject(std::shared_ptr<FunctionObject> Function, std::span<const VmValue> Values);
    ObjectType GetObjectType() const override { return ObjectType::Function; }
    bool IsCallable() const override { return true; }
    static const ClosureObject* FromObject(const Object* Object) noexcept {
        return Object->HasFlag(Object::Flag::Closure) ? static_cast<const ClosureObject*>(Object) : nullptr;
    }
    const std::shared_ptr<FunctionObject> Function;
    const std::vector<VmValue> Captures;
};

inline FunctionObject* CallablePrototype(Object* Input) {
    if (auto* Closure = ClosureObject::FromObject(Input)) return Closure->Function.get();
    return FunctionObject::FromObject(Input);
}

struct ModuleInstance {
    enum class State { Loaded, Initializing, Initialized, Failed };
    std::string Id;
    std::shared_ptr<Module> Source;
    std::shared_ptr<const std::vector<std::uint8_t>> Identity;
    std::shared_ptr<Module> Program;
    std::vector<VmValue> ConstantValues;
    std::unordered_map<std::string, VmValue> Globals;
    std::unordered_set<std::string> Exports;
    VmValue Namespace;
    State Initialization = State::Loaded;
    VmValue InitializationError;
};

class ModuleNamespace final : public NativeObject {
public:
    explicit ModuleNamespace(std::weak_ptr<ModuleInstance> Owner) : Owner(std::move(Owner)) {}
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    Value GetMember(const Value& Key) override;
    Value SetMember(const Value& Key, const Value& Input) override;
    std::string GetModuleId() const;
private:
    std::weak_ptr<ModuleInstance> Owner;
};

struct Frame {
    enum Flag : std::uint8_t {
        DiscardResult = 1, HasContinuation = 2, HasSetterInput = 4,
        HasOwnedFunction = 8, HasLifetime = 16, HasArguments = 32
    };
    static constexpr unsigned SlowReturnMask = HasContinuation | HasSetterInput |
        HasOwnedFunction | HasLifetime | HasArguments;
    enum class Continuation : std::uint8_t {
        Result = 0, Discard = DiscardResult, MethodField = HasContinuation, IndexSetter = HasSetterInput
    };
    struct Extras {
        std::vector<VmValue> Arguments;
        std::shared_ptr<bool> ReferenceLifetime;
        std::shared_ptr<NativeObject> OwnedFunction;
        VmValue SetterInput;
    };

    // Keep the common x64 frame at 32 bytes. Optional state lives in Cold.
    const FunctionRuntime* Runtime = nullptr;
    std::unique_ptr<Extras> Cold;
    const Instruction* SavedIp = nullptr; // Resume directly here. SitePc() recovers the instruction for GC and handlers.
    std::uint32_t LocalsBase = 0; // At most 1024 windows of 65536 registers.
    std::uint16_t ResultRegister = 0;
    std::uint8_t HeaderSlots = 0; // Callable and optional field-call sentinel below the arguments.
    std::uint8_t Flags = 0;

    std::uint32_t SitePc() const {
        return static_cast<std::uint32_t>(SavedIp - Runtime->Code - 1);
    }
    std::size_t Extent() const {
        return LocalsBase + Runtime->RegisterCount;
    }
    std::size_t ReturnBase() const {
        return LocalsBase - HeaderSlots;
    }
    Extras& EnsureExtras() {
        if (!Cold) Cold = std::make_unique<Extras>();
        return *Cold;
    }
    std::span<const VmValue> OriginalArguments(std::span<const VmValue> Values) const {
        if (Flags & HasArguments) return Cold->Arguments;
        return Values.subspan(LocalsBase + Runtime->Body->CaptureCount, Runtime->Body->ParameterCount);
    }
    void SaveArguments(std::span<const VmValue> Args) {
        EnsureExtras().Arguments.assign(Args.begin(), Args.end());
        Flags |= HasArguments;
    }
};

// Only the active prefix is visible to the debugger and GC. Returned frames
// keep bounded buffer capacity at their depth for the next script call.
class FrameStack {
public:
    static constexpr size_t Limit = 1024;
    FrameStack() = default;
    FrameStack(const FrameStack&) = delete;
    FrameStack& operator=(const FrameStack&) = delete;

    std::size_t size() const { return Depth; }
    bool empty() const { return Depth == 0; }
    Frame& back() { return Slots[Depth - 1]; }
    const Frame& back() const { return Slots[Depth - 1]; }
    Frame& operator[](std::size_t Index) { return Slots[Index]; }
    const Frame& operator[](std::size_t Index) const { return Slots[Index]; }

    Frame& Enter() {
        if (Depth == Slots.size()) Grow();
        // Growth can relocate every frame, including the former top.
        return Slots[Depth++];
    }

    static void Clear(std::vector<VmValue>& Values, std::size_t First, std::size_t End) {
        if (First < End) std::fill(Values.begin() + First, Values.begin() + End, VmValue::Null());
    }
    void Pop() { --Depth; }
private:
    void Grow();
    std::vector<Frame> Slots;
    std::size_t Depth = 0;
};

struct NativeContext {
    Vm& Machine;
    ExecutionState& Execution;
};

struct ExecutionState {
#if FEATHER_ENABLE_CODEGEN
    std::exception_ptr NativeException;
#endif
    ExecutionState() { Values.reserve(512); }
    std::vector<VmValue> Values;
    std::vector<VmValue> CallArguments;
    FrameStack Frames;
};

} // namespace Feather
