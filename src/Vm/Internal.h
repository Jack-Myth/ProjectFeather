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

namespace Feather {
bool AcceptsReflectionType(std::string_view Type, const Value& Input);

inline bool ScriptObject::NeedsWriteBarrier(VmValue Input) const noexcept {
    return Input.IsScriptObject() && Age == ScriptAge::Old;
}

inline void ScriptObject::WriteBarrier(VmValue Input) noexcept {
    if (NeedsWriteBarrier(Input)) [[unlikely]] Owner->Remember(this);
}

inline const TypeDescriptor* ScriptObject::ArrayElementType() const noexcept { return InstanceType->Children[1]; }

inline bool ScriptObject::AcceptsElement(VmValue Input) const {
    if (Input.IsRaised()) return false;
    if (ElementMask) return ElementMask == UINT8_MAX || (ElementMask & TypeBit(Input.ValueTypeTag()));
    return Owner->Accepts(*ArrayElementType(), Vm::ExportValue(Input));
}

inline void ScriptObject::PrepareArrayWrite(VmValue Input) {
    if (Elements().StoreMask != ElementMask && !(Elements().StoreMask & TypeBit(Input.ValueTypeTag()))) {
        WidenArray();
        Elements().StoreMask = ElementMask;
    }
}

inline VmValue ScriptObject::SetArrayValue(std::size_t Index, VmValue Input) {
    if (!AcceptsElement(Input)) return Input.IsRaised() ? Input : Owner->ImportValue(Value::Error("invalid array element"));
    CommitArrayWrite(Index, Input);
    return Input;
}

inline bool ScriptObject::AppendArrayValue(VmValue Input) {
    if (!AcceptsElement(Input)) return false;
    CommitArrayAppend(Input);
    return true;
}

inline void ScriptObject::CommitArrayWrite(std::size_t Index, VmValue Input) {
    PrepareArrayWrite(Input);
    Elements().Set(Index, Input);
    if (Elements().Kind == StorageKind::Boxed) WriteBarrier(Input);
}

inline void ScriptObject::CommitArrayAppend(VmValue Input) {
    PrepareArrayWrite(Input);
    if (Elements().Size == Elements().Capacity) GrowArray();
    Elements().Set(Elements().Size, Input);
    ++Elements().Size;
    if (Elements().Kind == StorageKind::Boxed) WriteBarrier(Input);
}

inline std::optional<std::size_t> ScriptObject::GetArrayIndex(double Key) const {
    // Ordered range checks reject NaN and infinity before the integer conversion.
    if (!(Key >= 0 && Key < static_cast<double>(static_cast<std::ptrdiff_t>(Elements().Size)))) return {};
    const auto Index = static_cast<std::ptrdiff_t>(Key);
    if (static_cast<double>(Index) != Key) return {};
    return Index;
}

struct ObjectShape {
    static constexpr std::size_t MaxFields = 64;
    static constexpr std::size_t MaxTransitions = 32;
    static constexpr std::size_t MaxVmShapes = 65536;

    std::size_t AllocationBytes = sizeof(ScriptObject) + ScriptObject::InlineSlotCount * sizeof(VmValue);
    const FieldStorageLayout* Layout = nullptr;
    const FieldLocation* Locations = nullptr;
    // Points into the VM's stable ClassLayouts map for the lifetime of every instance.
    const Vm::ClassLayout* Class = nullptr;
    std::unordered_map<ScriptObject::Key, std::uint32_t, ScriptObject::KeyHash, std::equal_to<>> FieldSlots;
    std::unordered_map<ScriptObject::Key, ObjectShape*, ScriptObject::KeyHash, std::equal_to<>> Transitions;
};

inline VmValue ScriptObject::ReadSlot(unsigned Slot) const {
    return Shape->Locations ? ReadSlot(Shape->Locations[Slot]) : Slots()[Slot];
}
inline VmValue ScriptObject::ReadSlot(FieldLocation Field) const {
    return ReadStorage(reinterpret_cast<const std::byte*>(InlineFields()) + Field.Offset, Field.Kind);
}
inline void ScriptObject::WriteSlot(unsigned Slot, VmValue Input) {
    WriteSlot(Shape->Locations[Slot], Input);
}
inline void ScriptObject::WriteSlot(FieldLocation Field, VmValue Input) {
    WriteStorage(reinterpret_cast<std::byte*>(InlineFields()) + Field.Offset, Field.Kind, Input);
    if (Field.Kind == StorageKind::Boxed) WriteBarrier(Input);
}

// Interpreter and native calls share this argument window, including the implicit method receiver.
struct ScriptCallWindow {
    unsigned Base, First, Count;

