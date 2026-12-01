#pragma once

#include <Feather/Runtime.hpp>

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

struct ObjectShape {
    static constexpr std::size_t MaxFields = 64;
    static constexpr std::size_t MaxTransitions = 32;
    static constexpr std::size_t MaxVmShapes = 65536;

    std::unordered_map<ScriptObject::Key, std::uint32_t, ScriptObject::KeyHash, std::equal_to<>> FieldSlots;
    std::unordered_map<ScriptObject::Key, ObjectShape*, ScriptObject::KeyHash, std::equal_to<>> Transitions;
};

struct FunctionRuntime {
    struct Field {
        const ObjectShape* Shape = nullptr;
        std::uint32_t Slot = 0;
        std::uint8_t AcceptedTypes = 0;
    };
    struct Method {
        const Module* Owner = nullptr;
        std::uint32_t Class = 0;
        const Value* Target = nullptr;
        const NativeClassBase* NativeClass = nullptr;
        Value NativeTarget;
        bool Array = false;
    };
    std::vector<Field> FieldCache;
    std::vector<Method> MethodCache;
    std::vector<Value*> GlobalCache;
};

class FunctionObject : public NativeObject {
public:
    FunctionObject(std::shared_ptr<Module> Owner, std::shared_ptr<FunctionPrototype> Body, bool WritesParameters, bool Rooted = false)
        : WritesParameters(WritesParameters), Rooted(Rooted), Owner(std::move(Owner)), Body(std::move(Body)) {
        Flags |= static_cast<std::uint8_t>(Flag::ScriptFunction);
    }
    mutable FunctionRuntime Runtime;
    const bool WritesParameters;
    // Set only for functions installed in permanent VM constant tables.
    const bool Rooted;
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
    std::vector<Value> ConstantValues;
    std::unordered_map<std::string, Value> Globals;
    std::unordered_set<std::string> Exports;
    std::shared_ptr<NativeObject> Namespace;
    State Initialization = State::Loaded;
    Value InitializationError;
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
    enum class Continuation { Result, Discard, MethodField, IndexSetter };
    Continuation OnReturn = Continuation::Result;
    std::uint16_t ResultRegister = 0;
    Value SetterInput;
    std::shared_ptr<bool> ReferenceLifetime;
    const FunctionObject* FunctionPtr = nullptr;
    std::shared_ptr<FunctionObject> OwnedFunction;
    void SetFunction(const Value& Target, bool ForceOwnership = false) {
        FunctionPtr = static_cast<const FunctionObject*>(Target.AsObject());
        if (ForceOwnership || !FunctionPtr->Rooted)
            OwnedFunction = std::static_pointer_cast<FunctionObject>(Target.AsNativeObject());
    }
    ModuleInstance* Instance = nullptr;
    std::size_t Pc = 0;
    // Immutable parameter slots double as the original argument list when all arguments fit.
    std::size_t ArgumentCount = 0;
    std::size_t LocalsBase = 0;
    std::size_t LocalCount = 0;
    std::size_t Extent = 0;
    std::size_t ValueBase = 0;
    std::vector<Value> Arguments;
    std::span<const Value> OriginalArguments(std::span<const Value> Values) const {
        if (!Arguments.empty()) return Arguments;
        return Values.subspan(LocalsBase, ArgumentCount);
    }
    bool NeedsArgumentCopy() const {
        return FunctionPtr->WritesParameters || ArgumentCount > FunctionPtr->GetBody().ParameterCount;
    }
};

// Only the active prefix is visible to the debugger and GC. Returned frames
// keep bounded buffer capacity at their depth for the next script call.
class FrameStack {
public:
    FrameStack() = default;
    FrameStack(const FrameStack&) = delete;
    FrameStack& operator=(const FrameStack&) = delete;

    std::size_t size() const { return Depth; }
    bool empty() const { return Depth == 0; }
    Frame& back() { return *Top; }
    const Frame& back() const { return *Top; }
    Frame& operator[](std::size_t Index) { return Slots[Index]; }
    const Frame& operator[](std::size_t Index) const { return Slots[Index]; }
    auto begin() const { return Slots.begin(); }
    auto end() const { return Slots.begin() + Depth; }

    Frame& Enter() {
        if (Depth == Slots.size()) Slots.emplace_back();
        // Growth can relocate every frame, including the former top.
        Top = &Slots[Depth++];
        return *Top;
    }

    // Slots beyond the active window stay constructed and null until reused.
    static void Clear(std::vector<Value>& Values, std::size_t First, std::size_t End) {
        for (auto I = First; I < End; ++I)
            if (Values[I].Type != ValueType::Null) Values[I].Reset();
    }
    void Leave(std::vector<Value>& Values) {
        Top->SetterInput.Reset();
        Top->OnReturn = Frame::Continuation::Result;
        Top->ReferenceLifetime.reset();
        Clear(Values, Top->ValueBase, Top->Extent);
        constexpr std::size_t RetainedDepths = 16;
        constexpr std::size_t MaximumRetainedSlots = 4096;
        if (Depth <= RetainedDepths && Top->Arguments.capacity() <= MaximumRetainedSlots) {
            Top->Arguments.clear();
            Top->FunctionPtr = nullptr;
            Top->OwnedFunction.reset();
        } else {
            *Top = {};
        }
        --Depth;
        Top = Depth ? Top - 1 : nullptr;
    }
private:
    std::vector<Frame> Slots;
    Frame* Top = nullptr;
    std::size_t Depth = 0;
};

struct ExecutionState {
    ExecutionState() { Values.reserve(512); }
    std::vector<Value> Values;
    std::vector<Value> CallArguments;
    FrameStack Frames;


};

} // namespace Feather
