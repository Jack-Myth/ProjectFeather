#pragma once
#include <map>
#include <any>
#include <Feather/Export.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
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

namespace Feather {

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
struct ModuleInstance;
struct ObjectShape;
class Module;

struct NativeModuleGuid {
    std::array<std::uint8_t, 16> Bytes{};
    bool operator==(const NativeModuleGuid&) const = default;
};

struct NativeTypeId {
    NativeModuleGuid Module;
    std::string Name;
    bool operator==(const NativeTypeId&) const = default;
};

struct NativeTypeIdHash {
    std::size_t operator()(const NativeTypeId& Input) const noexcept;
};

struct ScriptFunctionAddress {
    std::string ModuleId;
    std::uint32_t Constant;
    std::shared_ptr<const std::vector<std::uint8_t>> ModuleIdentity;
};

enum class ValueType { Null, Bool, Number, String, Object, Byte };
enum class ObjectType { Script, Function, Error, Host };

class FEATHER_API Value {
public:
    Value();
    Value(const Value& Other);
    Value(Value&& Other) noexcept;
    Value& operator=(const Value& Other);
    Value& operator=(Value&& Other) noexcept;
    ~Value();

    static Value Bool(bool Input);
    static Value Number(double Input);
    // Checked conversion: finite integral input in [0, 255], otherwise invalid_argument.
    static Value Byte(double Input);
    static Value Error(std::string Message);
    static Value String(std::string Input);
    static Value FromObject(std::shared_ptr<NativeObject> Input);
    static Value FromScript(ScriptObject* Input);

    ValueType GetType() const { return Type; }
    bool IsScriptObject() const { return Type == ValueType::Object && ScriptReference; }
    bool AsBool() const;
    bool IsNumeric() const { return Type == ValueType::Number || Type == ValueType::Byte; }
    double AsNumber() const; // Also widens byte without losing information.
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
    friend struct RegisterValues;
    explicit Value(ValueType NewType);
    void Destroy();
    void CopyFrom(const Value& Other);
    void MoveFrom(Value& Other) noexcept;
    ValueType Type = ValueType::Null;
    bool ScriptReference = false;
    bool Raised = false;
    union Storage {
        bool Boolean;
        double Numeric;
        std::uint8_t ByteValue;
        std::shared_ptr<const std::string> Text;
        std::shared_ptr<NativeObject> Reference;
        ScriptObject* Script;
        Storage() {}
        ~Storage() {}
    } Data;
};

using ModuleImportCallback = std::function<Value(std::string_view CallerModuleId, std::string_view Specifier)>;

class FEATHER_API Object {
public:
    enum class Flag : std::uint8_t { ScriptFunction = 1u << 0 };