    static ScriptCallWindow Decode(const Instruction& I, const VmValue* Registers) {
        if (I.Code == Op::CallScalar) {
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

namespace Jit {
struct NativeFunction;
using NativeEntry = uint32_t (*)(VmValue* Registers, FeatherNativeActivation* State, uint32_t Pc);
}
class FunctionObject;
struct FunctionRuntime {
    FunctionRuntime(const FunctionObject* Function, const Module& Owner, const FunctionPrototype& Body, bool Rooted)
        : Code(Body.Code.data()),
          SimpleArity(Rooted && !Owner.Verification(Body).WritesParameters && !Body.CaptureCount ? Body.ParameterCount : SIZE_MAX),
          RegisterCount(Body.MaxRegisters), EntryClearEnd(Owner.Verification(Body).EntryClearEnd),
          ClearAfterCall(Owner.Verification(Body).ClearAfterCall),
          WritesParameters(Owner.Verification(Body).WritesParameters),
          CheckParameters(Body.NeedsParameterCheck()), Rooted(Rooted), Body(&Body),
          Verified(Owner.Verification(Body)), Function(Function) {}

    // Hot entry, dispatch and inline-cache fields stay in the first two cache lines.
    const Instruction* const Code;
    VmValue* Constants = nullptr;
#if FEATHER_ENABLE_CODEGEN
    mutable const Bytecode::VerifiedFunction::EntryKind* NativeEntries = nullptr;
#endif
#if FEATHER_ENABLE_AOT
    mutable FeatherAotEntry AotEntry = nullptr;
#endif
    const std::size_t SimpleArity; // Exact arity when the callee can borrow its arguments.
    const std::uint32_t RegisterCount;
    const unsigned EntryClearEnd;
#if FEATHER_ENABLE_JIT
    mutable unsigned Heat = 0;
#endif
    const bool ClearAfterCall;
    const bool WritesParameters;
    const bool CheckParameters;
    bool Rooted;
#if FEATHER_ENABLE_JIT
    mutable bool CompileAttempted = false;
#endif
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
    mutable Codegen::SiteView Sites;
    void BindSsaSites() const;
#endif
    // Cold metadata, reflection, FFI callback and AOT ownership fields.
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
    // Typed callable witnesses used only by native signature guards.
    std::map<const TypeDescriptor*, VmValue> ClosurePrototypes;
    mutable std::vector<Codegen::ExportSite> ExportSites;
    Codegen::ForeignSite* ForeignSites = nullptr;
    std::vector<Codegen::TypeGuard*> ParameterGuards;
    void BindParameterGuards();
};

class FunctionObject : public NativeObject {
public:
    FunctionObject(std::shared_ptr<const Module> Owner, std::uint32_t Constant, bool Rooted)
        : Runtime(this, *Owner, *Owner->Constants.at(Constant).Function, Rooted), Owner(std::move(Owner)) {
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
    const FunctionPrototype& GetBody() const { return *Runtime.Body; }
    const std::shared_ptr<const Module>& GetOwner() const { return Owner; }
private:
    std::shared_ptr<const Module> Owner;
};

class ClosureObject final : public NativeObject {
public:
    ClosureObject(std::shared_ptr<FunctionObject> Function, std::span<const VmValue> Values,
                  const TypeDescriptor* Environment = nullptr);
    ObjectType GetObjectType() const override { return ObjectType::Function; }
    bool IsCallable() const override { return true; }
    static const ClosureObject* FromObject(const Object* Object) noexcept {
        return Object->HasFlag(Object::Flag::Closure) ? static_cast<const ClosureObject*>(Object) : nullptr;
    }
    const std::shared_ptr<FunctionObject> Function;
    const TypeDescriptor* const Environment;
    ~ClosureObject() override;
    ClosureObject(const ClosureObject&) = delete;
    ClosureObject& operator=(const ClosureObject&) = delete;
    std::span<const VmValue> Captures() const noexcept {
        const auto Count = Function->GetBody().CaptureCount;
        if (Count > 1) return {Many.get(), Count};
        return Count ? std::span<const VmValue>(&Single, 1) : std::span<const VmValue>{};
    }
private:
    // The frozen prototype fixes the number of captures for the whole lifetime of this closure.
    union {
        VmValue Single;
        std::unique_ptr<VmValue[]> Many;
    };
};

static_assert(sizeof(void*) != 8 || sizeof(ClosureObject) <= 64);

inline FunctionObject* CallablePrototype(Object* Input) {
    if (auto* Closure = ClosureObject::FromObject(Input)) return Closure->Function.get();
    return FunctionObject::FromObject(Input);
}

class HostFunctionObjectType final : public NativeObjectType {
public:
    HostFunctionObjectType(Vm& Machine, NativeModuleGuid Id) : NativeObjectType(Machine, Id, "HostFunction") {}
};

class DeclaredHostFunction final : public TypedNativeCallable {
public:
    DeclaredHostFunction(NativeObjectType& Type, std::shared_ptr<const Module> Owner, TypeId Contract,
                         std::shared_ptr<NativeObject> Target)
        : TypedNativeCallable(Type), Owner(std::move(Owner)), Contract(Contract), Target(std::move(Target)) {}
    Value Call(std::span<const Value> Args) override;
    const TypeDescriptor* Signature() const { return SignatureVm()->BindType(*Owner, Contract); }
    bool Matches(const TypeDescriptor& Expected) const override { return Signature() == &Expected; }
private:
    std::shared_ptr<const Module> Owner;
    TypeId Contract;
    std::shared_ptr<NativeObject> Target;
};

// A class value can be indexed by a name supplied at runtime. Expose the same
// callable signature as a compiled method reference without generating code.
class ScriptMemberInvoker final : public NativeObject {
public:
    ScriptMemberInvoker(NativeObjectType& Type, std::shared_ptr<const Module> Owner, unsigned Index, std::string Name);
    ObjectType GetObjectType() const override { return ObjectType::Function; }
    bool IsCallable() const override { return true; }
    Value Call(std::span<const Value> Args) override;
    const std::shared_ptr<const Module> Owner;
    const unsigned Index;
    const std::string Name;
    const FunctionPrototype& Signature() const;
private:
    FunctionPrototype InterfaceSignature;
};

struct TypeBindings {
    std::vector<Codegen::TypeGuard> Guards;
    std::set<std::pair<const TypeDescriptor*, const TypeDescriptor*>> InstanceProofs;
    std::map<std::pair<TypeId, const TypeDescriptor*>, const TypeDescriptor*> Substitutions;
    void Reset();
};
bool MatchesGuard(Codegen::TypeGuard& Guard, VmValue Value, const TypeDescriptor* Environment);

struct ModuleInstance {
    TypeBindings Types;
    std::vector<Codegen::ForeignSite> ForeignSites;
    enum class State { Loaded, Initializing, Initialized, Failed };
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
        HasOwnedFunction = 8, HasLifetime = 16, HasArguments = 32, HasTypeEnvironment = 64
    };
    static constexpr unsigned SlowReturnMask = HasContinuation | HasSetterInput |
        HasOwnedFunction | HasLifetime | HasArguments | HasTypeEnvironment;
    enum class Continuation : std::uint8_t {
        Result = 0, Discard = DiscardResult, MethodField = HasContinuation, IndexSetter = HasSetterInput
    };
    struct Extras {
        const TypeDescriptor* Environment = nullptr;
        std::vector<VmValue> Arguments;
        // A local keeps its identity across repeated borrows and register relocation.
        struct Borrow { unsigned Slot; const TypeDescriptor* Contract; VmValue Reference; };
        std::vector<Borrow> Borrows;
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
    FrameStack(FrameStack&&) = default;
    FrameStack& operator=(FrameStack&&) = default;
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
    ExecutionState() { Values.reserve(512); }
    std::vector<VmValue> Values;
    FrameStack Frames;
#if FEATHER_ENABLE_CODEGEN
    const FeatherRootSpan* NativeRoots = nullptr;
#endif
    // A VM-managed callback shares its caller's run and safepoints. Both register files are live.
    ExecutionState* GcParent = nullptr;
    std::vector<VmValue> CallArguments;
#if FEATHER_ENABLE_CODEGEN
    std::exception_ptr AllocationException;
    struct DirectFrame {
        const FunctionRuntime* Target;
        uint32_t Pc, Arguments;
        const ClosureObject* Closure;
        std::size_t Offset;
    };
    std::vector<DirectFrame> DirectFrames;
    // Exit records survive vector growth by storing offsets. Reuse capacity across exits.
    std::vector<uint64_t> DirectValues;
    std::exception_ptr NativeException;
#endif
};

} // namespace Feather
