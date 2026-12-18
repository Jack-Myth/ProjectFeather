#pragma once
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

namespace Feather {
namespace Bytecode { struct VerifiedFunction; }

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
namespace Foreign::Detail { class Callback; }
struct ModuleInstance;
struct TypeBindings;
namespace Codegen { struct TypeGuard; }
struct ObjectShape;
struct TypeDescriptor;

struct NativeModuleGuid {
    std::array<std::uint8_t, 16> Bytes{};
    bool operator==(const NativeModuleGuid&) const = default;
};

struct NativeTypeId {
    NativeModuleGuid Module;
    std::string Name;
    bool operator==(const NativeTypeId&) const = default;
};

struct FEATHER_API NativeTypeIdHash {
    std::size_t operator()(const NativeTypeId& Input) const noexcept;
};

struct ScriptFunctionAddress {
    std::string ModuleId;
    std::uint32_t Constant;
    std::shared_ptr<const std::vector<std::uint8_t>> ModuleIdentity;
};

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
    // Borrow a live VM object. Use a RootHandle to retain it across collection.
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
    explicit Value(ValueType NewType);
    void Destroy() noexcept;
    template<class T> void InitFrom(T&& Other) noexcept;
    ValueType Type = ValueType::Null;
    bool ScriptReference = false;
    bool Raised = false;
    union Storage {
        bool Boolean;
        double Numeric;
        std::uint8_t ByteValue;
        std::shared_ptr<const std::string> Text;
        std::shared_ptr<NativeObject> Reference;
        struct {
            ScriptObject* Pointer;
            std::size_t AllocationId;
        } Script;
        Storage() {}
        ~Storage() {}
    } Data;
};

using ModuleImportCallback = std::function<Value(std::string_view CallerModuleId, std::string_view Specifier)>;

class FEATHER_API Object {
public:
    enum class Flag : std::uint8_t { ScriptFunction = 1u << 0, Closure = 1u << 1, ReplayableCall = 1u << 2 };

    virtual ~Object() = default;
    virtual ObjectType GetObjectType() const = 0;
    virtual bool HasFlag(Flag) const noexcept { return false; }
};

// Replayable calls can run with unpublished script frames. They must not enter
// script, inspect the caller, or have observable side effects if retried.
enum class NativeCallMode { Framed, Replayable };