    Object() = default;
    // Flags describe the concrete object and must not transfer through base copies.
    Object(const Object&) noexcept {}
    Object& operator=(const Object&) noexcept { return *this; }
    virtual ~Object() = default;
    virtual ObjectType GetObjectType() const = 0;
    bool HasFlag(Flag Bit) const noexcept {
        return (Flags & static_cast<std::uint8_t>(Bit)) != 0;
    }
private:
    friend class FunctionObject;
    std::uint8_t Flags = 0;
};

class FEATHER_API NativeObject : public Object {
public:
    NativeObjectType* GetNativeObjectType() const noexcept { return Type; }
    NativeClassBase* GetInstanceClass() const noexcept;
    virtual bool IsCallable() const { return false; }
    virtual Value Call(const std::vector<Value>& Arguments);
    virtual Value GetMember(const Value& Key);
    virtual Value SetMember(const Value& Key, const Value& Input);
    void SetGcVisibleMember(std::string Name, Value Input);
    void RemoveGcVisibleMember(const std::string& Name);
protected:
    NativeObject() = default;
    explicit NativeObject(NativeObjectType& InputType) : Type(&InputType) {}
private:
    friend class Vm;
    friend class VmDebugContext;
    friend class MessageValueArchive;
    NativeObjectType* Type = nullptr;
    std::unordered_map<std::string, Value> GcVisibleMembers;
};

class FEATHER_API NativeObjectType : public std::enable_shared_from_this<NativeObjectType> {
public:
    virtual ~NativeObjectType() = default;
    const NativeTypeId& GetId() const noexcept { return Id; }
    Vm& GetVm() const noexcept { return Machine; }
protected:
    NativeObjectType(Vm& Machine, NativeModuleGuid Module, std::string Name);
    template<class ObjectType, class... Arguments>
    std::shared_ptr<ObjectType> CreateObject(Arguments&&... Input) {
        static_assert(std::is_base_of_v<NativeObject, ObjectType>);
        auto Owner = shared_from_this();
        auto Result = std::shared_ptr<ObjectType>(
            new ObjectType(*this, std::forward<Arguments>(Input)...),
            [Owner = std::move(Owner)](ObjectType* Object) { Owner->Destroy(Object); });
        RegisterObject(Result);
        return Result;
    }
    void RegisterObject(const std::shared_ptr<NativeObject>& Input);
    virtual void Destroy(NativeObject* Input) noexcept { delete Input; }
private:
    friend class Vm;
    Vm& Machine;
    NativeTypeId Id;
};

class FEATHER_API NativeSingletonType final : public NativeObjectType {
public:
    NativeSingletonType(Vm& Machine, NativeModuleGuid Module, std::string Name)
        : NativeObjectType(Machine, Module, std::move(Name)) {}
    template<class Object, class... Arguments>
    std::shared_ptr<Object> Create(Arguments&&... Input) {
        if (!Canonical.expired())
            throw std::logic_error("native singleton already exists");
        auto Result = CreateObject<Object>(std::forward<Arguments>(Input)...);
        Canonical = Result;
        return Result;
    }
private:
    std::weak_ptr<NativeObject> Canonical;
};

class FEATHER_API ScriptObject final : public Object {
public:
    ObjectType GetObjectType() const override { return ObjectType::Script; }
    std::optional<Value> GetRaw(const Value& Key) const;
    Value SetRaw(const Value& Key, const Value& Input);
    void AppendArray(const Value& Input);
    bool RemoveArrayAt(std::size_t Index);
    std::size_t GetArrayLength() const;
    bool IsArray() const noexcept { return static_cast<bool>(Elements); }
    std::span<const Value> GetArrayElements() const {
        return Elements ? std::span<const Value>(*Elements) : std::span<const Value>{};
    }
    const Module* GetClassModule() const { return ClassModule.get(); }
    std::uint32_t GetClassIndex() const { return ClassIndex; }
private:
    friend class Vm;
    friend struct RegisterValues;
    friend class VmDebugContext;
    friend class MessageValueArchive;
    friend struct ObjectShape;
    explicit ScriptObject(Vm* Owner);
    void TransitionToDictionary();
    struct Key {
        ValueType Type;
        std::string Text;
        double Number = 0;
        bool operator==(const Key& Other) const;
        bool operator==(std::string_view Other) const { return Type == ValueType::String && Text == Other; }
    };
    struct KeyHash {
        using is_transparent = void;
        std::size_t operator()(const Key& Input) const;
        std::size_t operator()(std::string_view Text) const;
    };
    static std::optional<Key> ConvertKey(const Value& Input);
    class ArrayMethod;
    std::optional<std::size_t> GetArrayIndex(double Key) const {
        // Ordered range checks reject NaN and infinity before the integer conversion.
        if (!(Key >= 0 && Key < static_cast<double>(Elements->size()))) return {};
        const auto Index = static_cast<std::size_t>(Key);
        if (static_cast<double>(Index) != Key) return {};
        return Index;
    }
    std::optional<std::size_t> GetArrayIndex(const Value& Key) const;
    std::optional<Value> GetArrayMethod(std::string_view Name) const;
    Vm* Owner;
    std::shared_ptr<const Module> ClassModule;
    std::uint32_t ClassIndex = 0;
    ObjectShape* Shape = nullptr;
    bool Marked = false;
    std::vector<Value> Slots;
    std::unordered_map<Key, Value, KeyHash, std::equal_to<>> Members;
    std::unique_ptr<std::vector<Value>> Elements;
};

class FEATHER_API RootHandle final {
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

struct GcStatistics {
    std::size_t ScriptObjectCount = 0;
    std::size_t ScriptMemberCount = 0;
    std::size_t EstimatedScriptBytes = 0;
    std::size_t CollectionCount = 0;
    std::size_t TotalAllocatedScriptObjects = 0;
    std::size_t TotalCollectedScriptObjects = 0;
    std::size_t NextCollectionObjectCount = 0;
    std::size_t NativeRegistryEntries = 0; // Includes expired entries awaiting pruning.
};

struct SourceLocation {
    std::size_t ByteOffset = 0;
    std::size_t Line = 0;
    std::size_t Column = 0;
    // Empty for the primary module; host-assigned logical ID for a loaded module.
    std::string ModuleId;
};

struct InstructionLocation {
    std::size_t Pc = 0;
    SourceLocation Source;
    // Synthetic instructions retain a diagnostic location but are skipped by
    // source breakpoints. Stepping may still observe them.
    bool Breakable = true;
};

struct LocalVariableInfo {
    std::string Name;
    std::uint32_t Slot = 0;
    std::size_t StartPc = 0;
    std::size_t EndPc = 0;
};

struct DebugFrameView {
    std::size_t FrameId = 0;
    std::uint32_t FunctionId = 0;
    std::string_view FunctionName;
    std::size_t Pc = 0;
    std::optional<SourceLocation> Source;
    bool Breakable = true;
    std::span<const Value> Locals;
    std::span<const Value> Stack;
    std::span<const LocalVariableInfo> LocalVariables;
};

struct DebugNamedValue {
    std::string Name;
    Value Data;
};

struct DebugProperty {
    Value Key;
    Value Data;
};

// Describes the result boundary at which an Error became observable. Error is
// still an ordinary language value; this classification only exists for the
// optional debugger hook.
enum class DebugErrorOrigin { Operation, FunctionReturn };

// A callback-scoped VM view. Inspection is read-only by default; the explicit
// Set*/Evaluate methods are the only supported mutation and debug-execution paths.
class FEATHER_API VmDebugContext final {
public:
    std::size_t GetFrameCount() const;
    DebugFrameView GetFrame(std::size_t FrameId) const;
    std::vector<DebugNamedValue> GetGlobals(std::size_t FrameId) const;
    std::vector<DebugProperty> GetProperties(const Value& Input) const;
    Value Evaluate(std::size_t FrameId, const std::shared_ptr<Module>& Program,
                   std::uint32_t FunctionConstant,
                   const std::vector<Value>& Arguments) const;
    void SetLocal(std::size_t FrameId, std::size_t Slot, Value Input) const;
    void SetStack(std::size_t FrameId, std::size_t Slot, Value Input) const;
    void SetGlobal(std::size_t FrameId, std::string Name, Value Input) const;
    Value SetProperty(const Value& Target, const Value& Key, Value Input) const;
private:
    friend class Vm;
    VmDebugContext(Vm* Machine, ExecutionState* Execution,
                   std::optional<std::size_t> TopFramePc = std::nullopt)
        : Machine(Machine), Execution(Execution), TopFramePc(TopFramePc) {}
    Vm* Machine;
    ExecutionState* Execution;
    std::optional<std::size_t> TopFramePc;
};

// Optional low-level hook implemented by embeddable debugger components.
class FEATHER_API VmDebugController {
public:
    virtual ~VmDebugController() = default;
    virtual void OnSafePoint(const VmDebugContext& Context) = 0;
    virtual void OnError(const VmDebugContext& Context, const Value& Error,
                         DebugErrorOrigin Origin) = 0;
    virtual void OnExecutionFinished(bool Faulted) = 0;
};

class FEATHER_API ErrorObject final : public NativeObject {
public:
    explicit ErrorObject(std::string Message) : Message(std::move(Message)) {}
    ObjectType GetObjectType() const override { return ObjectType::Error; }
    const std::string& GetMessage() const { return Message; }
    Value GetMember(const Value& Key) override;
private:
    std::string Message;
};

enum class Op : std::uint8_t {
    Const, Null, True, False, Pop, GetLocal, GetGlobal, SetLocal, SetGlobal,
    NewObject, GetMember, SetMember, Add, Sub, Mul, Div, Negate, Equal, Less,
    Jump, JumpIf, Call, Return, ToByte,
    AddToLocal, AddConstToLocal, AddConst, SubConst, MulConst, GetField, StoreLocal, NotEqual,
    NewInstance, ResolveMethod, CheckType, MethodRef, MakeCallback, ClassValue, GetCallField, ForeignFunction, FfiBind, LocalRef = FfiBind + 2, ReadRef, WriteRef,
    PrepareCallField, CallField, Try, Throw, MakeError
};

struct FunctionPrototype {
    std::vector<std::uint8_t> Code;
    // Optional debug data; .fbc omits it and a matching .fbs may supply it.
    std::vector<InstructionLocation> Locations;
    std::string DebugName;
    std::vector<LocalVariableInfo> LocalVariables;
    std::vector<std::string> ParameterTypes;
    std::string ReturnType;
    std::string RestType;
    std::uint32_t ParameterCount = 0;
    std::uint32_t LocalCount = 0;
    std::vector<std::optional<Value>> Defaults;
};

struct FEATHER_API Constant {
    enum class Kind { Number, String, Function, Byte } Type;
    double Numeric = 0;
    std::uint8_t ByteValue = 0;
    std::string Text;
    std::shared_ptr<FunctionPrototype> Function;
    static Constant Number(double Input);
    static Constant Byte(double Input);
    static Constant String(std::string Input);
    static Constant FunctionRef(std::shared_ptr<FunctionPrototype> Input);
};

struct ClassField {
    std::string Name;
    std::string Type;
    Value Default;
};
struct ClassLayout {
    std::string Name;
    bool Interface = false;
    std::vector<std::string> Supertypes;
    std::string ImportAlias, ImportName;
    std::string DefinitionPath, DefinitionName;
    std::optional<NativeModuleGuid> NativeModule;
    std::uint64_t ImportFingerprint = 0;
    std::vector<ClassField> Fields;
    std::map<std::string, std::uint32_t> Methods;
    std::map<std::string, std::uint32_t> StaticMethods, MethodReferences;
};

class FEATHER_API Module final {
public:
    std::vector<ClassLayout> Classes;
    std::optional<std::uint64_t> SourceIdentity;
    // VM-local links are installed when the corresponding import is initialized.
    std::unordered_map<std::string, std::pair<std::weak_ptr<Module>, std::uint32_t>> LinkedTypes;
    std::vector<Constant> Constants;
    static constexpr std::uint16_t CurrentInstructionVersion = 10;
    std::uint16_t RequiredInstructionVersion() const;
    std::uint32_t AddNumber(double Input);
    std::uint32_t AddByte(double Input);
    std::uint32_t AddString(std::string Input);
    std::uint32_t AddFunction(std::shared_ptr<FunctionPrototype> Input);
    void Validate() const;
    static std::uint64_t Fingerprint(std::span<const std::uint8_t> Bytes);
    bool Accepts(std::string_view Type, const Value& Input) const;
private:
    friend class Vm;
};

class FEATHER_API Builder final {
public:
    void Emit(Op Instruction);
    void EmitU16(Op Instruction, std::uint16_t Operand);
    void EmitU32(Op Instruction, std::uint32_t Operand);
    std::size_t EmitJump(Op Instruction);
    void PatchJump(std::size_t OperandPosition, std::size_t Target);
    std::size_t Offset() const { return Code.size(); }
    std::vector<std::uint8_t> Finish() && { return std::move(Code); }
private:
    std::vector<std::uint8_t> Code;
};

// Keep the returned token alive to stay registered; resetting it unregisters.
class FEATHER_API IdleRegistration final {
    friend class Vm;
    explicit IdleRegistration(std::function<Value(double)> Hook) : Hook(std::move(Hook)) {}
    std::function<Value(double)> Hook;
};
class FEATHER_API IdleCallbackFault final : public std::exception {
public:
    explicit IdleCallbackFault(std::exception_ptr Cause);
    const char* what() const noexcept override { return Message.c_str(); }
    std::exception_ptr GetCause() const noexcept { return Cause; }
private:
    std::exception_ptr Cause;
    std::string Message;
};

class FEATHER_API Vm final {
public:
    explicit Vm(std::shared_ptr<Module> Program,
                std::size_t MaxScriptObjects = std::numeric_limits<std::size_t>::max(),
                std::size_t MaxInstructionsPerInvocation = std::numeric_limits<std::size_t>::max());
    ~Vm();
    Vm(const Vm&) = delete;
    Vm& operator=(const Vm&) = delete;
    Vm(Vm&&) = delete;
    Vm& operator=(Vm&&) = delete;
    Value Run(std::uint32_t FunctionConstant, const std::vector<Value>& Arguments = {});
    // Calls a value using the same callable/metacall rules and current instruction budget.
    bool IsCallable(const Value& Target) const;
    ScriptFunctionAddress GetFunctionAddress(const Value& Function) const;
    Value Call(Value Target, std::vector<Value> Arguments = {});
    // Each call runs on this VM's owner thread. Only the bytes cross threads.
    std::vector<std::uint8_t> SerializeArguments(std::span<const Value> Arguments) const;
    // Root returned script objects if retaining them across GC.
    std::vector<Value> DeserializeArguments(std::span<const std::uint8_t> Bytes);
    Value GetVmModule() const { return BuiltinVmModule; }
    const std::vector<std::string>& GetModulePaths() const;
    void SetModulePaths(std::vector<std::string> Paths);
    // Hook returns bool (work done) or Error. One invocation must do bounded, nonblocking work.
    std::shared_ptr<IdleRegistration> RegisterIdleHook(std::function<Value(double)> Hook);
    Value Idle(double Seconds,
               std::function<double()> Monotonic = {},
               std::function<void(double)> Wait = {});
    void LoadModule(std::string Id, std::shared_ptr<Module> Source,
                    std::vector<std::string> Exports = {},
                    std::span<const std::uint8_t> Identity = {});
    bool IsModuleBuiltFrom(std::string_view Id, const std::shared_ptr<Module>& Source,
                           std::span<const std::uint8_t> Identity = {}) const;
    Value RunModule(std::string_view Id, std::uint32_t FunctionConstant,
                    const std::vector<Value>& Arguments = {});
    Value InitializeModule(std::string_view Id, std::uint32_t Initializer);
    Value GetModuleGlobal(std::string_view Id, const std::string& Name) const;
    void SetModuleGlobal(std::string_view Id, std::string Name, Value Input);
    Value GetModuleNamespace(std::string_view Id) const;
    std::string GetActiveModuleId() const;
    NativeObjectType* FindNativeObjectType(const NativeTypeId& Id) const;
    std::any& ModuleState(const NativeModuleGuid& Id) { return NativeStates[Id.Bytes]; }
    template<class Type, class... Arguments>
    Type& CreateNativeObjectType(Arguments&&... Input) {
        static_assert(std::is_base_of_v<NativeObjectType, Type>);
        auto Owned = std::make_shared<Type>(*this, std::forward<Arguments>(Input)...);
        auto* Result = Owned.get();
        RegisterNativeObjectType(std::move(Owned));
        return *Result;
    }
    bool IsBuiltFrom(const std::shared_ptr<Module>& Source) const { return SourceProgram == Source; }
    ScriptObject* CreateScriptObject();
    ScriptObject* CreateInstance(const std::shared_ptr<Module>& Owner, std::uint32_t Index);
    ScriptObject* CreateArray();
    Value GetGlobal(const std::string& Name) const;
    std::optional<SourceLocation> GetErrorLocation(const Value& Input) const;
    // Position of the most recent uncaught execution fault; reset on a new outer run.
    std::optional<SourceLocation> GetFaultLocation() const { return FaultLocation; }
    // The controller runs on the VM execution thread. Replace it only while idle.
    void SetDebugController(std::shared_ptr<VmDebugController> Input);
    std::shared_ptr<VmDebugController> GetDebugController() const { return DebugController; }
    void SetGlobal(std::string Name, Value Input);
    void RegisterNativeFunction(std::string Name, std::shared_ptr<NativeObject> Input);
    RootHandle AddToRoot(Value Input);
    void RegisterNativeObject(const std::shared_ptr<NativeObject>& Input);
    // Force a full collection while the VM is idle. Execution also collects
    // automatically at safe instruction boundaries when its threshold is reached.
    std::size_t CollectGarbage();
    GcStatistics GetGcStatistics() const;
    std::size_t GetScriptObjectCount() const { return ScriptHeap.size(); }
    // Optional, shallow host-side check for script objects, functions and typed native objects.
    void ValidateOwnedValue(const Value& Input) const;
    std::uint32_t GetNativeCallDepth() const { return ActiveNativeCalls; }
private:
    friend class RootHandle;
    friend class ByteBufferLibrary;
    friend class ScriptObject;
    friend class VmDebugContext;
    friend class MessageValueArchive;
    ScriptObject* AllocateScriptObject();
    void MaybeCollectGarbage() {
        if (CollectionPending)
            CollectGarbageIfSafe();
    }
    void CollectGarbageIfSafe();
    std::size_t CollectGarbageImpl();
    void UpdateCollectionThresholds();
    void RemoveFromRoot(std::uint64_t Token);
    void RegisterNativeObjectType(std::shared_ptr<NativeObjectType> Input);
    bool OwnsScript(ScriptObject* Input) const;
    Value EvaluateDebugExpression(ExecutionState& PausedExecution, std::size_t FrameId,
                                  const std::shared_ptr<Module>& EvaluationProgram,
                                  std::uint32_t FunctionConstant,
                                  const std::vector<Value>& Arguments);
    Value Execute(ExecutionState& Execution);
    template<bool Direct = false>
    bool TryLoadLocalField(Frame& Current, std::vector<Value>& Values, Op Instruction, const Value& Receiver,
                           const std::vector<Value>& Constants, std::size_t& FaultPc);
    bool TryCallArrayMethod(Frame& Current, std::vector<Value>& Values, ScriptObject& Receiver, const std::vector<Value>& Constants,
                            std::size_t& FaultPc);
    bool TryStoreLocalMember(Frame& Current, std::vector<Value>& Values);
    std::size_t ExecuteRegisterBackedge(const Frame& Current, std::vector<Value>& Values, std::size_t OperandPc);
    bool TryUpdateLocalField(Frame& Current, std::vector<Value>& Values, ScriptObject& Receiver, const std::vector<Value>& Constants);
    static bool NumericKey(const struct ArrayKey& Key, const Value& Source, double& Number);
    const Value* TryLocalIndex(Frame& Current, std::vector<Value>& Values, const std::vector<Value>& Constants);
    bool TryEnterStackCall(ExecutionState& Execution, std::size_t ResumePc, std::size_t Count, bool HasPlaceholder);
    bool TryEnterZeroArgMethod(ExecutionState& Execution, Op Prepare, std::size_t& Site, std::size_t CallPc, const Value& Key);
    const Value* TryFieldBranch(Frame& Current, std::vector<Value>& Values, const std::vector<Value>& Constants,
                                std::size_t& FaultPc);
    bool TryEnterIndexedCall(ExecutionState& Execution, const Value*& Target, std::size_t& FaultPc);
    bool TryEnterSlotCall(ExecutionState& Execution, const Value*& Target);
    void ReachDebugSafePoint(ExecutionState& Execution);
    void ReachDebugError(ExecutionState& Execution, const Value& Error,
                         DebugErrorOrigin Origin, std::size_t InstructionPc);
    void NotifyDebugExecutionFinished(bool Faulted);
    std::map<std::array<std::uint8_t, 16>, std::any> NativeStates;
    std::vector<std::shared_ptr<NativeObjectType>> OwnedNativeTypes;
    std::unordered_map<NativeTypeId, NativeObjectType*, NativeTypeIdHash> NativeTypes;
    std::shared_ptr<Module> Program;
    std::shared_ptr<Module> SourceProgram;
    std::vector<Value> ConstantValues;
    std::vector<std::unique_ptr<ObjectShape>> Shapes;
    std::map<std::pair<std::shared_ptr<Module>, std::uint32_t>, std::unique_ptr<ObjectShape>> ClassShapes;
    ObjectShape* RootShape = nullptr;
    struct FieldCacheEntry {
        const Object* Function = nullptr;
        std::size_t Pc = 0;
        const ObjectShape* Shape = nullptr;
        std::uint32_t Slot = 0;
        std::uint8_t AcceptedTypes = 0;
    };
    std::array<FieldCacheEntry, 1024> FieldCaches{};
    struct FieldUpdateEntry : FieldCacheEntry {
        std::uint32_t SourceSlot = 0;
    };
    struct MethodCacheEntry {
        const Object* Function = nullptr;
        std::size_t Pc = 0;
        const Module* Owner = nullptr;
        std::uint32_t ClassIndex = 0;
        std::uint32_t FunctionConstant = 0;
    };
    using FieldUpdateTable = std::array<FieldUpdateEntry, 512>;
    using MethodCacheTable = std::array<MethodCacheEntry, 512>;
    std::unique_ptr<FieldUpdateTable> FieldUpdates;
    std::unique_ptr<MethodCacheTable> MethodCaches;
    std::vector<std::unique_ptr<ScriptObject>> ScriptHeap;
    std::unordered_set<ScriptObject*> ScriptObjects;
    Value BuiltinImport;
    Value BuiltinGetType;
    const Value* FindScriptMethod(const ScriptObject& Object, const std::string& Name,
                                  std::uint32_t* FunctionConstant = nullptr) const;
    const Value* FindSiteMethod(const Frame& Current, std::size_t Pc, const ScriptObject& Receiver,
                                const std::string& Name);
    Value BuiltinArray;
    Value BuiltinByteBuffer;
    Value BuiltinVmModule;
    std::unordered_map<std::string, Value> Globals;
    std::vector<const Value*> GlobalBindings;
    std::unordered_map<std::string, std::shared_ptr<ModuleInstance>> LoadedModules;
    std::unordered_map<const Module*, std::shared_ptr<ModuleInstance>> ModuleByProgram;
    struct ErrorOrigin {
        std::weak_ptr<Object> Lifetime;
        SourceLocation Source;
    };
    std::unordered_map<const ErrorObject*, ErrorOrigin> ErrorLocations;
    std::optional<SourceLocation> FaultLocation;
    std::exception_ptr FaultException;
    const std::exception* FaultObject = nullptr;
    std::shared_ptr<VmDebugController> DebugController;
    std::unordered_map<std::uint64_t, Value> HostRoots;
    std::vector<std::weak_ptr<NativeObject>> NativeRegistry;
    std::size_t NextNativeRegistrySweep = 0;
    std::shared_ptr<int> Lifetime = std::make_shared<int>(0);
    std::uint64_t NextRootToken = 1;
    std::uint32_t ActiveRuns = 0;
    friend FEATHER_API void RegisterModuleImport(Vm&, ModuleImportCallback);
    std::shared_ptr<ModuleImportCallback> ImportCallback;
    std::uint32_t ActiveNativeCalls = 0;
    std::uint32_t DebugCallbackSuppression = 0;
    ExecutionState* ActiveExecution = nullptr;
    std::size_t ScriptObjectLimit;
    std::size_t NextCollectionObjectCount = 0;
    std::size_t CollectionCount = 0;
    std::size_t TotalAllocatedScriptObjects = 0;
    std::size_t TotalCollectedScriptObjects = 0;
    bool CollectionPending = false;
    std::size_t InstructionLimit;
    std::size_t InstructionsRemaining = 0;
    std::vector<std::weak_ptr<IdleRegistration>> IdleHooks;
    std::size_t NextIdleHook = 0;
    bool IdleDispatching = false;
};

} // namespace Feather
