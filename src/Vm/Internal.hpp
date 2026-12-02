#pragma once

#include "VmValue.hpp"
#if FEATHER_ENABLE_AOT
#include "../Aot/Format.hpp"
#endif
#include <algorithm>

#include <unordered_set>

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

inline void ScriptObject::AppendArrayValue(VmValue Input) {
    Elements->push_back(Input);
#if FEATHER_ENABLE_CODEGEN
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

namespace Jit {
struct NativeFunction;
struct Activation;
using NativeEntry = uint32_t (*)(VmValue* Registers, Activation* State);
}
class FunctionObject;
struct FunctionRuntime {
#if FEATHER_ENABLE_AOT
    mutable FeatherAotSites AotSites{};
    mutable FeatherAotEntry AotEntry = nullptr;
    mutable std::shared_ptr<void> AotLibrary;
#endif
#if FEATHER_ENABLE_JIT
    mutable unsigned Heat = 0;
    mutable bool CompileAttempted = false;
    mutable const Jit::NativeFunction* Native = nullptr;
#endif
    static std::unique_ptr<std::uint64_t[]> AnalyzeRegisters(const FunctionPrototype& Body);
    FunctionRuntime(const FunctionObject* Function, const FunctionPrototype& Body, bool Writes, bool Rooted)
        : Function(Function), Body(&Body), Code(Body.Code.data()), RegisterCount(Body.MaxRegisters),
          SimpleArity(Rooted && !Writes ? Body.ParameterCount : SIZE_MAX),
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

    // Each instruction uses its site for either a field slot or a checked type.
    struct ShapeSite {
        const ObjectShape* Shape = nullptr;
        std::uint32_t Index = UINT32_MAX; // Field slot or index into CastShapes.
        std::uint8_t AcceptedTypes = 0;
    };
    struct MethodEntry {
        // ObjectShape, native class, or the shared identity for array methods.
        const void* Receiver = nullptr;
        VmValue Target;
    };
    struct Method {
        inline static constexpr char ArrayReceiver = 0;
        std::array<MethodEntry, 4> Entries{};

        VmValue Find(const void* Receiver) const {
            for (const auto& Entry : Entries)
                if (Entry.Receiver == Receiver) return Entry.Target;
            return {};
        }
        void Insert(const void* Receiver, VmValue Target) {
            std::move_backward(Entries.begin(), Entries.end() - 1, Entries.end());
            Entries.front() = {Receiver, Target};
        }
    };
    static_assert(sizeof(Method) == 64);
    mutable std::vector<ShapeSite> ShapeCache;
    mutable std::vector<std::array<const ObjectShape*, 4>> CastShapes;
    mutable std::vector<Method> MethodCache;
    mutable std::vector<VmValue*> GlobalCache;
#if FEATHER_ENABLE_JIT
    mutable Jit::NativeEntry LeafEntry = nullptr;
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
        return Values.subspan(LocalsBase, Runtime->Body->ParameterCount);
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