class FEATHER_API NativeObject : public Object {
public:
    NativeObject(const NativeObject&);
    NativeObject& operator=(const NativeObject&);
    NativeObject(NativeObject&&) noexcept;
    NativeObject& operator=(NativeObject&&) noexcept;
    bool HasFlag(Flag Bit) const noexcept final {
        return (Flags & static_cast<std::uint8_t>(Bit)) != 0;
    }
    NativeObjectType* GetNativeObjectType() const noexcept { return Type; }
    virtual NativeClassBase* GetRepresentedClass() const { return nullptr; }
    NativeClassBase* GetInstanceClass() const noexcept;
    virtual const FastNativeTarget* GetFastNativeTarget() const noexcept { return nullptr; }
    virtual bool IsCallable() const { return false; }
    virtual Value Call(std::span<const Value> Arguments);
    virtual Value GetMember(const Value& Key);
    virtual Value SetMember(const Value& Key, const Value& Input);
    // A read of an existing data member without executing a getter or entering script.
    virtual const Value* FindDataMember(const std::string&) const noexcept { return nullptr; }
    void SetGcVisibleMember(std::string Name, Value Input);
    void RemoveGcVisibleMember(const std::string& Name);
protected:
    const Value* FindGcVisibleMember(const std::string& Name) const {
        if (!GcVisibleMembers) return nullptr;
        auto It = GcVisibleMembers->find(Name);
        return It == GcVisibleMembers->end() ? nullptr : &It->second;
    }
    NativeObject() = default;
    explicit NativeObject(NativeObjectType& InputType, NativeCallMode Mode = NativeCallMode::Framed)
        : Type(&InputType) {
        if (Mode == NativeCallMode::Replayable) Flags |= static_cast<std::uint8_t>(Flag::ReplayableCall);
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
            [Owner = std::move(Owner)](ObjectType* Object) mutable {
                Owner->Destroy(Object);
                // Weak references can keep this deleter alive after destruction.
                Owner.reset();
            });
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
    ~ScriptObject() override;
    ObjectType GetObjectType() const override { return ObjectType::Script; }
    std::optional<Value> GetRaw(const Value& Key) const;
    Value SetRaw(const Value& Key, const Value& Input);
    Value SetRawString(std::string_view Key, const Value& Input);
    void AppendArray(const Value& Input);
    void ReserveArray(std::size_t Capacity);
    void SetArrayLength(std::size_t Length, const std::optional<Value>& Fill = std::nullopt);
    bool RemoveArrayAt(std::size_t Index);
    void SwapArrayElements(std::size_t First, std::size_t Second);
    std::size_t GetArrayLength() const;
    bool IsArray() const noexcept { return (State & ScriptIndexed) != 0; }
    Value GetArrayElement(std::size_t Index) const;
    Value JoinArrayStrings(std::string_view Separator) const;
    std::vector<Value> ExportArrayElements() const;
    // Unordered shallow snapshot of stored fields. Script references follow Value::FromScript
    // lifetime rules. Use ExportArrayElements() for arrays.
    std::vector<std::pair<Value, Value>> GetOwnEntries() const;
    const std::shared_ptr<const Module>& GetClassOwner() const;
    const TypeDescriptor* GetTypeDescriptor() const { return InstanceType; }
    const Module* GetClassModule() const;
    std::uint32_t GetClassIndex() const;
private:
    friend class Vm;
    friend class VmDebugContext;
    friend class MessageValueArchive;
    friend struct ObjectShape;
    friend struct NativeObjectLayout;
    friend class Value;
    ScriptObject(Vm* Owner, const TypeDescriptor* Type, ObjectShape* Shape) noexcept;
    ScriptObject(const ScriptObject&) = delete;
    ScriptObject& operator=(const ScriptObject&) = delete;
    void ReserveSlots(std::size_t Count);
    void ReleaseSlots() noexcept;
    void TransitionToDictionary();
    struct Key {
        ValueType Type;
        std::string Text;
        double Number = 0;
        bool operator==(const Key& Other) const;
        bool operator==(std::string_view Other) const { return Type == ValueType::String && Text == Other; }
        bool operator==(const VmString& Other) const;
    };
    struct KeyHash {
        using is_transparent = void;
        std::size_t operator()(const Key& Input) const;
        std::size_t operator()(std::string_view Text) const;
        std::size_t operator()(const VmString& Input) const;
    };
    // Borrows host or VM text for the duration of one lookup.
    struct LookupKey {
        explicit LookupKey(const Value& Input);
        explicit LookupKey(VmValue Input);
        explicit LookupKey(std::string_view Input) : Type(ValueType::String), Text(Input), Number(0) {}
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
    template<class Visit> void VisitReferences(Visit Visitor) const;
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
    bool ClearMark() noexcept {
        const bool WasMarked = (State & ScriptMarked) != 0;
        State &= ~ScriptMarked;
        return WasMarked;
    }
    ScriptAge Age = ScriptAge::New;
    std::uint8_t ElementMask = 0;
    struct ArrayStorage {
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
        bool IsInline() const noexcept { return Data == Inline; }
        std::size_t Stride() const { return StorageWidth(Kind); }
        std::size_t ExternalBytes() const { return IsInline() ? 0 : Capacity * Stride(); }
        std::span<const VmValue> BoxedValues() const {
            if (Kind != StorageKind::Boxed) return {};
            return {static_cast<const VmValue*>(Data), Size};
        }
        VmValue Get(std::size_t Index) const {
            return ReadStorage(static_cast<const std::byte*>(Data) + Index * Stride(), Kind);
        }
        void Set(std::size_t Index, VmValue Input) {
            WriteStorage(static_cast<std::byte*>(Data) + Index * Stride(), Kind, Input);
        }
        void Erase(std::size_t Index);
    };
    struct MemberTable;
    using Dictionary = std::unique_ptr<MemberTable>;
    // The allocation continues after the header. Arrays carry ArrayStorage,
    // dictionaries own a table, and shaped objects store their fields here.
    // Only an open object that outgrows this space replaces it with a pointer.
    template<class T> T& Payload() noexcept { return *std::launder(reinterpret_cast<T*>(this + 1)); }
    template<class T> const T& Payload() const noexcept { return *std::launder(reinterpret_cast<const T*>(this + 1)); }
    MemberTable* Members() const noexcept { return Payload<Dictionary>().get(); }
    ArrayStorage& Elements() noexcept { return Payload<ArrayStorage>(); }
    const ArrayStorage& Elements() const noexcept { return Payload<ArrayStorage>(); }
    VmValue* Slots() noexcept { return ExternalCapacity ? Payload<VmValue*>() : InlineFields(); }
    const VmValue* Slots() const noexcept { return ExternalCapacity ? Payload<VmValue*>() : InlineFields(); }
    VmValue* InlineFields() noexcept { return reinterpret_cast<VmValue*>(this + 1); }
    const VmValue* InlineFields() const noexcept { return const_cast<ScriptObject*>(this)->InlineFields(); }
    std::size_t AllocationSize() const noexcept;
    bool IsDictionary() const noexcept { return !Shape && !IsArray(); }
    const TypeDescriptor* ArrayElementType() const noexcept;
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
    std::size_t EstimatedScriptBytes = 0; // Live objects and their storage, including buffer size-class rounding.
    std::size_t CollectionCount = 0;
    std::size_t TotalAllocatedScriptObjects = 0;
    std::size_t TotalCollectedScriptObjects = 0;
    std::size_t NextCollectionObjectCount = 0;
    std::size_t NativeRegistryEntries = 0; // Includes expired entries awaiting pruning.
    std::size_t MinorCollectionCount = 0;
    std::size_t MajorCollectionCount = 0;
    std::size_t OldScriptObjectCount = 0;
    std::size_t RememberedObjectCount = 0;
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

enum class DebugErrorOrigin { Operation, FunctionReturn };

#if FEATHER_ENABLE_DEBUGGER
struct DebugFrameView {
    std::size_t FrameId = 0;
    std::uint32_t FunctionId = 0;
    std::string_view FunctionName;
    std::size_t Pc = 0;
    std::optional<SourceLocation> Source;
    bool Breakable = true;
    std::span<const Value> Locals;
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

// A callback-scoped VM view. Inspection is read-only by default; the explicit
// Set*/Evaluate methods are the only supported mutation and debug-execution paths.
class FEATHER_API VmDebugContext final {
public:
    std::size_t GetFrameCount() const;
    DebugFrameView GetFrame(std::size_t FrameId, bool IncludeLocals = true) const;
    std::vector<DebugNamedValue> GetGlobals(std::size_t FrameId) const;
    std::vector<DebugProperty> GetProperties(const Value& Input) const;
    Value Evaluate(std::size_t FrameId, const std::shared_ptr<Module>& Program,
                   std::uint32_t FunctionConstant,
                   const std::vector<Value>& Arguments) const;
    void SetLocal(std::size_t FrameId, std::size_t Slot, Value Input) const;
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
    mutable std::map<std::size_t, std::vector<Value>> LocalSnapshots;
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
#endif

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
    Move, LoadConst, LoadNull, LoadBool, GetGlobal, SetGlobal, Add, Sub, Mul, Div,
    Equal, NotEqual, Less, AddConst, SubConst, MulConst, Negate, ToByte, Jump,
    JumpIfFalse, JumpIfTrue, BranchLess, BranchLessConst, BranchEqual, BranchNotEqual,
    NewObject, NewInstance, GetField, SetField, GetIndex, SetIndex, ResolveMethod, Call,
    CallMethod, MethodRef, ClassValue, Return, LocalRef, ReadRef, WriteRef, CheckType,
    MakeCallback, ForeignFunction, CallForeign, Throw, MakeError, IncrementBranchLessConst, GetIndexOffset, MinAssign, ReturnNull, IsType, EnumValue, LessEqual, CallGlobal,
    Mod, BitAnd, BitOr, BitXor, ShiftLeft, ShiftRight, MakeClosure, PublishDef, NewTypedInstance, BindFactory, NewArray,
    NumBin, NumCmp, NumNeg, ByteToNum, CheckNonNull, LoadSlot, StoreSlot, CallDirect, CallVirtual, ArrayGet, ArraySet, ArrayLength, ArrayAppend, BindImport, LoadImport,
    StringLength, ByteBufferLength, CheckStringReceiver, IsBuiltinBuffer, ByteBufferGet, ByteBufferSet,
    CallStringMethod, CallBufferMethod, StringByteAt, ConcatStrings, Cast, ResolveNative, CallScalar, CallArrayMethod
};

struct Instruction {
    Op Code;
    std::uint8_t Flags;
    std::uint16_t A;
    struct Pair { std::uint16_t B, C; };
    union { Pair BC; std::uint32_t Bx; std::int32_t sBx; };
    enum Flag : std::uint8_t { ArgumentsProven = 16, Proven = 1, CheckReceiver = 2, Invert = 1, Inclusive = 2, Discard = 1, Tail = 2, VirtualOnly = 1 };
};
static_assert(sizeof(Op) == 1 && sizeof(Instruction) == 8);
static_assert(offsetof(Instruction, A) == 2 && offsetof(Instruction, BC) == 4);
static_assert(std::is_trivially_copyable_v<Instruction>);

struct HandlerRegion {
    std::uint32_t Start, End, CatchPc;
    std::uint16_t CatchLocal;
    std::uint16_t LiveTemporaries = 0;
};

enum class TypeKind : std::uint8_t { Dynamic, Primitive, DeclRef, Apply, TypeParam, FunctionSignature, Qualified };
using TypeId = std::uint16_t;
struct TypeExpression {
    TypeKind Kind;
    std::string Name; // Declaration name, qualifier or type parameter owner.
    std::vector<TypeId> Children; // Apply base first, function result last.
    std::uint16_t Parameter = 0;
    bool IsScalarContract() const { return Kind == TypeKind::Primitive || Kind == TypeKind::Dynamic; }
    auto operator<=>(const TypeExpression&) const = default;
};
struct TypeDescriptor {
    TypeKind Kind;
    std::string Name;
    const Module* Owner = nullptr;
    const NativeObjectType* Native = nullptr;
    std::vector<const TypeDescriptor*> Children;
    // Resolved in the declaring module. Applications refer to their base.
    std::uint32_t ClassIndex = UINT32_MAX;
    auto operator<=>(const TypeDescriptor&) const = default;
    FEATHER_API std::string Text() const;
    const TypeDescriptor& Base() const { return Kind == TypeKind::Apply ? *Children.front() : *this; }
};

struct FunctionPrototype {
    std::optional<TypeId> DeclaredType, DeclaredRest;
    bool ProvenResult = false; // Every reachable return satisfies the closed declared result.
    FEATHER_API bool NeedsParameterCheck() const;
    std::vector<Instruction> Code;
    std::uint32_t MaxRegisters = 0;
    std::vector<HandlerRegion> Handlers;
    // Optional debug data; .fbc omits it and a matching .fbs may supply it.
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

struct FEATHER_API Constant {
    enum class Kind { Number, String, Function, Byte, ImportedMethod } Type;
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

enum class FieldDefault : std::uint8_t { Literal, Implicit, EmptyArray };
struct ClassField {
    std::string Name;
    std::string Type;
    Value Default;
    TypeId Contract;
    FieldDefault Initializer = FieldDefault::Literal;
};
struct EnumEntry {
    std::string Name;
    std::int32_t Value;
};
struct EnumLayout {
    std::string Name;
    std::vector<EnumEntry> Entries;
    std::string ImportAlias, ImportName, DefinitionPath, DefinitionName;
    std::uint64_t ImportFingerprint = 0;
};
enum class Visibility : std::uint8_t { Public, Protected, Private };
struct MemberAccess {
    Visibility Level;
    std::string Owner;
};
struct ClassSignature {
    struct Method {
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
struct MethodDeclaration {
    std::string Name;
    bool Override = false;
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

struct MemberReference {
    std::uint16_t Owner;
    std::string Name;
    std::optional<TypeId> Application;
    bool operator==(const MemberReference&) const = default;
};
struct ImportedFunctionRef {
    std::string Alias;
    std::uint16_t Name, Target;
    std::uint64_t Fingerprint;
    TypeId Signature;
    std::optional<TypeId> Rest;
    std::uint16_t Required;
    bool ProvenResult;
};
struct FieldStorageLayout {
    std::vector<FieldLocation> Locations;
    std::vector<unsigned> TracedOffsets;
    unsigned StorageBytes = 0;
    bool DependsOnType = false;
    void Append(StorageKind Kind) {
        auto Width = StorageWidth(Kind);
        auto Offset = (StorageBytes + Width - 1) & ~(Width - 1);
        // The first open field's own alignment already depends on its type.
        DependsOnType |= Kind == StorageKind::Runtime;
        Locations.push_back({DependsOnType ? UINT32_MAX : Offset, Kind});
        if (Kind == StorageKind::Boxed) TracedOffsets.push_back(Offset);
        StorageBytes = Offset + Width;
    }
};
struct BoundClassLayout : FieldStorageLayout {
    std::map<std::string, std::uint32_t, std::less<>> FieldSlots, MethodSlots;
    std::vector<std::uint32_t> Targets;
    std::map<unsigned, std::vector<unsigned>> Interfaces;
};

enum class BindingKind : std::uint8_t { Def, Var, Import, Type };
struct DeclarationBinding {
    BindingKind Kind;
    std::uint16_t Target = 0; // Def: function constant. Var and Type: type expression. Import: zero.
};

class FEATHER_API Module final {
public:
    std::map<std::string, DeclarationBinding, std::less<>> Bindings;
    std::vector<TypeExpression> Types;
    const Bytecode::VerifiedFunction& Verification(const FunctionPrototype& Body) const { return *Verified.at(&Body); }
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
    const auto& GetTypeLinks(bool Enum) const { return Enum ? LinkedEnums : LinkedTypes; }
    std::vector<Constant> Constants;
    std::uint32_t AddNumber(double Input);
    std::uint32_t AddByte(double Input);
    std::uint32_t AddString(std::string Input);
    std::uint32_t AddFunction(std::shared_ptr<FunctionPrototype> Input);
    void Validate() const;
    std::shared_ptr<const Module> FreezeModule() const;
    FieldLocation FieldStorage(unsigned Ref) const { return FieldLocations.at(Ref); }
    unsigned FieldSlot(unsigned Ref) const { return FieldSlots.at(Ref); }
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
    mutable std::unordered_map<std::string, std::pair<std::weak_ptr<const Module>, std::uint32_t>> LinkedTypes, LinkedEnums;
};

class FEATHER_API Builder final {
public:
    std::size_t ABC(Op Code, std::uint16_t A = 0, std::uint16_t B = 0, std::uint16_t C = 0, std::uint8_t Flags = 0);
    std::size_t ABx(Op Code, std::uint16_t A, std::uint32_t Bx);
    std::size_t AsBx(Op Code, std::uint16_t A = 0, std::int32_t Delta = 0);
    void PatchJump(std::size_t Pc, std::size_t Target);
    std::size_t Offset() const { return Code.size(); }
    std::vector<Instruction> Finish() && { return std::move(Code); }
private:
    std::vector<Instruction> Code;
};

// Keep the returned token alive to stay registered; resetting it unregisters.
class FEATHER_API IdleRegistration final {
    friend class Vm;
    explicit IdleRegistration(std::function<Value(double)> Hook) : Hook(std::move(Hook)) {}
    std::function<Value(double)> Hook;
};
class IdleCallbackFault final : public std::exception {
public:
    FEATHER_API explicit IdleCallbackFault(std::exception_ptr Cause);
    const char* what() const noexcept override { return Message.c_str(); }
    std::exception_ptr GetCause() const noexcept { return Cause; }
private:
    std::exception_ptr Cause;
    std::string Message;
};

enum class JitMode { Off, Auto, Eager };
namespace Aot { struct NativeImage; }
struct VmLifetime;

class FEATHER_API Vm final {
public:
    explicit Vm(std::shared_ptr<Module> Program,
                std::size_t MaxScriptObjects = std::numeric_limits<std::size_t>::max(),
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
    Value Run(std::uint32_t FunctionConstant, const std::vector<Value>& Arguments = {});
    // Calls a value using the same callable/metacall rules and current instruction budget.
    bool IsCallable(const Value& Target) const;
    ScriptFunctionAddress GetFunctionAddress(const Value& Function) const;
    Value Call(Value Target, std::vector<Value> Arguments = {});
    // Each call runs on this VM's owner thread. Only the bytes cross threads.
    std::vector<std::uint8_t> SerializeArguments(std::span<const Value> Arguments) const;
    // Root returned script objects if retaining them across GC.
    std::vector<Value> DeserializeArguments(std::span<const std::uint8_t> Bytes);
    Value GetFunctionConstant(const Module& Owner, std::uint32_t Index) const;
    Value GetTypeModule() const { return ExportValue(BuiltinTypeModule); }
    Value GetVmModule() const { return ExportValue(BuiltinVmModule); }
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
    Value CreateEnumNamespace(std::shared_ptr<const Module> Owner, std::uint32_t Index);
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
    ScriptObject* CreateInstance(const std::shared_ptr<const Module>& Owner, std::uint32_t Index,
                                 const TypeDescriptor* InstanceType = nullptr);
    const TypeDescriptor* BindType(const Module& Owner, TypeId Id, const TypeDescriptor* Environment = nullptr);
    bool Accepts(const TypeDescriptor& Type, const Value& Input);
    const TypeDescriptor* NativeInstanceEnvironment(const NativeObject& Input) const;
    const TypeDescriptor* TypeOfInstance(const Value& Input) const;
    const TypeDescriptor* NativeMemberType(const TypeDescriptor& Environment, std::string_view Member);
    const TypeDescriptor* GetNativeTypeEnvironment() const { return NativeEnvironment; }
    Value CallFactory(Value Target, std::vector<Value> Arguments, const TypeDescriptor& Environment);
    ScriptObject* CreateArray(const TypeDescriptor* Element = nullptr);
    const TypeDescriptor* PrimitiveDescriptor(ValueType Type);
    const TypeDescriptor* NativeDescriptor(const NativeTypeId& Type);
    VmValue ImportValue(const Value& Input);
    static Value ExportValue(VmValue Input);
    Value GetGlobal(const std::string& Name) const;
    std::optional<SourceLocation> GetErrorLocation(const Value& Input) const;
    // Position of the most recent uncaught execution fault; reset on a new outer run.
    std::optional<SourceLocation> GetFaultLocation() const { return FaultLocation; }
#if FEATHER_ENABLE_DEBUGGER
    // The controller runs on the VM execution thread. Replace it only while idle.
    void SetDebugController(std::shared_ptr<VmDebugController> Input);
    std::shared_ptr<VmDebugController> GetDebugController() const { return DebugController; }
#endif

    void SetGlobal(std::string Name, Value Input);
    void RegisterNativeFunction(std::string Name, std::shared_ptr<NativeObject> Input);
    RootHandle AddToRoot(Value Input);
    void RegisterNativeObject(const std::shared_ptr<NativeObject>& Input);
    // Force a full collection while the VM is idle. Execution also collects
    // automatically at safe instruction boundaries when its threshold is reached.
    std::size_t CollectGarbage();
    GcStatistics GetGcStatistics() const;
    std::size_t GetScriptObjectCount() const { return YoungScriptHeap.size() + OldScriptHeap.size(); }
    // Optional, shallow host-side check for script objects, functions and typed native objects.
    void ValidateOwnedValue(const Value& Input) const;
    std::uint32_t GetNativeCallDepth() const { return ActiveNativeCalls; }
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
    VmValue MakeClosure(std::shared_ptr<FunctionObject>, std::span<const VmValue>, const TypeDescriptor* = nullptr);
    ScriptObject* AllocateScriptObject(const TypeDescriptor* Type, ObjectShape* Shape);
    static constexpr std::size_t ShortStringLength = 32;
    static constexpr std::size_t ShortStringCapacity = 4096;
    VmValue BoxString(std::string_view Text, const std::shared_ptr<const std::string>& Storage = {});
    VmValue FindShortString(std::string_view Text) const;
    VmValue NewString(std::string_view Text, const std::shared_ptr<const std::string>& Storage);
    template<class Word> VmValue ConcatStrings(const Word* Parts, size_t Count);
    template<bool Allocate> VmValue ConcatStrings(VmString* Left, VmString* Right);
    VmNativeBox* BoxNative(const std::shared_ptr<NativeObject>& Native, ModuleInstance* Instance = nullptr);
    void BindImport(const Module& Importer, const std::string& Alias, VmValue Value);
    void BindConstants(const std::shared_ptr<const Module>& Owner, bool Rooted, ModuleInstance* Instance = nullptr);
    void MaybeCollectGarbage() {
        if (CollectionPending)
            CollectGarbageIfSafe();
    }
    void CollectGarbageIfSafe();
    bool CanCollectDuringRun() const;
    bool MajorCollectionDue() const;
    void RefreshCollectionPending();
    void CheckWrapperPressure() {
        if (!GcSuppressionDepth && StringHeap.size() + NativeHeap.size() >= NextWrapperSweep)
            CollectionPending = true;
    }
    Value RunGcSuppressed(const Value& Callable);
    Value CallNative(NativeObject& Target, std::span<const Value> Arguments);
    enum class Collection { Minor, Major };
    std::size_t CollectGarbageImpl(Collection Kind);
    std::size_t Sweep(Collection Kind, std::size_t Promotions, std::span<ScriptObject* const> NextRemembered);
    void UpdateCollectionThresholds(Collection Kind);
    void Remember(ScriptObject* Object) noexcept;
    void RemoveFromRoot(std::uint64_t Token);
    void RegisterNativeObjectType(std::shared_ptr<NativeObjectType> Input);
    bool OwnsScript(const Value& Input) const;
#if FEATHER_ENABLE_DEBUGGER
    Value EvaluateDebugExpression(ExecutionState& PausedExecution, std::size_t FrameId,
                                  const std::shared_ptr<Module>& EvaluationProgram,
                                  std::uint32_t FunctionConstant,
                                  const std::vector<Value>& Arguments);
#endif

    struct Dispatch;
    friend class Foreign::Detail::Callback;
    Value CallVmValues(ExecutionState& State, const FunctionRuntime& Target, std::span<const VmValue> Arguments);
    Value Execute(ExecutionState& Execution, bool CheckedCallback = false);
#if FEATHER_ENABLE_DEBUGGER
    void ReachDebugSafePoint(ExecutionState& Execution);
    void ReachDebugError(ExecutionState& Execution, const Value& Error,
                         DebugErrorOrigin Origin, std::size_t InstructionPc);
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
    struct ClassLayout {
        const TypeDescriptor* Type;
        std::unique_ptr<ObjectShape> Shape;
        std::vector<VmValue> Defaults;
        std::vector<unsigned> ArrayDefaults;
        std::shared_ptr<const Module> Owner;
        std::uint32_t Index;
        std::unique_ptr<FieldStorageLayout> ResolvedStorage;
        std::vector<const TypeDescriptor*> Fields;
        std::map<const TypeDescriptor*, std::vector<unsigned>> Interfaces;
    };
    ScriptObject* AllocateArray(const TypeDescriptor& Application);
    ScriptObject* AllocateInstance(const ClassLayout& Layout, bool WarmOnly = false);
    std::unordered_map<const TypeDescriptor*, ClassLayout> ClassLayouts;
    ScriptObject* AllocateTyped(Op Opcode, Codegen::TypeGuard& Guard, bool WarmOnly);
    TypeBindings* BindingsFor(const Module& Owner);
    void PrebindTypes(const Module& Owner);
    void InvalidateTypeBindings();
    const TypeDescriptor* ResolveType(const Module& Owner, TypeId Id, const TypeDescriptor* Environment);
    std::set<TypeDescriptor> Descriptors;
    std::unordered_map<const Module*, std::shared_ptr<const Module>> TypeOwners;
    using NativeTypeEntry = std::pair<std::weak_ptr<NativeObject>, const TypeDescriptor*>;
    std::unordered_map<const NativeObject*, NativeTypeEntry> NativeInstanceTypes;
    const TypeDescriptor* DeclarationType(const Module& Owner, std::string_view Name);
    Value CallInEnvironment(Value Target, std::vector<Value> Arguments, const TypeDescriptor* Environment,
                            ExecutionState* GcParent = nullptr);
    std::unordered_map<const NativeObjectType*, std::pair<const Module*, std::uint32_t>> NativeDeclarations;
    const TypeDescriptor* NativeEnvironment = nullptr;
    const TypeDescriptor* ProjectType(const TypeDescriptor& Actual, const TypeDescriptor& Base);
    ObjectShape* RootShape = nullptr;
    // Exact word-sized bins serve objects and growable payloads. The pool
    // outlives both heaps, including during exception unwinding.
    struct StoragePool {
        struct Link { Link* Next; };
        static constexpr std::size_t Unit = sizeof(VmValue);
        static constexpr std::size_t MaxBytes = 512;
        static std::size_t AllocationSize(std::size_t Bytes) noexcept;
        void* Allocate(std::size_t Bytes);
        void Release(void* Data, std::size_t Bytes) noexcept;
        std::array<Link*, MaxBytes / Unit> Free{};
        std::vector<std::unique_ptr<std::byte[]>> Slabs;
    } Pool;
    struct RecycleObject {
        void operator()(ScriptObject* Object) const noexcept;
    };
    using GenerationHeap = std::vector<std::unique_ptr<ScriptObject, RecycleObject>>;
    GenerationHeap YoungScriptHeap, OldScriptHeap;
    friend struct NativeObjectLayout;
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
    std::vector<VmString*> StringHeap;
    // Both intern tables are weak. Single bytes need no hashing or string comparison.
    std::array<VmString*, 256> ByteStrings{};
    std::unordered_map<std::string_view, VmString*> ShortStrings;
    struct ConcatEntry { VmString *Left, *Right, *Result; };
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
    struct ErrorOrigin {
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
    bool HasDebugger() const { return static_cast<bool>(DebugController); }
#else
    static constexpr bool HasDebugger() { return false; }
#endif
    std::unordered_map<std::uint64_t, Value> HostRoots;
    std::vector<std::weak_ptr<NativeObject>> NativeRegistry;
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
    std::size_t InstructionLimit;
    std::vector<std::weak_ptr<IdleRegistration>> IdleHooks;
    std::size_t NextIdleHook = 0;
    bool IdleDispatching = false;
    std::shared_ptr<NativeObject> GcCollect, GcRunSuppressed;
};

} // namespace Feather
