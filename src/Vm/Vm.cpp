#ifdef FEATHER_ENABLE_FFI
#include "../ForeignRuntime.hpp"
#include "../ForeignAbi.hpp"
#endif
#include <Feather/NativeClass.hpp>
#include <Feather/ByteBuffer.hpp>
#include <Feather/Runtime.hpp>
#include <Feather/Utf8.hpp>
#include "Internal.hpp"
#include "LocalReference.hpp"
#include "Optimize.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <functional>
#include <limits>
#include <unordered_set>
#include <utility>

namespace Feather {
namespace {
constexpr std::size_t MaxOperandStackSize = 65'536;

// Both program and module scopes own this cache. Cache existing binding cells,
// not values or misses; assigning and rehashing the globals table leaves cells live.
const Value* ReadGlobalBinding(const Module& Program,
                               const std::unordered_map<std::string, Value>& Globals,
                               std::vector<const Value*>& Bindings, std::uint32_t Id) {
    auto& Binding = Bindings[Id];
    if (!Binding) {
        const auto Found = Globals.find(Program.Constants[Id].Text);
        if (Found != Globals.end()) Binding = &Found->second;
    }
    return Binding;
}

void InitializeParameterLocals(Frame& Next, std::span<const Value> Args) {
    const auto& Body = Next.Function->GetBody();
    Next.Locals.resize(Body.LocalCount);
    for (std::size_t I = 0; I < Body.ParameterCount; ++I) {
        if (I < Args.size()) Next.Locals[I] = Args[I];
        else if (Body.Defaults[I]) Next.Locals[I] = *Body.Defaults[I];
    }
}
void InitializeFrame(Frame& Next, std::shared_ptr<FunctionObject> Function, const std::vector<Value>& Args) {
    Next.Function = std::move(Function);
    Next.Pc = 0;
    Next.ArgumentCount = Args.size();
    if (Next.NeedsArgumentCopy()) Next.Arguments = Args;
    InitializeParameterLocals(Next, Args);
}
void InitializeFrameFromStack(Frame& Next, std::shared_ptr<FunctionObject> Function,
                              std::vector<Value>& Stack, std::size_t Count) {
    const auto& Body = Function->GetBody();
    const auto Start = Stack.size() - Count;
    Next.Function = std::move(Function);
    Next.Pc = 0;
    Next.ArgumentCount = Count;
    if (Next.NeedsArgumentCopy()) Next.Arguments.assign(Stack.begin() + Start, Stack.end());
    Next.Locals.resize(Body.LocalCount);
    for (std::size_t I = 0; I < Body.ParameterCount; ++I) {
        if (I < Count) Next.Locals[I] = std::move(Stack[Start + I]);
        else if (Body.Defaults[I]) Next.Locals[I] = *Body.Defaults[I];
    }
    // The callee frame now owns the arguments.
    Stack.resize(Start - 1);
}
double ArithmeticResult(Op Instruction, double A, double B) {
    switch (Instruction) {
    case Op::Add: case Op::AddConst: return A + B;
    case Op::Sub: case Op::SubConst: return A - B;
    case Op::Mul: case Op::MulConst: return A * B;
    case Op::Div:
        // Preserve explicit IEEE-754 behavior with host divide-by-zero traps.
        if (B == 0) {
            if (A == 0 || std::isnan(A))
                return std::numeric_limits<double>::quiet_NaN();
            return std::copysign(std::numeric_limits<double>::infinity(), A * std::copysign(1.0, B));
        }
        return A / B;
    default: throw std::logic_error("invalid arithmetic opcode");
    }
}
Value NonNumericSum(const Value& Left, const Value& Right) {
    if (Left.GetType() == ValueType::String && Right.GetType() == ValueType::String)
        return Value::String(Left.AsString() + Right.AsString());
    return Value::Error("invalid operands");
}
struct ActiveRunGuard {
    explicit ActiveRunGuard(std::uint32_t& Count, std::function<void()> Finish = {})
        : Count(Count), Finish(std::move(Finish)) { ++Count; }
    ~ActiveRunGuard() { --Count; if (Finish) Finish(); }
    std::uint32_t& Count;
    std::function<void()> Finish;
};
// Core builtin type identities belong to this VM.
constexpr NativeModuleGuid CoreBuiltinsGuid{{0x46,0x65,0x61,0x74,0x68,0x65,0x72,0x00,
                                             0xb1,0x17,0x49,0x81,0x96,0x27,0xa5,0x01}};
class ByteBufferConstructor final : public NativeObject {
public:
    ByteBufferConstructor(NativeObjectType& Type, Vm& Machine) : NativeObject(Type), Buffers(Machine) {}
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    bool IsCallable() const override { return true; }
    Value Call(const std::vector<Value>& Args) override {
        if (Args.size() != 1 || !Args[0].IsNumeric()) return Value::Error("ByteBuffer expects a byte count");
        double Size = Args[0].AsNumber();
        if (!(Size >= 0 && Size <= UINT32_MAX && std::trunc(Size) == Size))
            return Value::Error("ByteBuffer length must be a non-negative integer");
        return Buffers.Create(std::string(static_cast<size_t>(Size), '\0'));
    }
private:
    ByteBufferLibrary Buffers;
};

class ArrayFunction final : public NativeObject {
public:
    ArrayFunction(NativeObjectType& Type, Vm& Machine) : NativeObject(Type), Machine(Machine) {}
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    bool IsCallable() const override { return true; }
    Value Call(const std::vector<Value>& Arguments) override {
        if (!Arguments.empty()) return Value::Error("array expects no arguments");
        return Value::FromScript(Machine.CreateArray());
    }
private:
    Vm& Machine;
};

class MethodReference final : public NativeObject {
public:
    explicit MethodReference(Value Function) : Function(std::move(Function)) {}
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    Value GetMember(const Value& Key) override {
        if (Key.GetType() == ValueType::String && Key.AsString() == "Invoke") return Function;
        return Value::Error("member method requires Invoke");
    }
private:
    Value Function;
};

class ScriptClassValue final : public NativeObject {
public:
    ScriptClassValue(NativeObjectType& Type, std::shared_ptr<Module> Owner, std::uint32_t Index, const std::vector<Value>& Constants)
        : NativeObject(Type), Owner(std::move(Owner)), Index(Index) {
        const auto& Class = this->Owner->Classes[Index];
        for (const auto& [Name, Id] : Class.StaticMethods) Members.emplace(Name, Constants[Id]);
        for (const auto& [Name, Id] : Class.MethodReferences)
            Members.emplace(Name, Value::FromObject(std::make_shared<MethodReference>(Constants[Id])));
    }
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    bool IsCallable() const override { return !Owner->Classes[Index].Interface; }
    Value Call(const std::vector<Value>& Args) override {
        if (!Args.empty() || !IsCallable()) return Value::Error("invalid class construction");
        return Value::FromScript(GetNativeObjectType()->GetVm().CreateInstance(Owner, Index));
    }
    Value GetMember(const Value& Key) override {
        if (Key.GetType() == ValueType::String)
            if (auto It = Members.find(Key.AsString()); It != Members.end()) return It->second;
        return Value::Error("unknown class member");
    }
private:
    std::shared_ptr<Module> Owner;
    std::uint32_t Index;
    std::unordered_map<std::string, Value> Members;
};

class ImportFunction final : public NativeObject {
public:
    ImportFunction(NativeObjectType& Type, Vm& Machine, const std::shared_ptr<ModuleImportCallback>& Resolver)
        : NativeObject(Type), Machine(Machine), Resolver(Resolver) {}
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    bool IsCallable() const override { return true; }
    Value Call(const std::vector<Value>& Arguments) override {
        if (Arguments.size() != 1 || Arguments.front().GetType() != ValueType::String)
            return Value::Error("module import expects one module name");
        auto Callback = Resolver;
        if (!Callback) return Value::Error("no module import callback registered");
        auto Result = (*Callback)(Machine.GetActiveModuleId(), Arguments.front().AsString());
        Machine.ValidateOwnedValue(Result);
        return Result;
    }
private:
    Vm& Machine;
    const std::shared_ptr<ModuleImportCallback>& Resolver;
};

class GetTypeFunction final : public NativeObject {
public:
    explicit GetTypeFunction(NativeObjectType& Type) : NativeObject(Type) {}
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    bool IsCallable() const override { return true; }
    Value Call(const std::vector<Value>& Arguments) override {
        if (Arguments.size() != 1) return Value::Error("get_type requires exactly one argument");
        const auto& Input = Arguments.front();
        switch (Input.GetType()) {
        case ValueType::Null: return Value::String("null");
        case ValueType::Bool: return Value::String("bool");
        case ValueType::Byte: return Value::String("byte");
        case ValueType::Number: return Value::String("number");
        case ValueType::String: return Value::String("string");
        case ValueType::Object:
            switch (Input.GetObjectType()) {
            case ObjectType::Script:
                if (auto* Owner = Input.AsScriptObject()->GetClassModule())
                    return Value::String(Owner->Classes[Input.AsScriptObject()->GetClassIndex()].Name);
                return Value::String(Input.AsScriptObject()->IsArray() ? "Array" : "ScriptObject");
            case ObjectType::Function: return Value::String("Function");
            case ObjectType::Error: return Value::String("Error");
            case ObjectType::Host:
                if (ByteBufferData(Input)) return Value::String("ByteBuffer");
                if (auto* Type = Input.AsNativeObject()->GetInstanceClass()) return Value::String(Type->GetId().Name);
                return Value::String("NativeObject");
            }
        }
        return Value::Error("unrecognized value type");
    }
};
class ModulePathsFunction final : public NativeObject {
public:
    ModulePathsFunction(NativeObjectType& Type, Vm& Machine, bool Write)
        : NativeObject(Type), Machine(Machine), Write(Write) {}
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    bool IsCallable() const override { return true; }
    Value Call(const std::vector<Value>& Arguments) override {
        if (!Write) {
            if (!Arguments.empty()) return Value::Error("GetModulePaths expects no arguments");
            const auto& Paths = Machine.GetModulePaths();
            auto* List = Machine.CreateArray();
            for (const auto& Path : Paths) List->AppendArray(Value::String(Path));
            return Value::FromScript(List);
        }
        if (Arguments.size() != 1 || !Arguments[0].IsScriptObject())
            return Value::Error("SetModulePaths expects a list of strings");
        const auto* List = Arguments[0].AsScriptObject();
        if (!List->IsArray()) return Value::Error("SetModulePaths expects an array of strings");
        const auto Elements = List->GetArrayElements();
        if (Elements.size() > 65536) return Value::Error("too many module paths");
        std::vector<std::string> Paths;
        Paths.reserve(Elements.size());
        for (const auto& Entry : Elements) {
            if (Entry.GetType() != ValueType::String)
                return Value::Error("module path array entries must be strings");
            Paths.push_back(Entry.AsString());
        }
        try { Machine.SetModulePaths(std::move(Paths)); }
        catch (const std::invalid_argument& Failure) { return Value::Error(Failure.what()); }
        return Value::Bool(true);
    }
private:
    Vm& Machine;
    bool Write;
};

class FunctionArgumentsFunction final : public NativeObject {
public:
    FunctionArgumentsFunction(NativeObjectType& Type, ExecutionState* const& Execution, bool Count)
        : NativeObject(Type), Execution(Execution), Count(Count) {}
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    bool IsCallable() const override { return true; }
    Value Call(const std::vector<Value>& Arguments) override {
        if (!Execution || Execution->Frames.empty())
            return Value::Error("no active Feather function");
        const auto Values = Execution->Frames.back().OriginalArguments();
        if (Count) {
            if (!Arguments.empty()) return Value::Error("GetArgumentCount expects no arguments");
            return Value::Number(static_cast<double>(Values.size()));
        }
        if (Arguments.size() != 1 || !Arguments[0].IsNumeric())
            return Value::Error("GetArgument expects one numeric index");
        const auto Index = Arguments[0].AsNumber();
        if (!std::isfinite(Index) || Index < 0 || std::trunc(Index) != Index ||
            Index >= static_cast<double>(Values.size()))
            return Value::Error("function argument index out of range");
        const auto& Argument = Values[static_cast<std::size_t>(Index)];
        if (auto* Slot = LocalReference::Resolve(Argument)) return *Slot;
        return Argument;
    }
private:
    ExecutionState* const& Execution;
    bool Count;
};

class InvokeFunction final : public NativeObject {
public:
    InvokeFunction(NativeObjectType& Type, Vm& Machine) : NativeObject(Type), Machine(Machine) {}
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    bool IsCallable() const override { return true; }
    Value Call(const std::vector<Value>& Arguments) override {
        Value Target;
        std::vector<Value> Expanded;
        if (auto Failure = Expand(Arguments, Target, Expanded); Failure.IsError()) return Failure;
        return Machine.Call(std::move(Target), std::move(Expanded));
    }

    static Value Expand(const std::vector<Value>& Arguments, Value& Target, std::vector<Value>& Expanded) {
        if (Arguments.size() != 2 || !Arguments[1].IsScriptObject() ||
            !Arguments[1].AsScriptObject()->IsArray())
            return Value::Error("Invoke expects a callable and an array");
        const auto Elements = Arguments[1].AsScriptObject()->GetArrayElements();
        Target = Arguments[0];
        // Snapshot the values before replacing Arguments, which may alias Expanded.
        Expanded = std::vector<Value>(Elements.begin(), Elements.end());
        return {};
    }
private:
    Vm& Machine;
};

class BoundFunction final : public NativeObject {
public:
    BoundFunction(NativeObjectType& Type, Value Function, Value Receiver, Value Context)
        : NativeObject(Type), Function(std::move(Function)), Receiver(std::move(Receiver)), Context(std::move(Context)) {
        SetGcVisibleMember("function", this->Function);
        SetGcVisibleMember("receiver", this->Receiver);
        SetGcVisibleMember("context", this->Context);
    }
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    bool IsCallable() const override { return true; }
    Value Expand(std::vector<Value>& Args) const {
        if (Context.GetType() != ValueType::Null) Args.insert(Args.begin(), Context);
        Args.insert(Args.begin(), Receiver);
        return Function;
    }
    Value Call(const std::vector<Value>& Args) override {
        auto Expanded = Args;
        auto Target = Expand(Expanded);
        return GetNativeObjectType()->GetVm().Call(std::move(Target), std::move(Expanded));
    }
private:
    Value Function, Receiver, Context;
};

class BindFunction final : public NativeObject {
public:
    explicit BindFunction(NativeObjectType& Type) : NativeObject(Type) {}
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    bool IsCallable() const override { return true; }
    Value Call(const std::vector<Value>& Args) override {
        if (Args.size() != 3 || !GetNativeObjectType()->GetVm().IsCallable(Args[0]))
            return Value::Error("Bind expects a callable, receiver and context");
        return Value::FromObject(std::make_shared<BoundFunction>(*GetNativeObjectType(), Args[0], Args[1], Args[2]));
    }
};

class RawSetFunction final : public NativeObject {
public:
    explicit RawSetFunction(NativeObjectType& Type) : NativeObject(Type) {}
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    bool IsCallable() const override { return true; }
    Value Call(const std::vector<Value>& Arguments) override {
        if (Arguments.size() != 3 || !Arguments[0].IsScriptObject())
            return Value::Error("RawSet expects a script object, key and value");
        return Arguments[0].AsScriptObject()->SetRaw(Arguments[1], Arguments[2]);
    }
};

class VmModule final : public NativeObject {
public:
    VmModule(NativeObjectType& Type, Value SetPaths, Value GetPaths,
             Value GetArgc, Value GetArgv, Value Invoke, Value Bind, Value RawSet)
        : NativeObject(Type), SetPaths(std::move(SetPaths)), GetPaths(std::move(GetPaths)),
          GetArgc(std::move(GetArgc)), GetArgv(std::move(GetArgv)),
          Invoke(std::move(Invoke)), Bind(std::move(Bind)), RawSet(std::move(RawSet)) {}
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    Value GetMember(const Value& Key) override {
        if (Key.GetType() == ValueType::String) {
            if (Key.AsString() == "SetModulePaths") return SetPaths;
            if (Key.AsString() == "GetModulePaths") return GetPaths;
            if (Key.AsString() == "GetArgumentCount") return GetArgc;
            if (Key.AsString() == "GetArgument") return GetArgv;
            if (Key.AsString() == "Invoke") return Invoke;
            if (Key.AsString() == "Bind") return Bind;
            if (Key.AsString() == "RawSet") return RawSet;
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
};

bool Equal(const Value& Left, const Value& Right) { return Left.Equals(Right); }
std::uint32_t ReadU32(const std::vector<std::uint8_t>& Code, std::size_t& Pc) {
    const auto At = Pc;
    const auto Result = std::uint32_t(Code[At]) |
        (std::uint32_t(Code[At + 1]) << 8) |
        (std::uint32_t(Code[At + 2]) << 16) |
        (std::uint32_t(Code[At + 3]) << 24);
    Pc = At + 4;
    return Result;
}
class OptimizedFunction final : public FunctionObject {
public:
    OptimizedFunction(const std::shared_ptr<Module>& Owner, const std::shared_ptr<FunctionPrototype>& Body,
                      SlotPlan Plan) : FunctionObject(Owner, Body, Plan.WritesParameters), Plan(std::move(Plan)) {}
    const SlotPlan Plan;
};

std::vector<Value> BindConstants(const std::shared_ptr<Module>& Program) {
    std::vector<Value> Values;
    Values.reserve(Program->Constants.size());
    for (const auto& Item : Program->Constants) {
        switch (Item.Type) {
        case Constant::Kind::Number: Values.push_back(Value::Number(Item.Numeric)); break;
        case Constant::Kind::Byte: Values.push_back(Value::Byte(Item.ByteValue)); break;
        case Constant::Kind::String: Values.push_back(Value::String(Item.Text)); break;
        case Constant::Kind::Function: {
            auto Plan = OptimizeFunction(*Item.Function, *Program);
            if (Plan.Arrays.empty() && Plan.Blocks.empty() && Plan.Calls.empty() && Plan.Handlers.empty() && Plan.ComputedKeyStores.empty())
                Values.push_back(Value::FromObject(std::make_shared<FunctionObject>(Program, Item.Function, Plan.WritesParameters)));
            else
                Values.push_back(Value::FromObject(std::make_shared<OptimizedFunction>(Program, Item.Function, std::move(Plan))));
            break;
        }
        }
    }
    return Values;
}
const InstructionLocation* LocationEntryAt(const FunctionPrototype& Body, std::size_t Pc) {
    auto Found = std::lower_bound(Body.Locations.begin(), Body.Locations.end(), Pc,
        [](const InstructionLocation& Location, std::size_t Target) { return Location.Pc < Target; });
    return Found == Body.Locations.end() || Found->Pc != Pc ? nullptr : &*Found;
}
std::optional<SourceLocation> LocationAt(const FunctionPrototype& Body, std::size_t Pc) {
    auto* Found = LocationEntryAt(Body, Pc);
    return Found ? std::optional<SourceLocation>(Found->Source) : std::nullopt;
}

bool IsIdentifier(std::string_view Name) {
    if (Name.empty()) return false;
    auto Alpha = [](char C) { return (C >= 'A' && C <= 'Z') ||
                                      (C >= 'a' && C <= 'z') || C == '_'; };
    if (!Alpha(Name[0])) return false;
    for (char C : Name.substr(1))
        if (!Alpha(C) && (C < '0' || C > '9')) return false;
    return true;
}
} // namespace

class ScriptObject::ArrayMethod final : public NativeObject {
public:
    enum class Operation { Add, Remove, RemoveAt };

    ArrayMethod(ScriptObject& Receiver, Operation Action)
        : Receiver(&Receiver), Machine(Receiver.Owner),
          Lifetime(Machine->Lifetime), Action(Action) {
        // Bound methods trace their receiver only while the method is reachable.
        SetGcVisibleMember("receiver", Value::FromScript(&Receiver));
    }

    ObjectType GetObjectType() const override { return ObjectType::Host; }
    bool IsCallable() const override { return true; }
    Value Call(const std::vector<Value>& Arguments) override {
        if (Arguments.size() != 1) return Value::Error("array method expects exactly one argument");
        if (Lifetime.expired() || !Machine->OwnsScript(Receiver))
            return Value::Error("array receiver is no longer available");

        return Invoke(*Receiver, Action, Arguments.front());
    }

    static std::optional<Operation> Find(std::string_view Name) {
        if (Name == "Add") return Operation::Add;
        if (Name == "Remove") return Operation::Remove;
        if (Name == "RemoveAt") return Operation::RemoveAt;
        return std::nullopt;
    }

    static Value Invoke(ScriptObject& Receiver, Operation Action, const Value& Input) {
        if (Action == Operation::Add) {
            Receiver.AppendArray(Input);
            return Value::Bool(true);
        }
        if (Action == Operation::RemoveAt) {
            auto Index = Receiver.GetArrayIndex(Input);
            if (!Index || !Receiver.RemoveArrayAt(*Index)) return Value::Error("invalid array index");
            return Value::Bool(true);
        }
        auto& Elements = *Receiver.Elements;
        auto Found = std::find_if(Elements.begin(), Elements.end(),
            [&](const Value& Entry) { return Equal(Entry, Input); });
        if (Found == Elements.end()) return Value::Bool(false);
        Elements.erase(Found);
        return Value::Bool(true);
    }

private:
    ScriptObject* Receiver;
    Vm* Machine;
    std::weak_ptr<int> Lifetime;
    Operation Action;
};

std::optional<Value> ScriptObject::GetArrayMethod(std::string_view Name) const {
    auto Action = ArrayMethod::Find(Name);
    if (!Action) return std::nullopt;
    return Value::FromObject(std::make_shared<ArrayMethod>(
        *const_cast<ScriptObject*>(this), *Action));
}

Value ModuleNamespace::GetMember(const Value& Key) {
    auto Instance = Owner.lock();
    if (!Instance) throw std::logic_error("module namespace has expired");
    if (Instance->Initialization != ModuleInstance::State::Initialized)
        return Instance->Initialization == ModuleInstance::State::Failed ?
            Instance->InitializationError : Value::Error("module is not initialized");
    if (Key.GetType() != ValueType::String || !Instance->Exports.contains(Key.AsString()))
        return Value::Error("unknown module export");
    auto Found = Instance->Globals.find(Key.AsString());
    return Found == Instance->Globals.end() ? Value::Error("module export is not initialized") : Found->second;
}

Value ModuleNamespace::SetMember(const Value&, const Value&) {
    return Value::Error("module exports are read-only");
}

std::string ModuleNamespace::GetModuleId() const {
    auto Instance = Owner.lock();
    if (!Instance) throw std::logic_error("module namespace has expired");
    return Instance->Id;
}

Vm::~Vm() = default;

void Vm::SetDebugController(std::shared_ptr<VmDebugController> Input) {
    if (ActiveRuns != 0 || ActiveNativeCalls != 0)
        throw std::logic_error("debug controller can only be replaced while the VM is idle");
    DebugController = std::move(Input);
}

std::size_t VmDebugContext::GetFrameCount() const {
    return Execution->Frames.size();
}

DebugFrameView VmDebugContext::GetFrame(std::size_t FrameId) const {
    if (FrameId >= Execution->Frames.size()) throw std::out_of_range("debug frame ID out of range");
    const auto& Item = Execution->Frames[Execution->Frames.size() - 1 - FrameId];
    auto Pc = FrameId == 0 && TopFramePc ? *TopFramePc : Item.Pc;
    const auto& Owner = Item.Function->GetOwner();
    std::string ModuleId;
    if (Owner != Machine->Program) {
        auto Instance = Machine->ModuleByProgram.find(Owner.get());
        if (Instance == Machine->ModuleByProgram.end())
            throw std::logic_error("debug frame has no module instance");
        ModuleId = Instance->second->Id;
    }
    std::uint32_t FunctionId = 0;
    bool FoundFunction = false;
    for (std::size_t I = 0; I < Owner->Constants.size(); ++I) {
        const auto& Constant = Owner->Constants[I];
        if (Constant.Type == Constant::Kind::Function &&
            Constant.Function.get() == &Item.Function->GetBody()) {
            FunctionId = static_cast<std::uint32_t>(I);
            FoundFunction = true;
            break;
        }
    }
    if (!FoundFunction) throw std::logic_error("debug frame function is not in its module");
    auto* Location = LocationEntryAt(Item.Function->GetBody(), Pc);
    auto Source = Location ? std::optional<SourceLocation>(Location->Source) : std::nullopt;
    if (Source) Source->ModuleId = std::move(ModuleId);
    const auto& Body = Item.Function->GetBody();
    return {FrameId, FunctionId, Body.DebugName, Pc, std::move(Source),
            !Location || Location->Breakable, Item.Locals, Item.Stack, Body.LocalVariables};
}

std::vector<DebugNamedValue> VmDebugContext::GetGlobals(std::size_t FrameId) const {
    (void)GetFrame(FrameId);
    const auto& Internal = Execution->Frames[Execution->Frames.size() - 1 - FrameId];
    const auto& Owner = Internal.Function->GetOwner();
    const auto* Values = &Machine->Globals;
    if (Owner != Machine->Program) {
        auto Instance = Machine->ModuleByProgram.find(Owner.get());
        if (Instance == Machine->ModuleByProgram.end())
            throw std::logic_error("debug frame has no module instance");
        Values = &Instance->second->Globals;
    }
    std::vector<DebugNamedValue> Result;
    Result.reserve(Values->size());
    for (const auto& [Name, Data] : *Values) Result.push_back({Name, Data});
    std::sort(Result.begin(), Result.end(),
              [](const auto& A, const auto& B) { return A.Name < B.Name; });
    return Result;
}

std::vector<DebugProperty> VmDebugContext::GetProperties(const Value& Input) const {
    if (Input.GetType() != ValueType::Object)
        throw std::invalid_argument("debug properties require an object");
    std::vector<DebugProperty> Result;
    if (Input.IsScriptObject()) {
        auto* Script = Input.AsScriptObject();
        if (Script->IsArray()) {
            const auto Elements = Script->GetArrayElements();
            Result.reserve(Elements.size() + 1);
            Result.push_back({Value::String("Length"), Value::Number(static_cast<double>(Elements.size()))});
            for (std::size_t I = 0; I < Elements.size(); ++I)
                Result.push_back({Value::Number(static_cast<double>(I)), Elements[I]});
            return Result;
        }
        if (Script->Shape) {
            Result.reserve(Script->Shape->FieldSlots.size());
            for (const auto& [Key, Slot] : Script->Shape->FieldSlots) {
                auto PublicKey = Key.Type == ValueType::String ? Value::String(Key.Text) : Value::Number(Key.Number);
                Result.push_back({std::move(PublicKey), Script->Slots[Slot]});
            }
        } else {
            Result.reserve(Script->Members.size());
            for (const auto& [Key, Data] : Script->Members) {
                auto PublicKey = Key.Type == ValueType::String ? Value::String(Key.Text) : Value::Number(Key.Number);
                Result.push_back({std::move(PublicKey), Data});
            }
        }
        return Result;
    }
    const auto& Native = Input.AsNativeObject();
    if (auto Error = std::dynamic_pointer_cast<ErrorObject>(Native))
        Result.push_back({Value::String("message"), Value::String(Error->GetMessage())});
    for (const auto& [Name, Data] : Native->GcVisibleMembers)
        Result.push_back({Value::String(Name), Data});
    std::sort(Result.begin(), Result.end(), [](const auto& A, const auto& B) {
        return A.Key.AsString() < B.Key.AsString();
    });
    return Result;
}

Value VmDebugContext::Evaluate(std::size_t FrameId,
                               const std::shared_ptr<Module>& EvaluationProgram,
                               std::uint32_t FunctionConstant,
                               const std::vector<Value>& Arguments) const {
    return Machine->EvaluateDebugExpression(*Execution, FrameId, EvaluationProgram,
                                            FunctionConstant, Arguments);
}

void VmDebugContext::SetLocal(std::size_t FrameId, std::size_t Slot, Value Input) const {
    if (FrameId >= Execution->Frames.size()) throw std::out_of_range("debug frame ID out of range");
    auto& Frame = Execution->Frames[Execution->Frames.size() - 1 - FrameId];
    if (Slot >= Frame.Locals.size()) throw std::out_of_range("debug local slot out of range");
    if (Slot < Frame.ArgumentCount && Frame.Arguments.empty())
        Frame.Arguments.assign(Frame.Locals.begin(), Frame.Locals.begin() + Frame.ArgumentCount);
    if (auto* Referent = LocalReference::Resolve(Frame.Locals[Slot])) *Referent = std::move(Input);
    else Frame.Locals[Slot] = std::move(Input);
}

void VmDebugContext::SetStack(std::size_t FrameId, std::size_t Slot, Value Input) const {
    if (FrameId >= Execution->Frames.size()) throw std::out_of_range("debug frame ID out of range");
    auto& Frame = Execution->Frames[Execution->Frames.size() - 1 - FrameId];
    if (Slot >= Frame.Stack.size()) throw std::out_of_range("debug stack slot out of range");
    if (Input.IsError()) throw std::invalid_argument("cannot assign a failed evaluation to the operand stack");
    Frame.Stack[Slot] = std::move(Input);
}

void VmDebugContext::SetGlobal(std::size_t FrameId, std::string Name, Value Input) const {
    ValidateUtf8(Name);
    if (FrameId >= Execution->Frames.size()) throw std::out_of_range("debug frame ID out of range");
    const auto& Frame = Execution->Frames[Execution->Frames.size() - 1 - FrameId];
    const auto& Owner = Frame.Function->GetOwner();
    if (Owner == Machine->Program)
        Machine->Globals.insert_or_assign(std::move(Name), std::move(Input));
    else {
        auto Found = Machine->ModuleByProgram.find(Owner.get());
        if (Found == Machine->ModuleByProgram.end())
            throw std::logic_error("debug frame has no module instance");
        Found->second->Globals.insert_or_assign(std::move(Name), std::move(Input));
    }
}

Value VmDebugContext::SetProperty(const Value& Target, const Value& Key, Value Input) const {
    if (Target.GetType() != ValueType::Object)
        throw std::invalid_argument("debug property target must be an object");
    Value Result;
    if (Target.IsScriptObject()) Result = Target.AsScriptObject()->SetRaw(Key, Input);
    else Result = Target.AsNativeObject()->SetMember(Key, Input);
    if (Result.IsError()) {
        auto* ErrorValue = dynamic_cast<ErrorObject*>(Result.AsObject());
        throw std::invalid_argument(ErrorValue ? ErrorValue->GetMessage() : "property write failed");
    }
    return Result;
}

Vm::Vm(std::shared_ptr<Module> Input, std::size_t MaxScriptObjects,
       std::size_t MaxInstructionsPerInvocation)
    : ScriptObjectLimit(MaxScriptObjects), InstructionLimit(MaxInstructionsPerInvocation) {
    if (!Input) throw std::invalid_argument("null module");
    if (ScriptObjectLimit == 0) throw std::invalid_argument("ScriptObject limit must be positive");
    if (InstructionLimit == 0) throw std::invalid_argument("instruction limit must be positive");
    Input->Validate();
    SourceProgram = Input;
    Shapes.push_back(std::make_unique<ObjectShape>());
    RootShape = Shapes.front().get();
    UpdateCollectionThresholds();
    auto& ImportType = CreateNativeObjectType<NativeSingletonType>(CoreBuiltinsGuid, "Import");
    BuiltinImport = Value::FromObject(ImportType.Create<ImportFunction>(*this, ImportCallback));
    Globals.emplace("#", BuiltinImport);
    auto& Type = CreateNativeObjectType<NativeSingletonType>(CoreBuiltinsGuid, "get_type");
    BuiltinGetType = Value::FromObject(Type.Create<GetTypeFunction>());
    Globals.emplace("get_type", BuiltinGetType);
    auto& ArrayType = CreateNativeObjectType<NativeSingletonType>(CoreBuiltinsGuid, "array");
    BuiltinArray = Value::FromObject(ArrayType.Create<ArrayFunction>(*this));
    Globals.emplace("array", BuiltinArray);
    auto& BufferType = CreateNativeObjectType<NativeSingletonType>(CoreBuiltinsGuid, "ByteBuffer");
    BuiltinByteBuffer = Value::FromObject(BufferType.Create<ByteBufferConstructor>(*this));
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
    auto& VmModuleType = CreateNativeObjectType<NativeSingletonType>(CoreBuiltinsGuid, "vm");
    BuiltinVmModule = Value::FromObject(VmModuleType.Create<VmModule>(
        std::move(SetPaths), std::move(GetPaths),
        std::move(GetArgc), std::move(GetArgv), std::move(Invoke), std::move(Bind),
        Value::FromObject(RawSetType.Create<RawSetFunction>())));
    // Freeze the mutable builder's module before any execution.
    Program = std::make_shared<Module>(*Input);
    for (auto& Item : Program->Constants) {
        if (Item.Type == Constant::Kind::Function)
            Item.Function = std::make_shared<FunctionPrototype>(*Item.Function);
    }
    ConstantValues = BindConstants(Program);
    GlobalBindings.resize(Program->Constants.size());
}

void Vm::LoadModule(std::string Id, std::shared_ptr<Module> Source,
                    std::vector<std::string> ExportNames,
                    std::span<const std::uint8_t> Identity) {
    if (Id.empty()) throw std::invalid_argument("loaded module ID must be nonempty");
    ValidateUtf8(Id);
    if (!Source) throw std::invalid_argument("null loaded module");
    std::unordered_set<std::string> Exports;
    for (const auto& Name : ExportNames)
        if (!IsIdentifier(Name) || !Exports.insert(Name).second)
            throw std::invalid_argument("invalid loaded module export");
    if (auto Found = LoadedModules.find(Id); Found != LoadedModules.end()) {
        if (IsModuleBuiltFrom(Id, Source, Identity) && Found->second->Exports == Exports) return;
        throw std::invalid_argument("module ID already belongs to another program");
    }
    if (LoadedModules.size() >= 65'536) throw std::invalid_argument("too many loaded modules");
    Source->Validate();
    auto Instance = std::make_shared<ModuleInstance>();
    Instance->Globals.emplace("#", BuiltinImport);
    Instance->Globals.emplace("get_type", BuiltinGetType);
    Instance->Globals.emplace("array", BuiltinArray);
    Instance->Globals.emplace("ByteBuffer", BuiltinByteBuffer);
    Instance->Id = Id;
    Instance->Source = Source;
    if (!Identity.empty())
        Instance->Identity = std::make_shared<const std::vector<std::uint8_t>>(Identity.begin(), Identity.end());
    Instance->Program = std::make_shared<Module>(*Source);
    Instance->Exports = std::move(Exports);
    for (auto& Item : Instance->Program->Constants)
        if (Item.Type == Constant::Kind::Function)
            Item.Function = std::make_shared<FunctionPrototype>(*Item.Function);
    Instance->ConstantValues = BindConstants(Instance->Program);
    Instance->GlobalBindings.resize(Instance->Program->Constants.size());
    Instance->Namespace = std::make_shared<ModuleNamespace>(Instance);
    auto [Inserted, _] = LoadedModules.emplace(Id, Instance);
    try { ModuleByProgram.emplace(Instance->Program.get(), Instance); }
    catch (...) { LoadedModules.erase(Inserted); throw; }
}

bool Vm::IsModuleBuiltFrom(std::string_view Id, const std::shared_ptr<Module>& Source,
                           std::span<const std::uint8_t> Identity) const {
    auto Found = LoadedModules.find(std::string(Id));
    if (Found == LoadedModules.end()) return false;
    const auto& Recorded = Found->second->Identity;
    if (Identity.empty()) return !Recorded && Found->second->Source == Source;
    return Recorded && std::equal(Identity.begin(), Identity.end(), Recorded->begin(), Recorded->end());
}

Value Vm::GetModuleGlobal(std::string_view Id, const std::string& Name) const {
    ValidateUtf8(Name);
    auto Found = LoadedModules.find(std::string(Id));
    if (Found == LoadedModules.end()) throw std::invalid_argument("unknown loaded module");
    auto Global = Found->second->Globals.find(Name);
    return Global == Found->second->Globals.end() ? Value::Error("undefined global") : Global->second;
}

void Vm::SetModuleGlobal(std::string_view Id, std::string Name, Value Input) {
    ValidateUtf8(Name);
    auto Found = LoadedModules.find(std::string(Id));
    if (Found == LoadedModules.end()) throw std::invalid_argument("unknown loaded module");
    Found->second->Globals.insert_or_assign(std::move(Name), std::move(Input));
}

Value Vm::GetModuleNamespace(std::string_view Id) const {
    auto Found = LoadedModules.find(std::string(Id));
    if (Found == LoadedModules.end()) throw std::invalid_argument("unknown loaded module");
    return Value::FromObject(Found->second->Namespace);
}

std::string Vm::GetActiveModuleId() const {
    if (!ActiveExecution || ActiveExecution->Frames.empty()) return {};
    const auto& Owner = ActiveExecution->Frames.back().Function->GetOwner();
    if (Owner == Program) return {};
    auto Found = ModuleByProgram.find(Owner.get());
    if (Found == ModuleByProgram.end()) throw std::logic_error("active function has no module instance");
    return Found->second->Id;
}

ScriptObject* Vm::AllocateScriptObject() {
    MaybeCollectGarbage();
    if (ScriptHeap.size() >= ScriptObjectLimit) throw std::bad_alloc();
    auto NewObject = std::unique_ptr<ScriptObject>(new ScriptObject(this));
    auto* Result = NewObject.get();
    ScriptHeap.push_back(std::move(NewObject));
    try { ScriptObjects.insert(Result); }
    catch (...) { ScriptHeap.pop_back(); throw; }
    ++TotalAllocatedScriptObjects;
    if (ScriptHeap.size() >= NextCollectionObjectCount)
        CollectionPending = true;
    return Result;
}
ScriptObject* Vm::CreateScriptObject() { return AllocateScriptObject(); }
ScriptObject* Vm::CreateInstance(const std::shared_ptr<Module>& Owner, std::uint32_t Index) {
    if ((Owner != Program && !ModuleByProgram.contains(Owner.get())) || Index >= Owner->Classes.size() ||
        Owner->Classes[Index].Interface || !Owner->Classes[Index].ImportAlias.empty()) throw std::invalid_argument("invalid class construction");
    const auto& Fields = Owner->Classes[Index].Fields;
    auto& Shape = ClassShapes[{Owner, Index}];
    if (!Shape) {
        auto Layout = std::make_unique<ObjectShape>();
        for (std::uint32_t I = 0; I < Fields.size(); ++I)
            Layout->FieldSlots.emplace(ScriptObject::Key{ValueType::String, Fields[I].Name, 0}, I);
        Shape = std::move(Layout);
    }
    auto* Instance = AllocateScriptObject();
    Instance->Shape = Shape.get();
    Instance->Slots.reserve(Fields.size());
    for (const auto& F : Fields) Instance->Slots.push_back(F.Default);
    Instance->ClassModule = Owner;
    Instance->ClassIndex = Index;
    return Instance;
}
ScriptObject* Vm::CreateArray() {
    auto Elements = std::make_unique<std::vector<Value>>();
    auto* Result = AllocateScriptObject();
    Result->Shape = nullptr;
    Result->Elements = std::move(Elements);
    return Result;
}
bool Vm::OwnsScript(ScriptObject* Input) const {
    return ScriptObjects.contains(Input);
}
Value Vm::GetGlobal(const std::string& Name) const {
    ValidateUtf8(Name); // Validate the host-supplied UTF-8 key.
    auto Found = Globals.find(Name);
    return Found == Globals.end() ? Value::Error("undefined global") : Found->second;
}
void Vm::ValidateOwnedValue(const Value& Input) const {
    if (Input.GetType() != ValueType::Object) return;
    if (Input.IsScriptObject()) {
        if (!OwnsScript(Input.AsScriptObject()))
            throw std::invalid_argument("ScriptObject belongs to another VM");
        return;
    }
    const auto* Type = Input.AsNativeObject()->GetNativeObjectType();
    if (Type && &Type->GetVm() != this)
        throw std::invalid_argument("native object belongs to another VM");
    if (Input.GetObjectType() == ObjectType::Function) {
        auto* Function = FunctionObject::FromObject(Input.AsObject());
        if (!Function || (Function->GetOwner() != Program &&
                          !ModuleByProgram.contains(Function->GetOwner().get())))
            throw std::invalid_argument("function belongs to another VM module");
    }
}
void Vm::SetGlobal(std::string Name, Value Input) {
    ValidateUtf8(Name);
    Globals.insert_or_assign(std::move(Name), std::move(Input));
}
void Vm::RegisterNativeFunction(std::string Name, std::shared_ptr<NativeObject> Input) {
    if (!Input || !Input->IsCallable()) throw std::invalid_argument("native function must be callable");
    ValidateUtf8(Name);
    RegisterNativeObject(Input);
    SetGlobal(std::move(Name), Value::FromObject(std::move(Input)));
}

RootHandle::RootHandle(Vm* InputOwner, std::weak_ptr<int> InputLifetime, std::uint64_t InputToken)
    : Owner(InputOwner), Lifetime(std::move(InputLifetime)), Token(InputToken) {}
RootHandle::RootHandle(RootHandle&& Other) noexcept
    : Owner(std::exchange(Other.Owner, nullptr)), Lifetime(std::move(Other.Lifetime)),
      Token(std::exchange(Other.Token, 0)) {}
RootHandle& RootHandle::operator=(RootHandle&& Other) noexcept {
    if (this != &Other) {
        if (Token && !Lifetime.expired()) Owner->RemoveFromRoot(Token);
        Owner = std::exchange(Other.Owner, nullptr);
        Lifetime = std::move(Other.Lifetime);
        Token = std::exchange(Other.Token, 0);
    }
    return *this;
}
RootHandle::~RootHandle() {
    if (Token && !Lifetime.expired()) Owner->RemoveFromRoot(Token);
}
Value RootHandle::Get() const {
    if (!Token || Lifetime.expired()) throw std::logic_error("RootHandle is invalid");
    return Owner->HostRoots.at(Token);
}
void RootHandle::Reset() {
    if (!Token) throw std::logic_error("RootHandle already released");
    if (!Lifetime.expired()) Owner->RemoveFromRoot(Token);
    Owner = nullptr;
    Token = 0;
    Lifetime.reset();
}
RootHandle Vm::AddToRoot(Value Input) {
    if (NextRootToken == 0) throw std::overflow_error("RootHandle token space exhausted");
    auto Token = NextRootToken++;
    HostRoots.emplace(Token, std::move(Input));
    return RootHandle(this, Lifetime, Token);
}
void Vm::RemoveFromRoot(std::uint64_t Token) {
    if (HostRoots.erase(Token) != 1) throw std::logic_error("RootHandle already released");
}
void Vm::RegisterNativeObjectType(std::shared_ptr<NativeObjectType> Input) {
    if (!Input) throw std::invalid_argument("null NativeObjectType");
    if (&Input->GetVm() != this)
        throw std::invalid_argument("NativeObjectType belongs to another VM");
    bool Any = false;
    for (auto Byte : Input->GetId().Module.Bytes) Any = Any || Byte != 0;
    if (!Any) throw std::invalid_argument("native module GUID is zero");
    if (NativeTypes.contains(Input->GetId()))
        throw std::invalid_argument("duplicate native object type");
    OwnedNativeTypes.push_back(Input);
    try { NativeTypes.emplace(Input->GetId(), Input.get()); }
    catch (...) {
        OwnedNativeTypes.pop_back();
        throw;
    }
}

NativeObjectType* Vm::FindNativeObjectType(const NativeTypeId& Id) const {
    auto Found = NativeTypes.find(Id);
    return Found == NativeTypes.end() ? nullptr : Found->second;
}
Value Vm::Run(std::uint32_t FunctionConstant, const std::vector<Value>& Arguments) {
    if (ActiveRuns == 0) { FaultLocation.reset(); FaultException = {}; FaultObject = nullptr; }
    if (FunctionConstant >= ConstantValues.size() || Program->Constants[FunctionConstant].Type != Constant::Kind::Function)
        throw std::invalid_argument("entry is not a function constant");
    ExecutionState Execution;
    InitializeFrame(Execution.Frames.Enter(),
        std::static_pointer_cast<FunctionObject>(ConstantValues[FunctionConstant].AsNativeObject()), Arguments);
    return Execute(Execution);
}

ScriptFunctionAddress Vm::GetFunctionAddress(const Value& Input) const {
    if (Input.GetType() != ValueType::Object || Input.GetObjectType() != ObjectType::Function)
        throw std::invalid_argument("expected a script function");
    ValidateOwnedValue(Input);
    const auto* Function = static_cast<const FunctionObject*>(Input.AsObject());
    const auto* Table = &ConstantValues;
    ScriptFunctionAddress Address{};
    if (Function->GetOwner() != Program) {
        const auto& Instance = *ModuleByProgram.at(Function->GetOwner().get());
        if (!Instance.Identity)
            throw std::invalid_argument("function module has no transferable program identity");
        Table = &Instance.ConstantValues;
        Address.ModuleId = Instance.Id;
        Address.ModuleIdentity = Instance.Identity;
    }
    auto Found = std::find_if(Table->begin(), Table->end(), [&](const Value& Entry) {
        return Entry.GetType() == ValueType::Object && Entry.AsObject() == Function;
    });
    if (Found == Table->end()) throw std::invalid_argument("function has no address in its module");
    Address.Constant = static_cast<std::uint32_t>(Found - Table->begin());
    return Address;
}

const Value* Vm::FindScriptMethod(const ScriptObject& Object, const std::string& Name,
                                  std::uint32_t* FunctionConstant) const {
    auto* Owner = Object.GetClassModule();
    if (!Owner) return nullptr;
    const auto& Methods = Owner->Classes[Object.GetClassIndex()].Methods;
    auto It = Methods.find(Name);
    if (It == Methods.end()) return nullptr;
    if (FunctionConstant) *FunctionConstant = It->second;
    const auto& Constants = Owner == Program.get() ? ConstantValues : ModuleByProgram.at(Owner)->ConstantValues;
    return &Constants[It->second];
}
bool Vm::IsCallable(const Value& Input) const {
    if (Input.IsScriptObject()) return FindScriptMethod(*Input.AsScriptObject(), "meta:call") != nullptr;
    return Input.GetType() == ValueType::Object && !Input.IsScriptObject() && Input.AsNativeObject()->IsCallable();
}
Value Vm::Call(Value Target, std::vector<Value> Arguments) {
    if (ActiveRuns >= 64) throw std::runtime_error("VM reentrant call depth exceeded");
    std::vector<RootHandle> Roots;
    Roots.push_back(AddToRoot(Target));
    for (const auto& Argument : Arguments) Roots.push_back(AddToRoot(Argument));
    for (unsigned Depth = 0; Depth < 64; ++Depth) {
        if (Target.GetType() != ValueType::Object) return Value::Error("value is not callable");
        if (Target.IsScriptObject()) {
            auto* Fn = FindScriptMethod(*Target.AsScriptObject(), "meta:call");
            if (!Fn) return Value::Error("value is not callable");
            Arguments.insert(Arguments.begin(), Target);
            Target = *Fn;
        }
        auto* Native = Target.AsNativeObject().get();
        if (!Native->IsCallable()) return Value::Error("value is not callable");
        if (auto* Bound = dynamic_cast<BoundFunction*>(Native)) {
            Target = Bound->Expand(Arguments);
            Roots.push_back(AddToRoot(Target));
            for (const auto& A : Arguments) Roots.push_back(AddToRoot(A));
            continue;
        }
        if (dynamic_cast<InvokeFunction*>(Native)) {
            if (Depth == 63) return Value::Error("Invoke forwarding limit exceeded");
            if (auto Failure = InvokeFunction::Expand(Arguments, Target, Arguments); Failure.IsError())
                return Failure;
            Roots.push_back(AddToRoot(Target));
            for (const auto& Argument : Arguments) Roots.push_back(AddToRoot(Argument));
            continue;
        }
        if (Native->HasFlag(Object::Flag::ScriptFunction)) {
            ExecutionState Execution;
            InitializeFrame(Execution.Frames.Enter(),
                std::static_pointer_cast<FunctionObject>(Target.AsNativeObject()), Arguments);
            return Execute(Execution);
        }
        ActiveRunGuard Guard(ActiveNativeCalls);
        auto Result = Native->Call(Arguments);
        return Result;
    }
    return Value::Error("Invoke forwarding limit exceeded");
}

Value Vm::RunModule(std::string_view Id, std::uint32_t FunctionConstant,
                    const std::vector<Value>& Arguments) {
    if (ActiveRuns == 0) { FaultLocation.reset(); FaultException = {}; FaultObject = nullptr; }
    auto Found = LoadedModules.find(std::string(Id));
    if (Found == LoadedModules.end()) throw std::invalid_argument("unknown loaded module");
    const auto& Instance = *Found->second;
    if (FunctionConstant >= Instance.ConstantValues.size() || Instance.Program->Constants[FunctionConstant].Type != Constant::Kind::Function)
        throw std::invalid_argument("entry is not a function constant");
    ExecutionState Execution;
    InitializeFrame(Execution.Frames.Enter(),
        std::static_pointer_cast<FunctionObject>(Instance.ConstantValues[FunctionConstant].AsNativeObject()), Arguments);
    return Execute(Execution);
}

const std::vector<std::string>& Vm::GetModulePaths() const {
    return static_cast<VmModule*>(BuiltinVmModule.AsObject())->Paths;
}

void Vm::SetModulePaths(std::vector<std::string> Paths) {
    if (Paths.size() > 65536) throw std::invalid_argument("too many module paths");
    for (const auto& Path : Paths) {
        if (Path.empty() || Path.find('\0') != std::string::npos)
            throw std::invalid_argument("module paths must be non-empty strings without NUL");
        ValidateUtf8(Path);
    }
    static_cast<VmModule*>(BuiltinVmModule.AsObject())->Paths = std::move(Paths);
}

Value Vm::EvaluateDebugExpression(ExecutionState& PausedExecution, std::size_t FrameId,
                                  const std::shared_ptr<Module>& EvaluationProgram,
                                  std::uint32_t FunctionConstant,
                                  const std::vector<Value>& Arguments) {
    if (!EvaluationProgram) throw std::invalid_argument("missing debug expression program");
    if (FrameId >= PausedExecution.Frames.size())
        throw std::out_of_range("debug frame ID out of range");
    EvaluationProgram->Validate();

    const auto& PausedFrame = PausedExecution.Frames[PausedExecution.Frames.size() - 1 - FrameId];
    const auto& PausedOwner = PausedFrame.Function->GetOwner();
    const std::unordered_map<std::string, Value>* PausedGlobals = &Globals;
    if (PausedOwner != Program) {
        auto Found = ModuleByProgram.find(PausedOwner.get());
        if (Found == ModuleByProgram.end()) throw std::logic_error("debug frame has no module instance");
        PausedGlobals = &Found->second->Globals;
    }

    auto Instance = std::make_shared<ModuleInstance>();
    Instance->Id = "<debug-expression>";
    Instance->Source = EvaluationProgram;
    Instance->Program = std::make_shared<Module>(*EvaluationProgram);
    Instance->Globals = *PausedGlobals;
    for (auto& Item : Instance->Program->Constants)
        if (Item.Type == Constant::Kind::Function)
            Item.Function = std::make_shared<FunctionPrototype>(*Item.Function);
    Instance->ConstantValues = BindConstants(Instance->Program);
    Instance->GlobalBindings.resize(Instance->Program->Constants.size());
    if (FunctionConstant >= Instance->ConstantValues.size() || Instance->Program->Constants[FunctionConstant].Type != Constant::Kind::Function)
        throw std::invalid_argument("debug expression entry is not a function constant");
    auto [Registration, Inserted] = ModuleByProgram.emplace(Instance->Program.get(), Instance);
    if (!Inserted) throw std::logic_error("debug expression module identity collision");
    struct EvaluationGuard {
        Vm& Machine;
        const Module* Program;
        explicit EvaluationGuard(Vm& Input, const Module* Program)
            : Machine(Input), Program(Program) { ++Machine.DebugCallbackSuppression; }
        ~EvaluationGuard() {
            --Machine.DebugCallbackSuppression;
            Machine.ModuleByProgram.erase(Program);
        }
    } Guard(*this, Instance->Program.get());

    ExecutionState Evaluation;
    InitializeFrame(Evaluation.Frames.Enter(),
        std::static_pointer_cast<FunctionObject>(Instance->ConstantValues[FunctionConstant].AsNativeObject()), Arguments);
    auto Result = Execute(Evaluation);
    if (Result.GetType() == ValueType::Object && Result.GetObjectType() == ObjectType::Function) {
        auto* Function = FunctionObject::FromObject(Result.AsObject());
        if (Function && Function->GetOwner() == Instance->Program)
            throw std::invalid_argument("debug expression cannot return a temporary function");
    }
    return Result;
}

Value Vm::InitializeModule(std::string_view Id, std::uint32_t Initializer) {
    auto Found = LoadedModules.find(std::string(Id));
    if (Found == LoadedModules.end()) throw std::invalid_argument("unknown loaded module");
    auto& Instance = *Found->second;
    if (Instance.Initialization == ModuleInstance::State::Initializing)
        throw std::runtime_error("circular module initialization");
    if (Instance.Initialization == ModuleInstance::State::Initialized) return {};
    if (Instance.Initialization == ModuleInstance::State::Failed)
        return Instance.InitializationError;
    if (Initializer >= Instance.ConstantValues.size() || Instance.Program->Constants[Initializer].Type != Constant::Kind::Function ||
        Instance.Program->Constants[Initializer].Function->ParameterCount != 0)
        throw std::invalid_argument("invalid loaded module initializer");
    Instance.Initialization = ModuleInstance::State::Initializing;
    try {
        auto Result = RunModule(Id, Initializer);
        if (Result.IsError()) {
            Instance.InitializationError = Result;
            Instance.Initialization = ModuleInstance::State::Failed;
        } else Instance.Initialization = ModuleInstance::State::Initialized;
        return Result;
    } catch (...) {
        Instance.Initialization = ModuleInstance::State::Loaded;
        throw;
    }
}

std::optional<SourceLocation> Vm::GetErrorLocation(const Value& Input) const {
    if (!Input.IsError()) return std::nullopt;
    auto* Error = dynamic_cast<ErrorObject*>(Input.AsObject());
    if (!Error) return std::nullopt;
    auto Found = ErrorLocations.find(Error);
    if (Found == ErrorLocations.end()) return std::nullopt;
    auto Owner = Found->second.Lifetime.lock();
    if (!Owner || Owner.get() != Error) return std::nullopt;
    return Found->second.Source;
}

// Keep uncommon dispatch handlers out of the interpreter loop, including in LTO builds.
#if defined(_MSC_VER)
#define FEATHER_VM_NOINLINE __declspec(noinline)
#elif defined(__GNUC__)
#define FEATHER_VM_NOINLINE __attribute__((noinline))
#else
#define FEATHER_VM_NOINLINE
#endif

std::size_t FieldCacheIndex(const Object* Function, std::size_t Pc) noexcept {
    const auto Address = reinterpret_cast<std::uintptr_t>(Function);
    return ((Address >> 4) ^ (Pc * static_cast<std::size_t>(0x9e3779b9u))) & 1023u;
}

FEATHER_VM_NOINLINE const Value* Vm::FindSiteMethod(const Frame& Current, std::size_t Pc,
                                                    const ScriptObject& Receiver, const std::string& Name) {
    const auto* Owner = Receiver.GetClassModule();
    if (!Owner) return nullptr;
    // Debug expression functions can be temporary.
    if (DebugController) return FindScriptMethod(Receiver, Name);
    const auto Class = Receiver.GetClassIndex();
    if (!MethodCaches) MethodCaches = std::make_unique<MethodCacheTable>();
    auto& Entry = (*MethodCaches)[FieldCacheIndex(Current.Function.get(), Pc) % MethodCaches->size()];
    if (Entry.Function == Current.Function.get() && Entry.Pc == Pc && Entry.Owner == Owner &&
        Entry.ClassIndex == Class) {
        const auto& Constants = Owner == Program.get() ? ConstantValues : ModuleByProgram.at(Owner)->ConstantValues;
        return &Constants[Entry.FunctionConstant];
    }
    std::uint32_t Constant;
    auto* Method = FindScriptMethod(Receiver, Name, &Constant);
    if (Method) Entry = {Current.Function.get(), Pc, Owner, Class, Constant};
    return Method;
}

FEATHER_VM_NOINLINE bool Vm::TryUpdateLocalField(Frame& Current, ScriptObject& Receiver,
                                                const std::vector<Value>& Constants) {
    // Prepare was charged by dispatch. Both reads, arithmetic and store/discard cost four more.
    constexpr unsigned Charges = 4;
    if (!Receiver.Shape || InstructionsRemaining < Charges ||
        Current.Stack.size() > MaxOperandStackSize - 5) return false;
    const auto Pc = Current.Pc - FieldLoadSize;
    const auto& Code = Current.Function->GetBody().Code;
    if (!FieldUpdates) FieldUpdates = std::make_unique<FieldUpdateTable>();
    auto& Entry = (*FieldUpdates)[FieldCacheIndex(Current.Function.get(), Pc) % FieldUpdates->size()];
    if (Entry.Function != Current.Function.get() || Entry.Pc != Pc || Entry.Shape != Receiver.Shape) {
        auto DstPc = Pc + FieldLoadSize + 1;
        auto SrcPc = Pc + 5 * FieldLoadSize + 1;
        const auto& Slots = Receiver.Shape->FieldSlots;
        const auto Dst = Slots.find(std::string_view(Constants[ReadU32(Code, DstPc)].AsString()));
        const auto Src = Slots.find(std::string_view(Constants[ReadU32(Code, SrcPc)].AsString()));
        if (Dst != Slots.end() && Src != Slots.end()) {
            const auto* Owner = Receiver.GetClassModule();
            const auto Mask = Owner ? PrimitiveTypeMask(Owner->Classes[Receiver.GetClassIndex()].Fields[Dst->second].Type)
                                    : std::uint8_t{UINT8_MAX};
            Entry = {{Current.Function.get(), Pc, Receiver.Shape, Dst->second, Mask}, Src->second};
        }
        return false;
    }
    auto& Dst = Receiver.Slots[Entry.Slot];
    const auto& Src = Receiver.Slots[Entry.SourceSlot];
    if (Dst.Type != ValueType::Number || Src.Type != ValueType::Number || Dst.Raised || Src.Raised ||
        !(Entry.AcceptedTypes & TypeBit(ValueType::Number))) return false;
    if (static_cast<Op>(Code[Pc + 6 * FieldLoadSize]) == Op::Add) Dst.Data.Numeric += Src.Data.Numeric;
    else Dst.Data.Numeric -= Src.Data.Numeric;
    InstructionsRemaining -= Charges;
    Current.Pc = Pc + FieldUpdateSize;
    return true;
}

template<bool Direct>
FEATHER_VM_NOINLINE bool Vm::TryLoadLocalField(Frame& Current, Op Instruction, const Value& Receiver,
                                              const std::vector<Value>& Constants, std::size_t& FaultPc) {
    if (DebugController || !Receiver.IsScriptObject() || Current.Stack.size() > MaxOperandStackSize - 2)
        return false;
    auto* Object = Receiver.AsScriptObject();
    if (Object->IsArray()) {
        if (Instruction != ReadLocalField) return false;
        return TryCallArrayMethod(Current, *Object, Constants, FaultPc);
    }
    if (Instruction == PrepareLocalField || Instruction == UpdateLocalField) {
        if (Instruction == UpdateLocalField && TryUpdateLocalField(Current, *Object, Constants)) return true;
        auto Resume = Current.Pc + 1;
        const auto& Key = Constants[ReadU32(Current.Function->GetBody().Code, Resume)];
        // Keep the original receiver and key rooted across arbitrary RHS calls.
        Current.Stack.push_back(Receiver);
        Current.Stack.push_back(Key);
        Current.Pc = Resume;
        return true;
    }
    auto PushField = [&](const Value& Field) {
        if constexpr (Direct) Current.Stack.emplace_back();
        Current.Stack.push_back(Field);
    };
    if (Object->Shape) {
        auto& Entry = FieldCaches[FieldCacheIndex(Current.Function.get(), Current.Pc)];
        if (Entry.Function == Current.Function.get() && Entry.Pc == Current.Pc &&
            Entry.Shape == Object->Shape) {
            const auto& Found = Object->Slots[Entry.Slot];
            if (Found.IsError()) return false;
            PushField(Found);
            Current.Pc += 5;
            return true;
        }
        auto Resume = Current.Pc + 1;
        const auto& Key = Constants[ReadU32(Current.Function->GetBody().Code, Resume)];
        const auto Found = Object->Shape->FieldSlots.find(std::string_view(Key.AsString()));
        if (Found == Object->Shape->FieldSlots.end()) return false;
        const auto& Result = Object->Slots[Found->second];
        if (Result.IsError()) return false;
        Entry = {Current.Function.get(), Current.Pc, Object->Shape, Found->second};
        PushField(Result);
        Current.Pc = Resume;
        return true;
    }
    auto Resume = Current.Pc + 1;
    const auto& Key = Constants[ReadU32(Current.Function->GetBody().Code, Resume)];
    const auto Found = Object->Members.find(std::string_view(Key.AsString()));
    if (Found == Object->Members.end() || Found->second.IsError()) return false;
    PushField(Found->second);
    Current.Pc = Resume;
    return true;
}

bool Vm::TryCallArrayMethod(Frame& Current, ScriptObject& Receiver,
                            const std::vector<Value>& Constants, std::size_t& FaultPc) {
    // Only consume a read that immediately becomes a call. An extracted method
    // keeps its identity and owns a GC-visible receiver through the normal path.
    constexpr std::size_t SkippedInstructions = 3; // field, argument, call
    const auto& Function = *Current.Function;
    const auto& Code = Function.GetBody().Code;
    const auto FieldPc = Current.Pc + 1; // GetField operand
    constexpr std::size_t OperandBytes = 4;
    constexpr std::size_t CallBytes = 3;
    const auto ArgumentPc = FieldPc + OperandBytes;
    const auto CallPc = ArgumentPc + 1 + OperandBytes;
    if (CallPc > Code.size() || Code.size() - CallPc < CallBytes)
        return false;
    const auto CallOp = static_cast<Op>(Code[Current.Pc]) == Op::PrepareCallField ? Op::CallField : Op::Call;
    const auto ArgumentOp = static_cast<Op>(Code[ArgumentPc]);
    if ((ArgumentOp != Op::GetLocal && ArgumentOp != Op::Const) ||
        static_cast<Op>(Code[CallPc]) != CallOp || Code[CallPc + 1] != 1 || Code[CallPc + 2] != 0)
        return false;
    if (CollectionPending || InstructionsRemaining < SkippedInstructions)
        return false;
    auto Pc = FieldPc;
    const auto& Key = Constants[ReadU32(Code, Pc)];
    auto Operation = ScriptObject::ArrayMethod::Find(Key.AsString());
    if (!Operation) return false;
    Pc = ArgumentPc + 1;
    const Value* Argument;
    if (ArgumentOp == Op::GetLocal) {
        Argument = &Current.Locals[ReadU32(Code, Pc)];
        if (Argument->IsError()) return false; // Attribute the Error to its original instruction.
    } else {
        const auto Index = ReadU32(Code, Pc);
        const auto Kind = Function.GetOwner()->Constants[Index].Type;
        if (Kind != Constant::Kind::Number && Kind != Constant::Kind::Byte && Kind != Constant::Kind::String)
            return false; // Buffer constants, for example, have allocation side effects.
        Argument = &Constants[Index];
    }
    if (*Operation == ScriptObject::ArrayMethod::Operation::RemoveAt && !Receiver.GetArrayIndex(*Argument))
        return false; // Generic path attaches the Error to the original call site.
    FaultPc = Pc;
    InstructionsRemaining -= SkippedInstructions;
    Current.Pc = Pc + 3;
    ActiveRunGuard NativeGuard(ActiveNativeCalls);
    Current.Stack.push_back(ScriptObject::ArrayMethod::Invoke(Receiver, *Operation, *Argument));
    return true;
}

FEATHER_VM_NOINLINE const Value* Vm::TryLocalIndex(Frame& Current, const std::vector<Value>& Constants) {
    const auto& Function = static_cast<const OptimizedFunction&>(*Current.Function);
    const auto& Plan = Function.Plan.Arrays[ReadU32(Function.GetBody().Code, Current.Pc)];
    const auto& Receiver = Current.Locals[Plan.Key.ArraySlot];
    if (DebugController || !Receiver.IsScriptObject() || !Receiver.Data.Script->IsArray() ||
        Current.Stack.size() > MaxOperandStackSize - 2) return &Receiver;

    auto KeyValue = [&](const ArrayKey& Key) -> const Value& {
        return Key.Constant ? Constants[Key.KeyId] : Current.Locals[Key.KeyId];
    };
    auto NumericKey = [](const ArrayKey& Key, const Value& Source, double& Number) {
        if (Source.Type == ValueType::Number) {
            Number = Key.Adjusted ? Source.Data.Numeric + Key.Delta : Source.Data.Numeric;
            return true;
        }
        if (Source.Type != ValueType::Byte || Key.Adjusted) return false;
        Number = Source.Data.ByteValue;
        return true;
    };
    const auto& Key = KeyValue(Plan.Key);
    double Number;
    if (!NumericKey(Plan.Key, Key, Number)) return &Receiver;
    auto* Array = Receiver.Data.Script;
    using Kind = ArrayIndexPlan::Kind;
    if (Plan.Operation == Kind::Read || Plan.Operation == Kind::ReadToLocal || Plan.Operation == Kind::AddToLocal) {
        const auto Index = Array->GetArrayIndex(Number);
        if (!Index) return &Receiver;
        const auto& Result = (*Array->Elements)[*Index];
        if (Result.Raised) return &Receiver;
        if (Plan.Operation == Kind::Read || InstructionsRemaining < Plan.ExtraCharges ||
            (Plan.Operation == Kind::AddToLocal && Result.Type != ValueType::Number)) {
            Current.Stack.push_back(Result);
            Current.Pc = Plan.AccessEnd;
            return nullptr;
        }
        auto& Destination = Current.Locals[Plan.Local];
        if (Plan.Operation == Kind::ReadToLocal) Destination = Result;
        else Destination = Value::Number(Result.Data.Numeric + Plan.Addend);
    } else {
        const Value* Input = nullptr;
        if (InstructionsRemaining >= Plan.ExtraCharges) {
            if (Plan.Operation == Kind::WriteLocal && Current.Stack.size() <= MaxOperandStackSize - 3)
                Input = &Current.Locals[Plan.Local];
            if (Plan.Operation == Kind::CopyElement && Current.Stack.size() <= MaxOperandStackSize - 4) {
                const auto& Source = Current.Locals[Plan.Source.ArraySlot];
                double SourceKey;
                if (Source.IsScriptObject() && Source.Data.Script->IsArray() &&
                    NumericKey(Plan.Source, KeyValue(Plan.Source), SourceKey)) {
                    if (auto Index = Source.Data.Script->GetArrayIndex(SourceKey))
                        Input = &(*Source.Data.Script->Elements)[*Index];
                }
            }
        }
        const auto Index = Input && !Input->Raised ? Array->GetArrayIndex(Number) : std::nullopt;
        if (!Index) {
            // Snapshot the receiver and key across RHS effects or a partial budget.
            Current.Stack.push_back(Receiver);
            Current.Stack.push_back(Plan.Key.Adjusted ? Value::Number(Number) : Key);
            Current.Pc = Plan.AccessEnd;
            return nullptr;
        }
        (*Array->Elements)[*Index] = *Input;
        if (!Plan.Discard) Current.Stack.push_back(*Input);
    }
    InstructionsRemaining -= Plan.ExtraCharges;
    Current.Pc = Plan.ResumePc;
    return nullptr;
}

FEATHER_VM_NOINLINE bool Vm::TryStoreLocalMember(Frame& Current) {
    auto& Stack = Current.Stack;
    const auto Base = Stack.size() - 3;
    const auto& Receiver = Stack[Base];
    const auto& Key = Stack[Base + 1];
    auto& Input = Stack.back();
    if (DebugController || !Receiver.IsScriptObject() || Input.IsError())
        return false;
    auto* Object = Receiver.AsScriptObject();
    if (Object->IsArray()) {
        const auto Index = Object->GetArrayIndex(Key);
        if (!Index) return false;
        (*Object->Elements)[*Index] = Input;
    } else if (Object->Shape) {
        auto& Entry = FieldCaches[FieldCacheIndex(Current.Function.get(), Current.Pc)];
        if (Entry.Function != Current.Function.get() || Entry.Pc != Current.Pc ||
            Entry.Shape != Object->Shape) {
            if (Key.GetType() != ValueType::String) return false;
            // A computed key can name different slots at this PC. Only cache constant keys.
            if (const auto* Fn = dynamic_cast<const OptimizedFunction*>(Current.Function.get())) {
                const auto& Stores = Fn->Plan.ComputedKeyStores;
                if (std::binary_search(Stores.begin(), Stores.end(), Current.Pc)) return false;
            }
            auto Found = Object->Shape->FieldSlots.find(std::string_view(Key.AsString()));
            if (Found == Object->Shape->FieldSlots.end()) return false;
            const auto* Owner = Object->GetClassModule();
            const auto Mask = Owner ? PrimitiveTypeMask(Owner->Classes[Object->GetClassIndex()].Fields[Found->second].Type)
                                    : std::uint8_t{UINT8_MAX};
            Entry = {Current.Function.get(), Current.Pc, Object->Shape, Found->second, Mask};
        }
        if (!(Entry.AcceptedTypes & TypeBit(Input.GetType()))) return false;
        Object->Slots[Entry.Slot] = Input;
    } else {
        if (Key.GetType() != ValueType::String) return false;
        auto Found = Object->Members.find(std::string_view(Key.AsString()));
        if (Found == Object->Members.end()) return false;
        Found->second = Input;
    }
    const auto& Code = Current.Function->GetBody().Code;
    if (Current.Pc < Code.size() && static_cast<Op>(Code[Current.Pc]) == Op::Pop) {
        ++Current.Pc;
        Stack.resize(Base);
    } else {
        Stack[Base] = std::move(Input);
        Stack.resize(Base + 1);
    }
    return true;
}

FEATHER_VM_NOINLINE bool Vm::TryEnterSlotCall(ExecutionState& Execution, const Value*& Target) {
    auto& Frames = Execution.Frames;
    auto& Caller = Frames.back();
    const auto& Function = static_cast<const OptimizedFunction&>(*Caller.Function);
    const auto& Call = Function.Plan.Calls[ReadU32(Function.GetBody().Code, Caller.Pc)];
    auto* Instance = Caller.Instance;
    if (Call.Global) {
        auto& Scope = Instance ? Instance->Globals : Globals;
        auto& Bindings = Instance ? Instance->GlobalBindings : GlobalBindings;
        Target = ReadGlobalBinding(*Function.GetOwner(), Scope, Bindings, Call.Target);
        if (!Target) return false;
    } else {
        Target = &Caller.Locals[Call.Target];
    }

    const auto Count = Call.Arguments.size();
    if (DebugController || Frames.size() >= 1024 ||
        Count + 1 > MaxOperandStackSize - Caller.Stack.size() || Target->GetType() != ValueType::Object)
        return false;
    auto* Callee = FunctionObject::FromObject(Target->AsObject());
    if (!Callee || Callee->GetOwner() != Function.GetOwner()) return false;
    for (auto Slot : Call.Arguments) {
        const auto& Arg = Caller.Locals[Slot];
        if (Arg.IsError()) return false; // Replay the load to record its source location.
    }

    auto Owner = std::static_pointer_cast<FunctionObject>(Target->AsNativeObject());
    Caller.Pc = Call.ResumePc;
    auto& Next = Frames.Enter();
    const auto& Locals = Frames[Frames.size() - 2].Locals; // Enter can relocate Caller.
    Next.Function = std::move(Owner);
    Next.Pc = 0;
    Next.Instance = Instance;
    Next.ArgumentCount = Count;
    if (Next.NeedsArgumentCopy()) {
        Next.Arguments.reserve(Count);
        for (auto Slot : Call.Arguments) Next.Arguments.push_back(Locals[Slot]);
        InitializeParameterLocals(Next, Next.Arguments);
    } else {
        const auto& Body = Callee->GetBody();
        Next.Locals.resize(Body.LocalCount);
        for (std::size_t I = 0; I < Count; ++I) Next.Locals[I] = Locals[Call.Arguments[I]];
        for (std::size_t I = Count; I < Body.ParameterCount; ++I)
            if (Body.Defaults[I]) Next.Locals[I] = *Body.Defaults[I];
    }
    return true;
}

Value Vm::Execute(ExecutionState& Execution) {
    if (ActiveRuns == 0) {
        FaultLocation.reset();
        FaultException = {};
        FaultObject = nullptr;
        for (auto It = ErrorLocations.begin(); It != ErrorLocations.end(); ) {
            if (It->second.Lifetime.expired()) It = ErrorLocations.erase(It);
            else ++It;
        }
    }
    const bool OuterRun = ActiveRuns == 0;
    if (OuterRun) {
        InstructionsRemaining = InstructionLimit;
    }
    ActiveRunGuard Guard(ActiveRuns);
    auto* PreviousExecution = ActiveExecution;
    ActiveExecution = &Execution;
    struct RestoreExecution {
        ExecutionState*& Target;
        ExecutionState* Previous;
        ~RestoreExecution() { Target = Previous; }
    } Restore{ActiveExecution, PreviousExecution};
    auto& Frames = Execution.Frames;
    auto BindFrame = [&](Frame& Target) {
        const auto& Owner = Target.Function->GetOwner();
        Target.Instance = Owner == Program ? nullptr : ModuleByProgram.at(Owner.get()).get();
    };
    BindFrame(Frames.back());
    auto PushFrame = [&](const std::shared_ptr<FunctionObject>& Function,
                         const std::vector<Value>& Args) {
        if (Frames.size() >= 1024) throw std::runtime_error("VM call depth exceeded");
        InitializeFrame(Frames.Enter(), Function, Args);
        BindFrame(Frames.back());
    };
    // A reentrant Execute has its own buffer. Release argument values after each call.
    std::vector<Value> CallArguments;
    const FunctionPrototype* FaultBody = nullptr;
    std::size_t FaultPc = 0;
    std::string_view FaultModuleId;
    struct ScriptFault { Value Error; };
    try {
    // Resume dispatch only after a script handler has restored its frame and PC.
    for (;;) {
        try {
    while (!Frames.empty()) {
        MaybeCollectGarbage();
        if (DebugController && DebugCallbackSuppression == 0)
            ReachDebugSafePoint(Execution);
        Frame& Next = Frames.back();
        FaultBody = &Next.Function->GetBody();
        FaultPc = Next.Pc;
        // Bound constants retain the function across frame moves/pops.
        // Borrow its owner only for this instruction.
        const auto& FrameOwner = Next.Function->GetOwner();
        auto* FrameInstance = Next.Instance;
        FaultModuleId = FrameInstance ? std::string_view(FrameInstance->Id) : std::string_view{};
        const auto& FrameConstants = FrameInstance ? FrameInstance->ConstantValues : ConstantValues;
        auto& FrameGlobals = FrameInstance ? FrameInstance->Globals : Globals;
        if (InstructionsRemaining == 0)
            throw std::runtime_error("VM instruction budget exceeded");
        --InstructionsRemaining;
        Frame& Current = Next;
        const auto& Code = Current.Function->GetBody().Code;
        if (Current.Pc >= Code.size()) throw std::runtime_error("VM PC out of range");
        auto InstructionStart = Current.Pc;
        auto Instruction = static_cast<Op>(Code[Current.Pc++]);
        auto Pop = [&]() -> Value {
            if (Current.Stack.empty()) throw std::runtime_error("VM stack underflow");
            Value Result = std::move(Current.Stack.back());
            Current.Stack.pop_back();
            return Result;
        };
        auto CheckStackSpace = [&] {
            if (Current.Stack.size() >= MaxOperandStackSize) throw std::runtime_error("VM stack limit exceeded");
        };
        auto PushPrimitive = [&](Value Input) {
            CheckStackSpace();
            Current.Stack.push_back(std::move(Input));
        };
        auto Raise = [&](Value Error, DebugErrorOrigin Origin) {
            if (auto* Object = dynamic_cast<ErrorObject*>(Error.AsObject())) {
                auto Found = ErrorLocations.find(Object);
                if (Found == ErrorLocations.end() || Found->second.Lifetime.expired()) {
                    if (auto Source = LocationAt(Current.Function->GetBody(), InstructionStart)) {
                        Source->ModuleId = FaultModuleId;
                        ErrorLocations.insert_or_assign(Object, ErrorOrigin{Error.AsNativeObject(), *Source});
                    }
                }
            }
            // The debugger can edit visible stack slots while stopped. Keep the pending exception separately.
            PushPrimitive(Error);
            ReachDebugError(Execution, Current.Stack.back(), Origin, InstructionStart);
            throw ScriptFault{std::move(Error)};
        };
        auto Push = [&](Value Input, DebugErrorOrigin Origin = DebugErrorOrigin::Operation) {
            if (Input.IsError()) Raise(std::move(Input), Origin);
            PushPrimitive(std::move(Input));
        };
#ifdef FEATHER_TYPE_CONTRACTS
        if (InstructionStart == 0) {
            const auto& Body = Current.Function->GetBody();
            for (std::size_t I = 0; I < Body.ParameterTypes.size(); ++I) {
                std::string_view Type = Body.ParameterTypes[I];
                const Value* Arg = &Current.Locals[I];
                if (Type.starts_with("ffi ")) continue; // The ABI marshaler validates foreign arguments.
                if (Type.starts_with("byref ")) {
                    Type.remove_prefix(6);
                    Arg = LocalReference::Resolve(*Arg);
                }
                if (!Arg || !FrameOwner->Accepts(Type, *Arg))
                    Raise(Value::Error("expected argument " + std::to_string(I + 1) + " of type " + std::string(Type)), DebugErrorOrigin::Operation);
            }
        }
#endif
        auto DispatchCall = [&](auto&& Self, Value Target, std::vector<Value>&& Args,
                                unsigned Depth) -> void {
            if (Depth >= 64) {
                Push(Value::Error("Invoke forwarding limit exceeded"), DebugErrorOrigin::Operation); return;
            }
            if (Target.GetType() != ValueType::Object) {
                Push(Value::Error("value is not callable"),
                     DebugErrorOrigin::Operation); return;
            }
            if (Target.IsScriptObject()) {
                auto* Fn = FindScriptMethod(*Target.AsScriptObject(), "meta:call");
                if (!Fn) { Push(Value::Error("value is not callable"), DebugErrorOrigin::Operation); return; }
                Args.insert(Args.begin(), Target);
                Target = *Fn;
            }
            auto* Native = Target.AsNativeObject().get();
            if (!Native->IsCallable()) {
                Push(Value::Error("value is not callable"),
                     DebugErrorOrigin::Operation); return;
            }
            if (auto* Bound = dynamic_cast<BoundFunction*>(Native)) {
                auto Function = Bound->Expand(Args);
                Self(Self, std::move(Function), std::move(Args), Depth + 1); return;
            }
            if (dynamic_cast<InvokeFunction*>(Native)) {
                if (Depth == 63) {
                    Push(Value::Error("Invoke forwarding limit exceeded"), DebugErrorOrigin::Operation);
                    return;
                }
                if (auto Failure = InvokeFunction::Expand(Args, Target, Args); Failure.IsError()) {
                    Push(std::move(Failure), DebugErrorOrigin::FunctionReturn);
                    return;
                }
                Self(Self, std::move(Target), std::move(Args), Depth + 1);
            } else if (Native->HasFlag(Object::Flag::ScriptFunction)) {
                auto Function = std::static_pointer_cast<FunctionObject>(Target.AsNativeObject());
                if (Function->GetOwner() != Program &&
                    !ModuleByProgram.contains(Function->GetOwner().get()))
                    throw std::invalid_argument("function belongs to another VM module");
                PushFrame(Function, Args);
            } else {
                ActiveRunGuard NativeGuard(ActiveNativeCalls);
                Push(Native->Call(Args), DebugErrorOrigin::FunctionReturn);
            }
        };
        switch (Instruction) {
        case Op::Const: {
            auto Id = ReadU32(Code, Current.Pc);
            PushPrimitive(FrameConstants[Id]);
            break;
        }
        case Op::Null: PushPrimitive({}); break;
        case Op::True: PushPrimitive(Value::Bool(true)); break;
        case Op::False: PushPrimitive(Value::Bool(false)); break;
        case Op::Pop: Pop(); break;
        case OptimizedLocal: {
            const auto& Plan = static_cast<const OptimizedFunction&>(*Current.Function).Plan;
            const auto& Block = Plan.Blocks[ReadU32(Code, Current.Pc)];
            const auto& Source = Current.Locals[Block.Source];
            if (!DebugController) {
                // MatchBlock validates the numeric constant when preparing a less-than loop guard.
                if (Block.Operation == SlotBlock::Kind::CompareConstant && Source.Type == ValueType::Number &&
                    Current.Stack.size() <= MaxOperandStackSize - 2) {
                    Current.Pc = Source.Data.Numeric < FrameConstants[Block.Operand].Data.Numeric ?
                        Block.EndPc : Block.FalsePc;
                    break;
                }
                switch (Block.Operation) {
                case SlotBlock::Kind::CompareConstant:
                    break;
                case SlotBlock::Kind::CompareLocal: {
                    const auto& Right = Current.Locals[Block.Operand];
                    if (Source.Type != ValueType::Number || Right.Type != ValueType::Number ||
                        Current.Stack.size() > MaxOperandStackSize - 2) break;
                    Current.Pc = Source.Data.Numeric < Right.Data.Numeric ? Block.EndPc : Block.FalsePc;
                    continue;
                }
                case SlotBlock::Kind::CompareEqualLiteral: {
                    if (Source.IsError() || Current.Stack.size() > MaxOperandStackSize - 2) break;
                    const auto Literal = static_cast<Op>(Block.Operand);
                    const bool Matches = Literal == Op::Null ? Source.Type == ValueType::Null :
                        Source.Type == ValueType::Bool && Source.Data.Boolean == (Literal == Op::True);
                    Current.Pc = Matches != (Block.BinaryOp == Op::NotEqual) ? Block.EndPc : Block.FalsePc;
                    continue;
                }
                case SlotBlock::Kind::CompareEqualConstant:
                case SlotBlock::Kind::CompareEqualLocal: {
                    const auto& Right = Block.Operation == SlotBlock::Kind::CompareEqualConstant ?
                        FrameConstants[Block.Operand] : Current.Locals[Block.Operand];
                    if (Source.IsError() || Right.IsError() || Current.Stack.size() > MaxOperandStackSize - 2) break;
                    const bool Taken = Equal(Source, Right) != (Block.BinaryOp == Op::NotEqual);
                    Current.Pc = Taken ? Block.EndPc : Block.FalsePc;
                    continue;
                }
                case SlotBlock::Kind::MoveLocal:
                    if (Source.IsError() || Current.Stack.size() >= MaxOperandStackSize) break;
                    Current.Locals[Block.Destination] = Source;
                    Current.Pc = Block.EndPc;
                    continue;
                case SlotBlock::Kind::Arithmetic: {
                    if (Source.Type != ValueType::Number || Current.Stack.size() >= MaxOperandStackSize ||
                        Current.Locals[Block.Operand].Type != ValueType::Number) break;
                    double Result = Source.Data.Numeric;
                    for (std::size_t I = 0; I < Block.StepCount; ++I) {
                        const auto& Step = Plan.Steps[Block.FirstStep + I];
                        const double Right = FrameConstants[Step.Constant].Data.Numeric;
                        Result = ArithmeticResult(Step.Operation, Result, Right);
                    }
                    Current.Locals[Block.Operand].Data.Numeric = Result;
                    Current.Pc = Block.EndPc;
                    continue;
                }
                case SlotBlock::Kind::BinaryLocal:
                case SlotBlock::Kind::BinaryConstant: {
                    const auto& Right = Block.Operation == SlotBlock::Kind::BinaryLocal ?
                        Current.Locals[Block.Operand] : FrameConstants[Block.Operand];
                    auto& Destination = Current.Locals[Block.Destination];
                    if (Source.Type != ValueType::Number || Right.Type != ValueType::Number ||
                        Destination.Type != ValueType::Number || Current.Stack.size() > MaxOperandStackSize - 2) break;
                    Destination.Data.Numeric = ArithmeticResult(Block.BinaryOp, Source.Data.Numeric, Right.Data.Numeric);
                    Current.Pc = Block.EndPc;
                    continue;
                }
                }
            }
            // Replay the original GetLocal; subsequent instructions still have their original PCs.
            Push(Source);
            break;
        }
        case CallFromSlots: {
            const Value* Target = nullptr;
            if (!TryEnterSlotCall(Execution, Target)) {
                if (Target) Push(*Target);
                else Push(Value::Error("undefined global"), DebugErrorOrigin::Operation);
            }
            break;
        }
        case Op::LocalRef: {
            auto Slot = ReadU32(Code, Current.Pc);
            if (!Current.ReferenceLifetime) Current.ReferenceLifetime = std::make_shared<bool>(true);
            Push(Value::FromObject(std::make_shared<LocalReference>(Current.ReferenceLifetime, Current.Locals[Slot])));
            break;
        }
        case Op::ReadRef: case Op::WriteRef: {
            auto* Slot = LocalReference::Resolve(Current.Locals[ReadU32(Code, Current.Pc)]);
            if (!Slot) throw std::runtime_error("byref requires a live local variable");
            if (Instruction == Op::ReadRef) Push(*Slot);
            else *Slot = Current.Stack.back();
            break;
        }
        case Op::GetLocal: {
            const auto& Local = Current.Locals[ReadU32(Code, Current.Pc)];
            if (Local.IsError()) Raise(Local, DebugErrorOrigin::Operation);
            CheckStackSpace();
            Current.Stack.push_back(Local);
            break;
        }
        case Op::StoreLocal: {
            auto Id = ReadU32(Code, Current.Pc);
            Current.Locals[Id] = std::move(Current.Stack.back());
            Current.Stack.pop_back();
            break;
        }
        case ReturnDestination: case Op::SetLocal: {
            auto Id = ReadU32(Code, Current.Pc);
            Current.Locals[Id] = Current.Stack.back(); break;
        }
        case Op::GetGlobal: {
            auto Id = ReadU32(Code, Current.Pc);
            auto& Bindings = FrameInstance ? FrameInstance->GlobalBindings : GlobalBindings;
            const auto* Binding = ReadGlobalBinding(*FrameOwner, FrameGlobals, Bindings, Id);
            if (!Binding)
                Push(Value::Error("undefined global"), DebugErrorOrigin::Operation);
            else Push(*Binding);
            break;
        }
        case Op::SetGlobal: {
            auto Id = ReadU32(Code, Current.Pc);
            const auto& Name = FrameOwner->Constants[Id].Text;
            const auto& Value = Current.Stack.back();
            if (!FrameOwner->Classes.empty() && Value.GetType() == ValueType::Object && !Value.IsScriptObject()) {
                auto* Namespace = dynamic_cast<ModuleNamespace*>(Value.AsObject());
                if (Namespace) {
                    auto Found = LoadedModules.find(Namespace->GetModuleId());
                    if (Found == LoadedModules.end()) throw std::runtime_error("module namespace belongs to another VM");
                    const auto& Dependency = *Found->second;
                    std::optional<std::uint64_t> Fingerprint;
                    for (const auto& Type : FrameOwner->Classes) {
                        if (Type.ImportAlias != Name) continue;
                        if (!Fingerprint && Dependency.Identity) Fingerprint = Module::Fingerprint(*Dependency.Identity);
                        if (!Fingerprint || Type.ImportFingerprint != *Fingerprint)
                            throw std::runtime_error("module changed since compilation: " + Dependency.Id);
                        const auto& Classes = Dependency.Program->Classes;
                        auto It = std::find_if(Classes.begin(), Classes.end(), [&](const auto& T){ return T.Name == Type.ImportName; });
                        if (It == Classes.end()) throw std::runtime_error("missing imported class " + Type.ImportName);
                        FrameOwner->LinkedTypes[Type.Name] = {Dependency.Program, static_cast<std::uint32_t>(It - Classes.begin())};
                    }
                }
            }
            FrameGlobals[Name] = Value; break;
        }
        case Op::AddToLocal: case Op::AddConstToLocal: {
            const auto Slots = ReadU32(Code, Current.Pc);
            auto& Left = Current.Locals[Slots & 0xffff];
            const auto& Right = Instruction == Op::AddToLocal ?
                Current.Locals[Slots >> 16] : FrameConstants[Slots >> 16];
            if (Left.Type == ValueType::Number && Right.Type == ValueType::Number) {
                Left.Data.Numeric += Right.Data.Numeric;
            } else if (Left.IsNumeric() && Right.IsNumeric()) {
                Left = Value::Number(Left.AsNumber() + Right.AsNumber());
            } else {
                // Keep the operation result visible to the debugger before assigning it.
                Push(NonNumericSum(Left, Right), DebugErrorOrigin::Operation);
                Left = Pop();
            }
            break;
        }
        case Op::AddConst: case Op::SubConst: case Op::MulConst: {
            const auto Right = FrameConstants[ReadU32(Code, Current.Pc)].Data.Numeric;
            auto& Left = Current.Stack.back();
            if (Left.Type == ValueType::Number) {
                Left.Data.Numeric = ArithmeticResult(Instruction, Left.Data.Numeric, Right);
            } else if (Left.IsNumeric()) {
                Left = Value::Number(ArithmeticResult(Instruction, Left.AsNumber(), Right));
            } else {
                Pop();
                Push(Value::Error("invalid operands"), DebugErrorOrigin::Operation);
            }
            break;
        }
        case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: {
            if (Current.Stack.size() < 2) throw std::runtime_error("VM stack underflow");
            auto& Left = Current.Stack[Current.Stack.size() - 2];
            const auto& Right = Current.Stack.back();
            if (Left.Type == ValueType::Number && Right.Type == ValueType::Number) {
                Left.Data.Numeric = ArithmeticResult(Instruction, Left.Data.Numeric, Right.Data.Numeric);
            } else if (Left.IsNumeric() && Right.IsNumeric()) {
                Left = Value::Number(ArithmeticResult(Instruction, Left.AsNumber(), Right.AsNumber()));
            } else {
                auto B = Pop();
                auto A = Pop();
                Push(Instruction == Op::Add ? NonNumericSum(A, B) : Value::Error("invalid operands"),
                     DebugErrorOrigin::Operation);
                break;
            }
            Current.Stack.pop_back();
            break;
        }
        case BranchEqual: case BranchNotEqual: case BranchLess: {
            Instruction = static_cast<Op>(static_cast<unsigned>(Instruction) & 0x7f);
            if (!DebugController && Current.Stack.size() >= 2) {
                const auto Size = Current.Stack.size();
                const auto& Left = Current.Stack[Size - 2];
                const auto& Right = Current.Stack[Size - 1];
                if (Instruction != Op::Less || (Left.IsNumeric() && Right.IsNumeric())) {
                    bool Taken = Instruction == Op::Less ? Left.AsNumber() < Right.AsNumber() :
                        Equal(Left, Right) != (Instruction == Op::NotEqual);
                    if (Code[Current.Pc] == static_cast<std::uint8_t>(Op::False)) {
                        Taken = !Taken;
                        Current.Pc += 2; // False, Equal
                    }
                    Current.Stack.pop_back();
                    Current.Stack.pop_back();
                    Current.Pc += JumpSize; // JumpIf skips the unconditional jump when true.
                    if (Taken) Current.Pc += JumpSize;
                    else {
                        ++Current.Pc;
                        const auto Offset = std::bit_cast<std::int32_t>(ReadU32(Code, Current.Pc));
                        Current.Pc = static_cast<std::size_t>(static_cast<std::int64_t>(Current.Pc) + Offset);
                    }
                    break;
                }
            }
            [[fallthrough]];
        }
        case Op::NotEqual: case Op::Equal: case Op::Less: {
            const auto Size = Current.Stack.size();
            if (Size >= 2 && Current.Stack[Size - 2].IsNumeric() &&
                Current.Stack[Size - 1].IsNumeric()) {
                const double A = Current.Stack[Size - 2].AsNumber();
                const double B = Current.Stack[Size - 1].AsNumber();
                // Numeric/bool results cannot need ownership or Error hooks;
                // replacing two values with one also cannot exceed the stack limit.
                Current.Stack[Size - 2] = Value::Bool(Instruction == Op::Less ? A < B :
                                                      (A == B) != (Instruction == Op::NotEqual));
                Current.Stack.pop_back();
                break;
            }
            auto Right = Pop(); auto Left = Pop();
            if (Instruction != Op::Less) {
                Push(Value::Bool(Equal(Left, Right) != (Instruction == Op::NotEqual)));
                break;
            }
            Push(Value::Error("invalid operands"), DebugErrorOrigin::Operation);
            break;
        }
        case Op::ToByte: {
            auto Input = Pop();
            if (!Input.IsNumeric()) {
                Push(Value::Error("byte requires a numeric value"), DebugErrorOrigin::Operation);
            } else {
                try { Push(Value::Byte(Input.AsNumber())); }
                catch (const std::invalid_argument& Failure) {
                    Push(Value::Error(Failure.what()), DebugErrorOrigin::Operation);
                }
            }
            break;
        }
        case Op::Negate: {
            auto Input = Pop();
            if (Input.IsNumeric()) PushPrimitive(Value::Number(-Input.AsNumber()));
            else Push(Value::Error("invalid operand"), DebugErrorOrigin::Operation);
            break;
        }
        case Op::Try:
            Current.Pc += 4;
            break;
        case Op::MakeError: {
            auto Message = Pop();
            if (Message.GetType() != ValueType::String) Push(Value::Error("Error expects a string"));
            else PushPrimitive(Value::FromObject(std::make_shared<ErrorObject>(Message.AsString())));
            break;
        }
        case Op::Throw: {
            auto Error = Pop();
            if (Error.GetType() != ValueType::Object || Error.GetObjectType() != ObjectType::Error)
                Error = Value::Error("throw requires Error");
            Error.Raised = true;
            Raise(std::move(Error), DebugErrorOrigin::Operation);
            break;
        }
        case Op::Jump: case Op::JumpIf: {
            auto Bits = ReadU32(Code, Current.Pc);
            bool Take = Instruction == Op::Jump || Pop().IsTruthy();
            if (Take) Current.Pc = static_cast<std::size_t>(static_cast<std::int64_t>(Current.Pc) +
                                                           std::bit_cast<std::int32_t>(Bits));
            break;
        }
        case Op::CallField: case Op::Call: {
            std::size_t Count = std::uint16_t(Code[Current.Pc]) |
                                  (std::uint16_t(Code[Current.Pc + 1]) << 8);
            Current.Pc += 2;
            bool HasPlaceholder = false;
            if (Instruction == Op::CallField) {
                if (Current.Stack.size() < Count + 2) throw std::runtime_error("VM stack underflow");
                HasPlaceholder = Current.Stack[Current.Stack.size() - Count - 2].GetType() == ValueType::Null;
                if (!HasPlaceholder) ++Count; // The receiver is already argument zero.
            }
            if (Current.Stack.size() > Count && Frames.size() < 1024) {
                const auto& Target = Current.Stack[Current.Stack.size() - Count - 1];
                auto* Function = Target.GetType() == ValueType::Object ?
                    FunctionObject::FromObject(Target.AsObject()) : nullptr;
                if (Function) {
                    const auto& CalleeOwner = Function->GetOwner();
                    ModuleInstance* CalleeInstance = nullptr;
                    if (CalleeOwner == FrameOwner) CalleeInstance = FrameInstance;
                    else if (CalleeOwner != Program) {
                        auto Found = ModuleByProgram.find(CalleeOwner.get());
                        if (Found == ModuleByProgram.end())
                            throw std::invalid_argument("function belongs to another VM module");
                        CalleeInstance = Found->second.get();
                    }
                    auto Owner = std::static_pointer_cast<FunctionObject>(Target.AsNativeObject());
                    auto& Callee = Frames.Enter();
                    // Enter may relocate Current. Reacquire the caller before moving arguments.
                    auto& Caller = Frames[Frames.size() - 2];
                    InitializeFrameFromStack(Callee, std::move(Owner), Caller.Stack, Count);
                    if (HasPlaceholder) Caller.Stack.pop_back();
                    Callee.Instance = CalleeInstance;
                    break;
                }
            }
            CallArguments.resize(Count);
            for (std::size_t I = Count; I > 0; --I) CallArguments[I - 1] = Pop();
            Value Target = Pop();
            if (HasPlaceholder) Current.Stack.pop_back();
            DispatchCall(DispatchCall, std::move(Target), std::move(CallArguments), 0);
            CallArguments.clear();
            break;
        }
        case Op::FfiBind:
#ifdef FEATHER_ENABLE_FFI
            Push(Foreign::Bind(*this, FrameConstants[ReadU32(Code, Current.Pc)].AsString()));
            break;
#else
            throw std::runtime_error("FFI is disabled in this build");
#endif
        case Op::MakeCallback: {
#ifdef FEATHER_ENABLE_FFI
            const auto& Expected = FrameConstants[ReadU32(Code, Current.Pc)].AsString();
            Push(Foreign::CallbackAddress(*this, Pop(), Expected));
            break;
#else
            throw std::runtime_error("FFI is disabled");
#endif
        }
        case Op::CheckType: {
            const auto& Expected = FrameConstants[ReadU32(Code, Current.Pc)].AsString();
            if (!FrameOwner->Accepts(Expected, Current.Stack.back())) {
                Pop();
                Raise(Value::Error("expected " + Expected), DebugErrorOrigin::Operation);
            }
            break;
        }
        case Op::Return: {
            auto Result = Pop();
#ifdef FEATHER_TYPE_CONTRACTS
            const auto& Type = Current.Function->GetBody().ReturnType;
            if (!FrameOwner->Accepts(Type, Result))
                Raise(Value::Error("expected return type " + Type), DebugErrorOrigin::Operation);
#endif
            bool Setter = Current.IndexSetter;
            Frames.Leave();
            if (Setter) {
                auto& Stack = Frames.back().Stack;
                Result = std::move(Stack.back());
                Stack.pop_back();
            }
            if (Frames.empty()) {
                if (ActiveRuns == 1) {
                    FaultLocation.reset(); FaultException = {}; FaultObject = nullptr;
                    NotifyDebugExecutionFinished(false);
                }
                return Result;
            }
            auto& Caller = Frames.back();
            const auto& Bytes = Caller.Function->GetBody().Code;
            if (!DebugController && Caller.Pc < Bytes.size()) {
                const auto Resume = static_cast<Op>(Bytes[Caller.Pc]);
                if (Resume == Op::Pop && InstructionsRemaining) {
                    --InstructionsRemaining;
                    ++Caller.Pc;
                    break;
                }
                if (Resume == Op::StoreLocal || Resume == ReturnDestination) {
                    ++Caller.Pc;
                    const auto Slot = ReadU32(Bytes, Caller.Pc);
                    if (Resume == ReturnDestination) ++Caller.Pc; // Pop after SetLocal
                    Caller.Locals[Slot] = std::move(Result);
                    break;
                }
            }
            Caller.Stack.push_back(std::move(Result));
            break;
        }
        case Op::NewInstance: {
            auto Id = ReadU32(Code, Current.Pc);
            const auto& Owner = Current.Function->GetOwner();
            Push(Value::FromScript(CreateInstance(Owner, Id)));
            break;
        }
        case Op::ForeignFunction: {
            auto Ref = ReadU32(Code, Current.Pc);
            const auto& Type = FrameOwner->Classes[Ref >> 16];
            auto It = FrameOwner->LinkedTypes.find(Type.Name);
            auto Owner = It == FrameOwner->LinkedTypes.end() ? nullptr : It->second.first.lock();
            auto Module = Owner ? ModuleByProgram.find(Owner.get()) : ModuleByProgram.end();
            auto Id = Ref & 0xffff;
            if (Module == ModuleByProgram.end() || Id >= Module->second->ConstantValues.size() ||
                Owner->Constants[Id].Type != Constant::Kind::Function)
                Push(Value::Error("unresolved imported method"));
            else Push(Module->second->ConstantValues[Id]);
            break;
        }
        case Op::ClassValue: {
            auto Id = ReadU32(Code, Current.Pc);
            auto& Type = *BuiltinVmModule.AsNativeObject()->GetNativeObjectType();
            Push(Value::FromObject(std::make_shared<ScriptClassValue>(Type, Current.Function->GetOwner(), Id, FrameConstants)));
            break;
        }
        case Op::MethodRef:
            Push(Value::FromObject(std::make_shared<MethodReference>(FrameConstants[ReadU32(Code, Current.Pc)])));
            break;
        case Op::ResolveMethod: {
            const auto& Name = FrameConstants[ReadU32(Code, Current.Pc)].AsString();
            auto Receiver = Pop();
            Value Target;
            if (Receiver.IsScriptObject()) {
                if (auto* Method = FindSiteMethod(Current, InstructionStart, *Receiver.AsScriptObject(), Name)) Target = *Method;
            } else if (Receiver.GetType() == ValueType::Object) {
                if (auto* Type = Receiver.AsNativeObject()->GetInstanceClass()) Target = Type->FindMethod(Name);
            }
            if (Target.GetType() == ValueType::Null) Target = Value::Error("invalid method receiver");
            Push(std::move(Target)); Push(std::move(Receiver));
            break;
        }
        case Op::NewObject:
            PushPrimitive(Value::FromScript(CreateScriptObject()));
            break;
        case Op::GetMember: case Op::GetField: case Op::GetCallField: case Op::PrepareCallField: {
            auto Key = Instruction == Op::GetMember ? Pop() : FrameConstants[ReadU32(Code, Current.Pc)];
            auto Target = Pop();
            // A direct call keeps [function, receiver] on the traced operand stack.
            // For callable fields (including meta:index results), keep [null, callable].
            const bool Direct = Instruction == Op::PrepareCallField;
            if (Direct) PushPrimitive(Value{});
            auto PushMethod = [&](Value Method) {
                if (Direct) {
                    Current.Stack.back() = std::move(Method);
                    Push(std::move(Target));
                } else {
                    auto& Type = *BuiltinVmModule.AsNativeObject()->GetNativeObjectType();
                    Push(Value::FromObject(std::make_shared<BoundFunction>(Type, std::move(Method), Target, Value{})));
                }
            };
            if (Target.GetType() != ValueType::Object) {
                Push(Value::Error("value has no members"), DebugErrorOrigin::Operation); break;
            }
            if (Target.IsScriptObject()) {
                auto* Script = Target.AsScriptObject();
                if (auto* Owner = Script->GetClassModule()) {
                    if (Key.GetType() == ValueType::String) {
                        const auto& Name = Key.AsString();
                        const auto& Layout = Owner->Classes[Script->GetClassIndex()];
                        if (auto* Method = Direct ? FindSiteMethod(Current, InstructionStart, *Script, Name)
                                                  : FindScriptMethod(*Script, Name)) {
                            if ((Direct || Instruction == Op::GetCallField) && !Name.starts_with("meta:"))
                                PushMethod(*Method);
                            else Push(Value::Error("method requires a method call"), DebugErrorOrigin::Operation);
                            break;
                        }
                        if (Layout.StaticMethods.contains(Name)) {
                            Push(Value::Error("method requires a method call"), DebugErrorOrigin::Operation);
                            break;
                        }
                        if (auto Field = Script->GetRaw(Key)) { Push(*Field, DebugErrorOrigin::Operation); break; }
                    }
                    if (auto* Fn = FindScriptMethod(*Script, "meta:index"))
                        DispatchCall(DispatchCall, *Fn, {Target, Key}, 0);
                    else Push(Value::Error("member does not exist"), DebugErrorOrigin::Operation);
                    break;
                }
                if ((Key.GetType() != ValueType::String && !Key.IsNumeric()) ||
                    (Key.GetType() == ValueType::Number && std::isnan(Key.AsNumber()))) {
                    Push(Value::Error("invalid ScriptObject key"), DebugErrorOrigin::Operation); break;
                }
                auto Found = Script->GetRaw(Key);
                if (Found) { Push(*Found, DebugErrorOrigin::Operation); break; }
                if (Script->IsArray()) {
                    Push(Value::Error("invalid array index or member"), DebugErrorOrigin::Operation);
                    break;
                }
                Push(Value::Error("member does not exist"), DebugErrorOrigin::Operation);
            } else if ((Direct || Instruction == Op::GetCallField) && Target.AsNativeObject()->GetInstanceClass() &&
                       Target.AsNativeObject()->GetInstanceClass()->HasMethod(Key.AsString())) {
                PushMethod(Target.AsNativeObject()->GetInstanceClass()->FindMethod(Key.AsString()));
            } else {
                Push(Target.AsNativeObject()->GetMember(Key), DebugErrorOrigin::Operation);
            }
            break;
        }
        default:
            if (Instruction == ReadLocalIndex || Instruction == PrepareLocalIndex) {
                if (auto* Receiver = TryLocalIndex(Current, FrameConstants)) Push(*Receiver);
                break;
            }
            if (Instruction == ReadLocalCallField) {
                const auto& Receiver = Current.Locals[ReadU32(Code, Current.Pc)];
                if (!TryLoadLocalField<true>(Current, ReadLocalField, Receiver, FrameConstants, FaultPc)) Push(Receiver);
                break;
            }
            if (Instruction == ReadLocalField || Instruction == PrepareLocalField || Instruction == UpdateLocalField) {
                const auto& Receiver = Current.Locals[ReadU32(Code, Current.Pc)];
                if (!TryLoadLocalField(Current, Instruction, Receiver, FrameConstants, FaultPc))
                    Push(Receiver); // Replay GetLocal; the next instruction retains its original PC.
                break;
            }
            if (Instruction != StoreLocalMember) throw std::logic_error("invalid opcode");
            if (TryStoreLocalMember(Current)) break;
            [[fallthrough]];
        case Op::SetMember: {
            auto Input = Pop(); auto Key = Pop(); auto Target = Pop();
            if (Target.GetType() != ValueType::Object) {
                Push(Value::Error("value has no members"), DebugErrorOrigin::Operation); break;
            }
            if (Target.IsScriptObject()) {
                auto* Script = Target.AsScriptObject();
                auto Result = Script->SetRaw(Key, Input);
                if (Result.IsError() && Script->GetClassModule()) {
                    if (auto* Fn = FindScriptMethod(*Script, "meta:index_set")) {
                        const auto& Layout = Script->GetClassModule()->Classes[Script->GetClassIndex()];
                        bool Known = Key.GetType() == ValueType::String &&
                            (Script->GetRaw(Key).has_value() || Layout.Methods.contains(Key.AsString()) ||
                             Layout.StaticMethods.contains(Key.AsString()));
                        if (!Known) {
                            Current.Stack.push_back(Input);
                            PushFrame(std::static_pointer_cast<FunctionObject>(Fn->AsNativeObject()), {Target, Key, Input});
                            Frames.back().IndexSetter = true;
                            break;
                        }
                    }
                }
                Push(std::move(Result), DebugErrorOrigin::Operation);
            } else {
                Push(Target.AsNativeObject()->SetMember(Key, Input), DebugErrorOrigin::Operation);
            }
            break;
        }
        }
    }
    throw std::logic_error("VM ended without Return");
        } catch (ScriptFault& Fault) {
            CallArguments.clear();
            bool Handled = false;
            while (!Frames.empty()) {
                auto& Frame = Frames.back();
                const auto* Fn = dynamic_cast<const OptimizedFunction*>(Frame.Function.get());
                if (Fn) {
                    const auto& Regions = Fn->Plan.Handlers;
                    auto Handler = std::find_if(Regions.rbegin(), Regions.rend(), [&](const auto& Range) {
                        return Frame.Pc > Range.first && Frame.Pc <= Range.second;
                    });
                    if (Handler != Regions.rend()) {
                        Frame.Stack.clear();
                        Fault.Error.Raised = false;
                        Frame.Stack.push_back(std::move(Fault.Error));
                        Frame.Pc = Handler->second;
                        Handled = true;
                        break;
                    }
                }
                Frames.Leave();
            }
            if (!Handled) {
                if (OuterRun) NotifyDebugExecutionFinished(true);
                return std::move(Fault.Error);
            }
        }
    }
    } catch (const std::exception& Fault) {
        auto Thrown = std::current_exception();
        if (FaultObject != &Fault || !FaultLocation) {
            FaultLocation = FaultBody ? LocationAt(*FaultBody, FaultPc) : std::nullopt;
            if (FaultLocation) FaultLocation->ModuleId = FaultModuleId;
        }
        FaultObject = &Fault;
        FaultException = std::move(Thrown);
        if (ActiveRuns == 1) NotifyDebugExecutionFinished(true);
        throw;
    } catch (...) {
        auto Thrown = std::current_exception();
        if (FaultException != Thrown || !FaultLocation) {
            FaultLocation = FaultBody ? LocationAt(*FaultBody, FaultPc) : std::nullopt;
            if (FaultLocation) FaultLocation->ModuleId = FaultModuleId;
        }
        FaultObject = nullptr;
        FaultException = std::move(Thrown);
        if (ActiveRuns == 1) NotifyDebugExecutionFinished(true);
        throw;
    }
}

void Vm::ReachDebugSafePoint(ExecutionState& Execution) {
    auto Controller = DebugController;
    try {
        VmDebugContext Context(this, &Execution);
        Controller->OnSafePoint(Context);
    } catch (...) {
        if (DebugController == Controller) DebugController.reset();
    }
}

void Vm::ReachDebugError(ExecutionState& Execution, const Value& Error,
                         DebugErrorOrigin Origin, std::size_t InstructionPc) {
    if (DebugCallbackSuppression != 0) return;
    auto Controller = DebugController;
    if (!Controller) return;
    try {
        VmDebugContext Context(this, &Execution, InstructionPc);
        Controller->OnError(Context, Error, Origin);
    } catch (...) {
        if (DebugController == Controller) DebugController.reset();
    }
}

void Vm::NotifyDebugExecutionFinished(bool Faulted) {
    if (DebugCallbackSuppression != 0) return;
    auto Controller = DebugController;
    if (!Controller) return;
    try { Controller->OnExecutionFinished(Faulted); }
    catch (...) {
        if (DebugController == Controller) DebugController.reset();
    }
}
} // namespace Feather
