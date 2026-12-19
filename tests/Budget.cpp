#include <Feather/Compiler.h>
#include "../src/Vm/Internal.h"
#include "../src/Vm/LocalReference.hpp"
#include <algorithm>
#include <cmath>

#include <iostream>
#include <limits>
#include <stdexcept>

using namespace Feather;

namespace
{

void Check(bool Good, const char* Message)
{
    if (!Good)
        throw std::runtime_error(Message);
}

template <typename Action> void BudgetExceeded(Action&& Run, const char* Message)
{
    try
    {
        Run();
    }
    catch (const std::runtime_error& Failure)
    {
        if (std::string_view(Failure.what()) == "VM instruction budget exceeded")
            return;
        throw;
    }
    throw std::runtime_error(Message);
}

class NestedCall final : public NativeObject
{
public:
    NestedCall(Vm& Machine, std::uint32_t Entry) : Machine(Machine), Entry(Entry)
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
            return Value::Error("no arguments expected");
        return Machine.Run(Entry);
    }

private:
    Vm& Machine;
    std::uint32_t Entry;
};

// These probes exercise the generic bytecode instructions across scalar tags and
// object layouts, including inputs a typed source-level entry would reject.
void AddProbe(CompiledProgram& Program, std::string Name, unsigned Params, unsigned Registers, Builder Code)
{
    auto F = std::make_shared<FunctionPrototype>();
    F->DebugName = Name;
    F->ParameterCount = F->LocalCount = Params;
    F->MaxRegisters = Registers;
    F->ParameterTypes.assign(Params, "dynamic");
    F->Defaults.resize(Params);
    F->ReturnType = "dynamic";
    F->Code = std::move(Code).Finish();
    for (unsigned Pc = 0; Pc < F->Code.size(); ++Pc)
        F->Locations.push_back({Pc, {Pc, 1, Pc + 1}});
    Program.Functions[Name] = Program.Program->AddFunction(F);
}

void CheckEqualityAndMoves()
{
    auto Program = Compile("def move(x: dynamic, y: dynamic): dynamic { x = y; return x; }");
    for (auto Name : {"same", "different", "inverted", "numeric", "isFalse", "present", "text", "indexed"})
    {
        const std::string_view Test = Name;
        Builder B;
        unsigned Left = 0, Right = 1, Params = 1;
        if (Test == "indexed")
        {
            B.ABC(Op::GetIndex, 4, 0, 1);
            B.ABC(Op::GetIndex, 5, 2, 3);
            Left = 4;
            Right = 5;
            Params = 4;
        }
        else if (Test == "numeric")
            B.ABx(Op::LoadConst, 1, Program.Program->AddNumber(7));
        else if (Test == "text")
            B.ABx(Op::LoadConst, 1, Program.Program->AddString("seven"));
        else if (Test == "present")
            B.ABC(Op::LoadNull, 1);
        else if (Test == "isFalse")
            B.ABC(Op::LoadBool, 1, 0);
        else
            Params = 2;
        bool Equal = Test == "same" || Test == "numeric" || Test == "isFalse";
        B.ABC(Equal ? Op::BranchEqual : Op::BranchNotEqual, Left, Right, 2);
        B.ABC(Op::LoadBool, 1, 0);
        B.ABC(Op::Return, 1);
        B.ABC(Op::LoadBool, 1, 1);
        B.ABC(Op::Return, 1);
        AddProbe(Program, Name, Params, Test == "indexed" ? 6 : 2, std::move(B));
    }
    Vm Exact(Program.Program);
    auto Run = [&](const char* Name, std::vector<Value> Args)
    {
        return Exact.Run(Program.Functions.at(Name), Args);
    };
    auto Object = Value::FromObject(std::make_shared<ErrorObject>("ordinary caught error"));
    auto Other = Value::FromObject(std::make_shared<ErrorObject>("ordinary caught error"));
    std::vector<Value> Values{Value{},
                              Value::Bool(false),
                              Value::Bool(true),
                              Value::Byte(7),
                              Value::Number(0),
                              Value::Number(7),
                              Value::String("seven"),
                              Object,
                              Other};
    for (const auto& A : Values)
    {
        Check(Run("move", {Value{}, A}).Equals(A), "local copy lost value or identity");
        Check(Run("numeric", {A}).AsBool() == A.Equals(Value::Number(7)), "constant equality");
        Check(Run("isFalse", {A}).AsBool() == A.Equals(Value::Bool(false)), "boolean literal equality");
        Check(Run("present", {A}).AsBool() != A.Equals(Value{}), "null literal inequality");
        Check(Run("text", {A}).AsBool() != A.Equals(Value::String("seven")), "constant inequality");
        for (const auto& B : Values)
        {
            Check(Run("same", {A, B}).AsBool() == A.Equals(B), "local equality");
            Check(Run("different", {A, B}).AsBool() != A.Equals(B), "local inequality");
            Check(Run("inverted", {A, B}).AsBool() != A.Equals(B), "inverted local equality");
        }
    }
    auto Error = Value::Error("operand");
    auto IsOperandError = [&](const Value& Result)
    {
        return Result.IsError() && Result.Equals(Error);
    };
    for (auto Name : {"different", "inverted", "same"})
    {
        Check(IsOperandError(Run(Name, {Error, Object})), "lost left operand error");
        Check(IsOperandError(Run(Name, {Object, Error})), "lost right operand error");
    }
    Check(IsOperandError(Run("move", {Value{}, Error})), "local copy swallowed error");
    Vm Indexed(Program.Program);
    auto* Items = Indexed.CreateArray();
    Items->AppendArray(Value{});
    Items->AppendArray(Value{});
    const auto Key = Value::Number(0), OtherKey = Value::Number(1);
    auto ItemsValue = Value::FromScript(Items);
    for (const auto& A : Values)
    {
        Items->SetRaw(Key, A);
        for (const auto& B : Values)
        {
            Items->SetRaw(OtherKey, B);
            Check(Indexed.Run(Program.Functions.at("indexed"), {ItemsValue, Key, ItemsValue, OtherKey}).AsBool() !=
                      A.Equals(B),
                  "indexed inverted equality missed its dispatch budget or result");
        }
    }
}

struct CountSteps final : VmDebugController
{
    unsigned Count = 0;

    void OnSafePoint(const VmDebugContext&) override
    {
        ++Count;
    }

    void OnError(const VmDebugContext&, const Value&, DebugErrorOrigin) override
    {
    }

    void OnExecutionFinished(bool) override
    {
    }
};

void CheckLocalFields()
{
    auto Program = Compile(R"(
        def bump(p: object): dynamic { p.x = (p.x as number) + 1; return p.x; }
        def rebind(p: object, q: object): dynamic { return p.x = (p = q).x; }
    )");
    auto Key = Value::String("x");
    auto Bump = Program.Functions.at("bump");
    Vm Machine(Program.Program);
    auto* Left = Machine.CreateScriptObject();
    auto* Right = Machine.CreateScriptObject();
    Left->SetRaw(Key, Value::Number(1));
    Right->SetRaw(Key, Value::Number(42));
    auto Result = Machine.Run(Program.Functions.at("rebind"), {Value::FromScript(Left), Value::FromScript(Right)});
    Check(Result.AsNumber() == 42 && Left->GetRaw(Key)->AsNumber() == 42,
          "assignment must retain its original receiver while evaluating the RHS");

    auto Debug = std::make_shared<CountSteps>();
    Machine.SetDebugController(Debug);
    Check(Machine.Run(Bump, {Value::FromScript(Left)}).AsNumber() == 43 && Debug->Count > 0,
          "debugger must observe every original instruction in a local field update");
}

void CheckLocalIndices()
{
    auto Program = Compile(R"(
        def update(a: Array, i: number): dynamic { a[i] = a[i-1]; return a[i]; }
        def grow(a: Array, i: byte) { return a[i] = a.Add(9); }
        def shrink(a: Array, i: number) { return a[i] = a.RemoveAt(i); }
        def rebind(a: Array, i: number) { return a[i] = (i = 1); }
        def previous(a: Array, i: number): dynamic { return a[i-1]; }
    )");
    auto OneConstant = Program.Program->AddNumber(1);
    for (auto Name : {"read", "load", "write", "plus", "minus", "concat", "store", "chain", "copy"})
    {
        const std::string_view Test = Name;
        Builder B;
        unsigned Params = 2;
        if (Test == "copy")
        {
            Params = 4;
            B.ABC(Op::GetIndex, 4, 2, 3);
            B.ABC(Op::SetIndex, 4, 0, 1);
        }
        else if (Test == "write" || Test == "store" || Test == "chain")
        {
            Params = 3;
            if (Test == "write")
                B.ABC(Op::AddConst, 1, 1, OneConstant);
            B.ABC(Op::SetIndex, 2, 0, 1);
            if (Test != "store")
                B.ABC(Op::Return, 2);
        }
        if (Test != "chain" && Test != "write")
        {
            B.ABC(Op::GetIndex, 4, 0, 1);
            if (Test == "plus" || Test == "minus")
                B.ABC(Test == "plus" ? Op::AddConst : Op::SubConst, 4, 4, OneConstant);
            if (Test == "concat")
            {
                B.ABx(Op::LoadConst, 5, Program.Program->AddString("1"));
                B.ABC(Op::Add, 4, 4, 5);
            }
            B.ABC(Op::Return, 4);
        }
        AddProbe(Program, Name, Params, 6, std::move(B));
    }
    Vm Machine(Program.Program);
    auto* Array = Machine.CreateArray();
    auto Run = [&](const char* Name, Value Index)
    {
        return Machine.Run(Program.Functions.at(Name), {Value::FromScript(Array), Index});
    };
    Check(Run("grow", Value::Byte(0)).AsBool() && Array->GetArrayElement(0).AsBool(),
          "store must allow a slot created by the RHS");
    Check(Run("shrink", Value::Number(0)).IsError() && Array->GetArrayLength() == 0,
          "store must check array bounds after the RHS");
    Array->AppendArray(Value{});
    Array->AppendArray(Value{});
    Check(Run("rebind", Value::Number(0)).AsNumber() == 1 && Array->GetArrayElement(0).AsNumber() == 1,
          "store lost its original index");
    auto Write = [&](ScriptObject* Target, Value Index, Value Input)
    {
        return Machine.Run(Program.Functions.at("write"), {Value::FromScript(Target), Index, Input});
    };
    Check(Write(Array, Value::Number(0), Value::Number(9)).AsNumber() == 9 &&
              Run("read", Value::Byte(1)).AsNumber() == 9,
          "offset store and byte index read");
    auto* Object = Machine.CreateScriptObject();
    Check(Write(Object, Value::Number(6), Value::Number(23)).AsNumber() == 23 &&
              Machine.Run(Program.Functions.at("read"), {Value::FromScript(Object), Value::Number(7)}).AsNumber() == 23,
          "non-array index operations must replay the generic path");
    const auto Zero = Value::Number(0), One = Value::Number(1);
    const auto Target = Value::FromScript(Array), Dictionary = Value::FromScript(Object);
    auto Call = [&](const char* Name, std::vector<Value> Args)
    {
        return Machine.Run(Program.Functions.at(Name), Args);
    };
    Check(Run("load", One).AsNumber() == 9 && Run("previous", One).AsNumber() == 1 &&
              Run("plus", One).AsNumber() == 10 && Run("minus", One).AsNumber() == 8,
          "array read consumers lost their index or arithmetic constant");
    auto* Source = Machine.CreateArray();
    Source->ReserveArray(16);
    Source->SetArrayLength(4, Value::String("copied"));
    Source->SetArrayLength(1);
    Check(Source->GetArrayLength() == 1 && Source->GetArrayElement(0).AsString() == "copied",
          "native array resize lost prefix");
    Check(Machine.Call(Source->GetRaw(Value::String("Slice")).value()).IsError() &&
              Machine.Call(Source->GetRaw(Value::String("Clear")).value(), {One}).IsError() &&
              Source->GetArrayLength() == 1,
          "bound array method accepted the wrong arity");
    bool Overflow = false;
    try
    {
        Source->ReserveArray(SIZE_MAX);
    }
    catch (const std::length_error&)
    {
        Overflow = true;
    }
    Check(Overflow && Source->GetArrayLength() == 1, "oversized array reserve");
    Check(Call("copy", {Target, Zero, Value::FromScript(Source), Zero}).AsString() == "copied" &&
              Array->GetArrayElement(0).AsString() == "copied",
          "copy between distinct arrays");
    Check(Call("store", {Dictionary, One, Value::Byte(31)}).AsByte() == 31 &&
              Call("copy", {Target, Zero, Dictionary, One}).AsByte() == 31 &&
              Call("copy", {Dictionary, Zero, Target, One}).AsNumber() == 9,
          "copy must replay dictionary reads and writes independently");
    Check(Run("plus", Zero).AsNumber() == 32, "byte element must promote on addition");
    Check(Call("chain", {Target, Zero, Value::String("x")}).AsString() == "x" &&
              Run("concat", Zero).AsString() == "x1" && Run("plus", Zero).IsError(),
          "chained assignment and string addition must preserve public semantics");
    const auto Raised = Value::Error("array element error");
    bool Rejected = false;
    try
    {
        Array->AppendArray(Raised);
    }
    catch (const std::invalid_argument&)
    {
        Rejected = true;
    }
    Check(Rejected && Array->GetArrayLength() == 2, "failed append changed the array");
    const auto Result = Call("store", {Target, One, Raised});
    Check(Result.IsError() && Result.AsObject() == Raised.AsObject() && Machine.GetErrorLocation(Result).has_value(),
          "array store swallowed a raised error");
    Check(Run("load", One).AsNumber() == 9, "failed array stores changed the destination");
    Call("store", {Target, Zero, One});
    for (auto Key : {Value::Number(-1), Value::Number(0.5), Value::Number(3),
                     Value::Number(std::numeric_limits<double>::infinity()),
                     Value::Number(std::numeric_limits<double>::quiet_NaN()), Value::Bool(false)})
    {
        for (auto Error :
             {Run("load", Key), Call("store", {Target, Key, One}), Call("copy", {Target, One, Target, Key})})
            Check(Error.IsError() && Machine.GetErrorLocation(Error).has_value(), "invalid index lost its origin");
    }
    auto Debug = std::make_shared<CountSteps>();
    Machine.SetDebugController(Debug);
    Check(Run("update", Value::Number(1)).AsNumber() == 1 && Debug->Count > 0,
          "debugger must observe every instruction of an array update");

    auto Root = Machine.AddToRoot(Target);
    Machine.CollectGarbage();
    auto* Child = Machine.CreateScriptObject();
    Child->SetRawString("id", Value::Number(42));
    Array->SetArrayLength(8, Value::FromScript(Child));
    const auto Before = Machine.GetGcStatistics();
    while (Machine.GetScriptObjectCount() < Before.NextCollectionObjectCount)
        Machine.CreateScriptObject();
    Run("load", Zero);
    Check(Machine.GetGcStatistics().MinorCollectionCount > Before.MinorCollectionCount &&
              Array->GetArrayElement(7).AsScriptObject()->GetRaw(Value::String("id"))->AsNumber() == 42,
          "array fill lost a young reference during minor GC");
}

void CheckFieldUpdates()
{
    auto Program = Compile(R"(
        class Particle { var x: number = 10; var vx: number = 2; }
        class Octet { var x: byte = byte(10); var vx: number = 2; }
        var particle = Particle(); var octet = Octet();
    )");
    for (auto [Name, Operation] : {std::pair{"add", Op::Add}, {"sub", Op::Sub}})
    {
        Builder B;
        auto X = Program.Program->AddString("x");
        B.ABC(Op::GetField, 1, 0, X);
        B.ABC(Op::GetField, 2, 0, Program.Program->AddString("vx"));
        B.ABC(Operation, 1, 1, 2);
        B.ABC(Op::SetField, 1, 0, X);
        B.ABC(Op::GetField, 1, 0, X);
        B.ABC(Op::Return, 1);
        AddProbe(Program, Name, 1, 3, std::move(B));
    }
    const auto Add = Program.Functions.at("add");
    const auto X = Value::String("x"), Vx = Value::String("vx");
    Vm Machine(Program.Program);
    Check(!Program.Initialize(Machine).IsError(), "field test initializer");
    const auto Target = Machine.GetGlobal("particle");
    for (int Pass = 0; Pass < 2; ++Pass)
    {
        Check(Machine.Run(Add, {Target}).AsNumber() == 12 &&
                  Machine.Run(Program.Functions.at("sub"), {Target}).AsNumber() == 10,
              "class field add/sub");
    }
    auto Octet = Machine.GetGlobal("octet");
    Check(Machine.Run(Add, {Octet}).IsError() && Octet.AsScriptObject()->GetRaw(X)->AsByte() == 10,
          "number assigned to byte field");
    auto* Object = Machine.CreateScriptObject();
    auto Run = [&]
    {
        return Machine.Run(Add, {Value::FromScript(Object)});
    };
    Object->SetRaw(Vx, Value::Number(2));
    Object->SetRaw(X, Value::Byte(3));
    Check(Run().GetType() == ValueType::Number && Run().AsNumber() == 7, "byte promotion");
    Object->SetRaw(Value::String("extra"), Value{});
    Check(Run().AsNumber() == 9, "shape transition");
    Object->SetRaw(X, Value::String("ab"));
    Object->SetRaw(Vx, Value::String("cd"));
    Check(Run().AsString() == "abcd", "string field concatenation");
    auto Error = Value::Error("source field");
    Object->SetRaw(Vx, Error);
    auto Raised = Run();
    Check(Raised.IsError() && Raised.Equals(Error) && Machine.GetErrorLocation(Raised).has_value() &&
              Object->GetRaw(X)->AsString() == "abcd",
          "raised field error or origin lost");
    for (unsigned I = 0; I < 80; ++I)
        Object->SetRaw(Value::Number(I), Value{});
    Object->SetRaw(X, Value::Number(5));
    Object->SetRaw(Vx, Value::Number(8));
    Check(Run().AsNumber() == 13, "dictionary-backed field update");
    for (auto Bad : {Value{}, Value::Bool(false)})
        Check(Machine.Run(Add, {Bad}).IsError(), "invalid field receiver");

    struct EditField final : VmDebugController
    {
        Value Target;
        bool Edited = false;

        void OnSafePoint(const VmDebugContext& Context) override
        {
            if (Edited)
                return;
            Edited = true;
            auto X = Value::String("x"), Extra = Value::String("extra");
            Context.SetProperty(Target, X, Value::Number(20));
            auto Reject = [&](const Value& Key, Value Input)
            {
                try
                {
                    Context.SetProperty(Target, Key, Input);
                }
                catch (const std::invalid_argument&)
                {
                    return;
                }
                throw std::runtime_error("debugger accepted invalid class field write");
            };
            for (auto Bad : {Value::Byte(20), Value{}, Value::String("bad")})
                Reject(X, Bad);
            Reject(Extra, Value::Number(1));
            Check(Target.AsScriptObject()->GetRaw(X)->AsNumber() == 20 && !Target.AsScriptObject()->GetRaw(Extra),
                  "debugger changed a field on rejection");
        }

        void OnError(const VmDebugContext&, const Value&, DebugErrorOrigin) override
        {
        }

        void OnExecutionFinished(bool) override
        {
        }
    };

    auto Debug = std::make_shared<EditField>();
    Debug->Target = Target;
    Machine.SetDebugController(Debug);
    Check(Machine.Run(Add, {Target}).AsNumber() == 22 && Debug->Edited, "debugger field edit");
}

void CheckFieldBranches()
{
    auto Program = Compile(R"(
        class Particle { var x: number = 0; }
        def make() { return Particle(); }
    )");
    for (auto Name : {"low", "high"})
    {
        const bool Low = std::string_view(Name) == "low";
        Builder B;
        B.ABC(Op::GetField, 1, 0, Program.Program->AddString("x"));
        B.ABx(Op::LoadConst, 2, Program.Program->AddNumber(Low ? 0 : 255));
        B.ABC(Op::Less, 1, Low ? 1 : 2, Low ? 2 : 1);
        B.ABC(Op::Return, 1);
        AddProbe(Program, Name, 1, 3, std::move(B));
    }
    const auto X = Value::String("x");
    Vm Machine(Program.Program);
    const auto Plain = Value::FromScript(Machine.CreateScriptObject());
    const auto Particle = Machine.Run(Program.Functions.at("make"));
    for (auto Name : {"low", "high"})
    {
        const auto Entry = Program.Functions.at(Name);
        const bool Low = std::string_view(Name) == "low";
        auto TestNumbers = [&](const Value& Receiver)
        {
            for (int XValue : {-1, 0, 255, 256})
            {
                Receiver.AsScriptObject()->SetRaw(X, Value::Number(XValue));
                Check(Machine.Run(Entry, {Receiver}).AsBool() == (Low ? XValue < 0 : XValue > 255),
                      "field branch used the wrong slot or comparison");
            }
        };
        TestNumbers(Plain);
        TestNumbers(Particle);
        auto Changed = Value::FromScript(Machine.CreateScriptObject());
        Changed.AsScriptObject()->SetRaw(Value::String("other"), Value::Number(99));
        TestNumbers(Changed);
        for (auto Bad : {Value::String("256"), Value{}})
        {
            Changed.AsScriptObject()->SetRaw(X, Bad);
            auto Error = Machine.Run(Entry, {Changed});
            Check(Error.IsError() && Machine.GetErrorLocation(Error).has_value(), "invalid field comparison");
        }
        auto Raised = Value::Error("field");
        Changed.AsScriptObject()->SetRaw(X, Raised);
        Check(Machine.Run(Entry, {Changed}).Equals(Raised), "raised field lost its identity");
        for (unsigned I = 0; I < 80; ++I)
            Changed.AsScriptObject()->SetRaw(Value::Number(I), Value{});
        TestNumbers(Changed);
        Plain.AsScriptObject()->SetRaw(X, Value::Number(Low ? -1 : 256));
        auto Debug = std::make_shared<CountSteps>();
        Machine.SetDebugController(Debug);
        Check(Machine.Run(Entry, {Plain}).AsBool() && Debug->Count > 0, "debugger skipped field branch PCs");
        Machine.SetDebugController({});
    }
}

class EchoArgument final : public NativeObject
{
public:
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
        return Arguments[0];
    }
};

void CheckIndexedCalls()
{
    auto Program = Compile(R"(
        def work(x: dynamic): dynamic { return x; }
        var target = work;
        def alternate(x: dynamic): dynamic { return 19; }
        def read(a: dynamic, i: number): dynamic { if (a is Array) { return target((a as Array)[i]); } return target((a as object)[i]); }
        def offset(a: Array,i: number): dynamic { return target(a[i-1]); }
        def fixed(a: Array): dynamic { return target(a[0]); }
        class Item {}
        def item() { return Item(); }
        def checked(a: Array): dynamic { return target(a[0] as Item); }
    )");
    const auto Entry = Program.Functions.at("read");
    auto Zero = Value::Number(0), Answer = Value::Number(42);
    Vm Machine(Program.Program);
    Check(!Program.Initialize(Machine).IsError(), "indexed call initializer");
    auto Array = Value::FromScript(Machine.CreateArray());
    Array.AsScriptObject()->AppendArray(Answer);
    auto Run = [&]
    {
        return Machine.Run(Entry, {Array, Zero});
    };
    Check(Run().Equals(Answer) && Machine.Run(Program.Functions.at("fixed"), {Array}).Equals(Answer) &&
              Machine.Run(Program.Functions.at("offset"), {Array, Value::Number(1)}).Equals(Answer),
          "indexed arguments");
    Machine.SetGlobal("target", Machine.GetGlobal("alternate"));
    Check(Run().AsNumber() == 19, "stale indexed callee after rebinding");
    Machine.SetGlobal("target", Value::FromObject(std::make_shared<EchoArgument>()));
    Check(Run().Equals(Answer), "native indexed call fallback");
    Machine.SetGlobal("target", Zero);
    Check(Run().IsError(), "non-callable indexed call");
    Program.Initialize(Machine);
    auto Object = Value::FromScript(Machine.CreateScriptObject());
    Object.AsScriptObject()->SetRaw(Zero, Answer);
    Check(Machine.Run(Entry, {Object, Zero}).Equals(Answer), "object index fallback");
    Check(Machine.Run(Program.Functions.at("checked"), {Array}).IsError(), "indexed call accepted a numeric element");
    auto LocalItem = Machine.Run(Program.Functions.at("item"));
    Array.AsScriptObject()->SetRaw(Zero, LocalItem);
    auto Checked = Program.Functions.at("checked");
    Check(Machine.Run(Checked, {Array}).Equals(LocalItem), "local class cast failed");
    Program.LoadInto(Machine, "other");
    Array.AsScriptObject()->SetRaw(Zero, Machine.RunModule("other", Program.Functions.at("item")));
    auto BadCast = Machine.Run(Checked, {Array});
    Check(BadCast.IsError() && Machine.GetErrorLocation(BadCast).has_value(),
          "warmed cast accepted another module's class");
    auto Oob = Machine.Run(Entry, {Array, Value::Number(1)});
    Check(Oob.IsError() && Machine.GetErrorLocation(Oob).has_value(), "out-of-bounds indexed argument");
    auto Raised = Value::Error("element");
    auto Previous = Run();
    Check(Array.AsScriptObject()->SetRaw(Zero, Raised).Equals(Raised) && Run().Equals(Previous),
          "failed host write changed indexed call argument");
    Array.AsScriptObject()->SetRaw(Zero, Answer);
    auto Debug = std::make_shared<CountSteps>();
    Machine.SetDebugController(Debug);
    Check(Run().Equals(Answer) && Debug->Count > 0, "debugger skipped indexed call PCs");
}

class FrameLifetimeProbe final : public NativeObject
{
public:
    explicit FrameLifetimeProbe(Vm& Machine) : Machine(Machine)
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

    Value Call(std::span<const Value>) override
    {
        Machine.SetGlobal("target", {});
        Check(Active.use_count() == 1, "active function has unexpected owners after unbinding");
        auto Result = Machine.Call(Machine.GetGlobal("answer"), {});
        Check(!Active.expired(), "function released across reentrant host call");
        // Native wrappers are swept by a major collection while this frame is still active.
        for (unsigned I = 0; I < 2048; ++I)
            Machine.ImportValue(Value::String(std::to_string(I)));
        return Result;
    }

    std::weak_ptr<NativeObject> Active;

private:
    Vm& Machine;
};

void CheckFrameLifetimes()
{
    auto Program = Compile("def answer() { return 42; } def work() { return probe(); } "
                           "var target = work; def run() { return target(); }",
                           {}, {{"probe", "()->number"}});
    Vm Machine(Program.Program);
    auto Probe = std::make_shared<FrameLifetimeProbe>(Machine);
    Machine.RegisterNativeFunction("probe", Probe);
    Check(!Program.Initialize(Machine).IsError(), "lifetime test initializer");

    auto Work = Machine.GetGlobal("work");
    auto Owner = FunctionObject::FromObject(Work.AsObject())->GetOwner();
    for (bool Borrowed : {true, false})
    {
        if (!Borrowed)
        {
            // Same module and prototype, but this function has no constant-table root.
            auto Temporary = std::make_shared<FunctionObject>(Owner, Program.Functions.at("work"), false);
            Work = Value::FromObject(std::move(Temporary));
            Machine.SetGlobal("target", Work);
        }
        Work.AsNativeObject()->SetGcVisibleMember("held", Value::FromScript(Machine.CreateScriptObject()));
        Probe->Active = Work.AsNativeObject();
        Work = {};
        const auto Before = Machine.GetGcStatistics().MajorCollectionCount;
        Check(Machine.Run(Program.Functions.at("run")).AsNumber() == 42, "nested host call result");
        auto Stats = Machine.GetGcStatistics();
        Check(Stats.MajorCollectionCount > Before && Stats.ScriptObjectCount == (Borrowed ? 1u : 2u),
              "GC lost a member reachable through the active function");
        Check(Probe->Active.expired() == !Borrowed, "frame retained a returned temporary function");
    }
}

void CheckRegisterLoops()
{
    auto Source = Compile(R"(
        def merge(v: Array,s: Array,a: number,b: number,middle: number,writeIndex: number,stop: number) {
            var start = writeIndex;
            while (writeIndex < stop) {
                var take = false;
                if (b == stop) { take = true; }
                else { if (a < middle) { take = (v[a] as number) < (v[b] as number); } }
                if (take) { s[writeIndex] = v[a]; a = a + 1; }
                else { s[writeIndex] = v[b]; b = b + 1; }
                writeIndex = writeIndex + 1;
            }
            return writeIndex;
        }
        def row(a: Array,b: Array,p: Array,c: Array,i: number,j: number,end: number) {
            var start = j;
            while (j < end) {
                var best = p[j-1] as number;
                if (((a[i] as bool) == (b[j] as bool)) == false) { best = best + 1; }
                var del = (p[j] as number) + 1;
                if (del < best) { best = del; }
                var ins = (c[j-1] as number) + 1;
                if (ins < best) { best = ins; }
                c[j] = best;
                j = j + 1;
            }
            return j;
        }
        def protected_loop(i: number,n: number): dynamic {
            try { while (i < n) { i = i + 1; } } catch (e) { return e; }
            return i;
        }
    )");
    auto Image = SerializeProgram(Source);
    for (bool Loaded : {false, true})
    {
        auto Program = Loaded ? DeserializeProgram(Image) : Source;
        Vm Machine(Program.Program);
        auto Array = [&](std::initializer_list<Value> Items)
        {
            auto V = Value::FromScript(Machine.CreateArray());
            for (const auto& Item : Items)
                V.AsScriptObject()->AppendArray(Item);
            return V;
        };
        auto N = Value::Number;
        auto V = Array({N(1), N(3), N(0), N(2)}), S = Array({{}, {}, {}, {}});
        auto Merge = Program.Functions.at("merge");
        Check(Machine.Run(Merge, {V, S, N(0), N(2), N(2), N(0), N(4)}).AsNumber() == 4, "merge loop");
        for (unsigned I = 0; I < 4; ++I)
            Check(S.AsScriptObject()->GetArrayElement(I).AsNumber() == I, "merge output");
        auto Flags = Array({Value::Bool(false), Value::Bool(true), Value::Bool(false)});
        auto P = Array({N(0), N(1), N(2)}), C = Array({N(1), {}, {}});
        Check(Machine.Run(Program.Functions.at("row"), {Flags, Flags, P, C, N(1), N(1), N(3)}).AsNumber() == 3 &&
                  C.AsScriptObject()->GetArrayElement(1).AsNumber() == 0 &&
                  C.AsScriptObject()->GetArrayElement(2).AsNumber() == 1,
              "edit row with aliased input sequences");
        auto Alias = Array({N(3), N(4), N(1), N(2)});
        Check(Machine.Run(Merge, {Alias, Alias, N(0), N(2), N(2), N(0), N(4)}).AsNumber() == 4 &&
                  Alias.AsScriptObject()->GetArrayElement(1).AsNumber() == 1 &&
                  Alias.AsScriptObject()->GetArrayElement(2).AsNumber() == 1,
              "aliased array copy");

        Check(Machine.Run(Program.Functions.at("protected_loop"), {N(0), N(4)}).AsNumber() == 4, "protected loop");
    }
}

struct Trace final : VmDebugController
{
    std::vector<std::size_t> Slots;

    void OnSafePoint(const VmDebugContext& C) override
    {
        Slots.push_back(C.GetFrame(0).Pc);
    }

    void OnError(const VmDebugContext&, const Value&, DebugErrorOrigin) override
    {
    }

    void OnExecutionFinished(bool) override
    {
    }
};

void CheckLoopInstructions()
{
    auto Source = Compile(R"(
        def count(i: number) { while (i < 3) { i = i + 1; } return i; }
        def skip(i: number) {
            var visits = 0;
            while (i < 5) { visits = visits + 1; if (i == 1) { i = 4; continue; } i = i + 1; }
            return visits;
        }
        def min(a: number,b: number) { if (b < a) { a = b; } return a; }
        def previous(a: object,i: byte): dynamic { return a[i-1]; }
    )");
    for (auto Name : {"count", "min"})
    {
        auto& F = Source.Program->Constants.at(Source.Functions.at(Name)).EditFunction();
        F.ParameterTypes.assign(F.ParameterCount, "dynamic");
        F.DeclaredType.reset();
        F.ProvenResult = false;
        F.ReturnType = "dynamic";
    }
    auto Image = DeserializeProgram(SerializeProgram(Source));
    const auto Count = Image.Functions.at("count");
    const auto& Code = Image.Program->Constants[Count].Function->Code;
    Check(Code.size() == 3 && Code[0].Code == Op::BranchLessConst && Code[1].Code == Op::IncrementBranchLessConst,
          "missing guard or counted latch");
    for (unsigned Limit : {4u, 5u})
    {
        Vm Machine(Image.Program, 100, Limit);
        auto Observer = std::make_shared<Trace>();
        Machine.SetDebugController(Observer);
        auto Run = [&]
        {
            return Machine.Run(Count, {Value::Byte(0)});
        };
        if (Limit == 4)
            BudgetExceeded(Run, "counted latch skipped a budget unit");
        else
        {
            Check(Run().AsNumber() == 3 && Observer->Slots == std::vector<std::size_t>{0, 1, 1, 1, 2},
                  "counted latch byte promotion or debugger trace");
        }
        Check(Machine.Run(Count, {Value::Byte(3)}).GetType() == ValueType::Byte,
              "zero-trip guard wrote to the counter");
    }
    Vm Machine(Image.Program);
    Check(Machine.Run(Image.Functions.at("skip"), {Value::Number(1)}).AsNumber() == 2,
          "continue incremented the counter");
    auto Min = Image.Functions.at("min");
    Check(Machine.Run(Min, {Value::Number(2), Value::Byte(1)}).GetType() == ValueType::Byte &&
              std::signbit(Machine.Run(Min, {Value::Number(-0.0), Value::Number(0)}).AsNumber()) &&
              std::isnan(Machine.Run(Min, {Value::Number(std::numeric_limits<double>::quiet_NaN()), Value::Number(0)})
                             .AsNumber()),
          "conditional minimum lost the selected tag, signed zero or unordered comparison");
    auto Object = Value::FromScript(Machine.CreateScriptObject());
    Object.AsScriptObject()->SetRaw(Value::Number(-1), Value::String("previous"));
    Check(Machine.Run(Image.Functions.at("previous"), {Object, Value::Byte(0)}).AsString() == "previous",
          "offset lookup lost its numeric key on the generic path");

    auto Temps = std::make_shared<FunctionPrototype>();
    Temps->ReturnType = "dynamic";
    Temps->ParameterCount = Temps->LocalCount = 2;
    Temps->ParameterTypes.assign(2, "dynamic");
    Temps->Defaults.resize(2);
    Temps->MaxRegisters = 4;
    Builder Branch;
    Branch.ABC(Op::Move, 2, 0);
    Branch.ABC(Op::Move, 3, 1);
    Branch.ABC(Op::BranchNotEqual, 2, 3, 1);
    Branch.ABC(Op::Return, 2);
    Branch.ABC(Op::Return, 3);
    Temps->Code = std::move(Branch).Finish();
    auto Entry = Image.Program->AddFunction(Temps);
    Vm Compared(Image.Program);
    auto Text = Value::String("held");
    auto Other = Value::FromObject(std::make_shared<ErrorObject>("ordinary object"));
    Check(Compared.Run(Entry, {Text, Text}).AsString() == "held" &&
              Compared.Run(Entry, {Text, Other}).AsObject() == Other.AsObject() &&
              Compared.Run(Entry, {Value::Bool(true), Value::Bool(false)}).GetType() == ValueType::Bool,
          "comparison changed a live operand");
}

void CheckExactBudget()
{
    auto P = std::make_shared<Module>();
    auto One = P->AddNumber(1);
    auto X = P->AddString("x");
    auto Callee = std::make_shared<FunctionPrototype>();
    Callee->ReturnType = "dynamic";
    Callee->ParameterCount = Callee->LocalCount = Callee->MaxRegisters = 1;
    Callee->ParameterTypes.assign(1, "dynamic");
    Callee->Defaults.resize(1);
    Builder F;
    F.ABC(Op::AddConst, 0, 0, One);
    F.ABC(Op::Return, 0);
    Callee->Code = std::move(F).Finish();
    auto Id = P->AddFunction(Callee);
    auto Caller = std::make_shared<FunctionPrototype>();
    Caller->ReturnType = "dynamic";
    Caller->ParameterCount = Caller->LocalCount = 1;
    Caller->ParameterTypes.assign(1, "dynamic");
    Caller->Defaults.resize(1);
    Caller->MaxRegisters = 5;
    Builder C;
    C.ABC(Op::GetField, 1, 0, X);
    C.ABC(Op::BranchLessConst, 1, One, 1, Instruction::Invert);
    C.ABC(Op::Return, 1);
    C.ABx(Op::LoadConst, 2, Id);
    C.ABC(Op::Move, 3, 1);
    C.ABC(Op::Call, 1, 2, 1);
    C.ABC(Op::SetField, 1, 0, X);
    C.ABx(Op::LoadConst, 2, Id);
    C.ABC(Op::Move, 3, 1);
    C.ABC(Op::Call, 0, 2, 1, Instruction::Discard);
    C.ABC(Op::Return, 1);
    Caller->Code = std::move(C).Finish();
    auto Main = P->AddFunction(Caller);
    const std::vector<std::size_t> Path{0, 1, 3, 4, 5, 0, 1, 6, 7, 8, 9, 0, 1, 10};
    for (auto Budget : {7u, 8u, 13u, 14u})
    {
        Vm Machine(P, 100, Budget);
        auto V = Value::FromScript(Machine.CreateScriptObject());
        auto Key = Value::String("x");
        for (int Pass = 0; Pass < 2; ++Pass)
        {
            V.AsScriptObject()->SetRaw(Key, Value::Number(1));
            auto Observer = std::make_shared<Trace>();
            if (Pass)
                Machine.SetDebugController(Observer);
            auto Run = [&]
            {
                return Machine.Run(Main, {V});
            };
            if (Budget < Path.size())
                BudgetExceeded(Run, "budget allowed extra dispatch");
            else
            {
                Check(Run().AsNumber() == 2, "exact call/branch budget");
                if (Pass)
                    Check(Observer->Slots == Path, "incorrect fetched slots");
            }
            Check(V.AsScriptObject()->GetRaw(Key)->AsNumber() == (Budget < 8 ? 1 : 2), "partial field store");
        }
    }
}

void CheckMethodAndIndexBudget()
{
    auto Source = Compile("class Counter { def next(x: number): number { return x + 1; } }");
    auto Main = std::make_shared<FunctionPrototype>();
    Main->ReturnType = "dynamic";
    Main->ParameterCount = Main->LocalCount = 1;
    Main->ParameterTypes.assign(1, "dynamic");
    Main->MaxRegisters = 7;
    Main->Defaults.resize(1);
    auto Zero = Source.Program->AddNumber(0);
    auto Next = Source.Program->AddString("next");
    Builder B;
    B.ABC(Op::NewObject, 1);
    B.ABx(Op::LoadConst, 2, Zero);
    B.ABC(Op::SetIndex, 2, 1, 2);
    B.ABC(Op::ResolveMethod, 4, 0, Next);
    B.ABC(Op::GetIndex, 6, 1, 2);
    B.ABC(Op::CallMethod, 3, 4, 1);
    B.ABC(Op::SetIndex, 3, 1, 2);
    B.ABC(Op::BranchLessConst, 3, Source.Program->AddNumber(2), static_cast<std::uint16_t>(-5));
    B.ABC(Op::Return, 3);
    Main->Code = std::move(B).Finish();
    auto Entry = Source.Program->AddFunction(Main);
    const std::vector<std::size_t> Path{0, 1, 2, 3, 4, 5, 0, 1, 6, 7, 3, 4, 5, 0, 1, 6, 7, 8};
    Builder New;
    New.ABx(Op::NewInstance, 0, 0);
    New.ABC(Op::Return, 0);
    auto Factory = std::make_shared<FunctionPrototype>();
    Factory->ReturnType = "Counter";
    Factory->MaxRegisters = 1;
    Factory->Code = std::move(New).Finish();
    auto Create = Source.Program->AddFunction(Factory);
    for (auto Budget : {Path.size() - 1, Path.size()})
    {
        Vm Machine(Source.Program, 100, Budget);
        auto Target = Machine.Run(Create);
        auto Observer = std::make_shared<Trace>();
        for (bool Debug : {false, true})
        {
            if (Debug)
                Machine.SetDebugController(Observer);
            auto Run = [&]
            {
                return Machine.Run(Entry, {Target});
            };
            if (Budget < Path.size())
                BudgetExceeded(Run, "method loop exceeded budget");
            else
            {
                Check(Run().AsNumber() == 2, "index update or method result failed");
                if (Debug)
                    Check(Observer->Slots == Path, "method/index trace");
            }
        }
    }
}

void CheckCallWindows()
{
    auto Source = Compile(R"(

        def combine(first: number, second: number, third: number) { return first * 100 + second * 10 + third; }
        def grow(depth: number, byref n: number): number {
            if (depth == 0) { n = 4; return 2; }
            return grow(depth - 1, byref n);
        }
        def outer(x: number): number {
            var total = combine(x, grow(150, byref x), x) as number;
            return total + (originalArg(0) as number);
        }
        def inspect(x: number) { return x + originalArg(0); }
    )",
                          {}, {{"originalArg", "(number)->number"}});

    struct Edit final : VmDebugController
    {
        void OnSafePoint(const VmDebugContext& C) override
        {
            if (C.GetFrame(0).Pc == 0)
                C.SetLocal(0, 0, Value::Number(20));
        }

        void OnError(const VmDebugContext&, const Value&, DebugErrorOrigin) override
        {
        }

        void OnExecutionFinished(bool) override
        {
        }
    };

    Vm Machine(Source.Program);
    Source.Initialize(Machine);
    Machine.SetGlobal("originalArg", Machine.GetVmModule().AsNativeObject()->GetMember(Value::String("GetArgument")));
    Check(Machine.Run(Source.Functions.at("outer"), {Value::Number(3)}).AsNumber() == 327,
          "nested argument growth lost an argument, byref, or original parameter");
    Machine.SetDebugController(std::make_shared<Edit>());
    Check(Machine.Run(Source.Functions.at("inspect"), {Value::Number(3)}).AsNumber() == 23,
          "debugger write lost borrowed original argument");
}

void CheckPreparedLookup()
{
    auto Source = Compile(R"(
        var calls = 0;
        var fail = false;
        def original(x: number) { return x + 10; }
        def changed(x: number) { return x + 20; }
        var selected = original;
        class Proxy {
            def meta:index(key: string): (number)->number {
                if (fail) { throw Error("lookup"); }
                return selected;
            }
        }
        def argument() { calls = calls + 1; selected = changed; return 2; }
        def apply(receiver: Proxy) { return (receiver["member"])(argument()); }
        def proxy() { return Proxy(); }
    )");
    for (const auto& P : {Source, DeserializeProgram(SerializeProgram(Source))})
    {
        Vm Machine(P.Program);
        P.Initialize(Machine);
        auto Receiver = Machine.Run(P.Functions.at("proxy"));
        auto Apply = [&]
        {
            return Machine.Run(P.Functions.at("apply"), {Receiver});
        };
        Check(Apply().AsNumber() == 12 && Apply().AsNumber() == 22, "method lookup ran after argument evaluation");
        Machine.SetGlobal("fail", Value::Bool(true));
        Check(Apply().IsError() && Machine.GetGlobal("calls").AsNumber() == 2,
              "argument ran after failed method lookup");
    }
}

void CheckPreparedArrayAdd()
{
    auto Source = Compile(R"(
        def echo(x: dynamic): dynamic { return x; }
        def field() { var o = object(); o.Add = echo; return o; }
    )");
    for (auto Name : {"append", "discard", "missing", "extra"})
    {
        const std::string_view Test = Name;
        const bool Passed = Test == "append" || Test == "discard";
        Builder B;
        B.ABC(Op::ResolveMethod, 2, 0, Source.Program->AddString("Add"));
        if (Passed)
            B.ABC(Op::Move, 4, 1);
        if (Test == "extra")
        {
            B.ABx(Op::LoadConst, 4, Source.Program->AddNumber(1));
            B.ABx(Op::LoadConst, 5, Source.Program->AddNumber(2));
        }
        B.ABC(Op::CallMethod, 1, 2, Passed ? 1 : Test == "extra" ? 2 : 0);
        if (Test == "discard")
            B.ABC(Op::ReturnNull, 0);
        else
            B.ABC(Op::Return, 1);
        AddProbe(Source, Name, Passed ? 2 : 1, 6, std::move(B));
    }
    Vm Machine(Source.Program);
    Source.Initialize(Machine);
    auto Array = Value::FromScript(Machine.CreateArray());
    auto Root = Machine.AddToRoot(Array);
    auto Item = Value::String("item");
    auto Append = Source.Functions.at("append");
    Check(Machine.Run(Append, {Array, Item}).AsBool() &&
              Machine.Run(Source.Functions.at("discard"), {Array, Array}).GetType() == ValueType::Null &&
              Array.AsScriptObject()->GetArrayElement(0).Equals(Item) &&
              Array.AsScriptObject()->GetArrayElement(1).Equals(Array),
          "prepared append result or stored value");
    for (auto Name : {"missing", "extra"})
    {
        auto Error = Machine.Run(Source.Functions.at(Name), {Array});
        Check(Error.IsError() && static_cast<ErrorObject*>(Error.AsObject())->GetMessage() ==
                                     "array method expects exactly one argument",
              "prepared append arity fallback");
    }
    auto Field = Machine.Run(Source.Functions.at("field"));
    Check(Machine.Run(Append, {Field, Item}).Equals(Item) && Array.AsScriptObject()->GetArrayLength() == 2,
          "prepared append intercepted a callable field");
}

void CheckProtectedCall()
{
    auto Source = Compile(R"(
        def empty() {} var fault = empty; var seen = 0;
        def nested(x: number) {
            try {
                try { fault(); }
                catch (inner) { seen = x; throw inner; }
            } catch (outer) { seen = seen + 1; throw outer; }
        }
    )");
    auto F = std::make_shared<FunctionPrototype>();
    F->ReturnType = "void";
    F->DebugName = "fault";
    F->LocalCount = 1;
    F->MaxRegisters = 2;
    Builder Code;
    Code.ABC(Op::LocalRef, 1, 0, Source.Program->AddType("dynamic"));
    Source.Program->DeclareBinding("escaped", BindingKind::Var, Source.Program->AddType("dynamic"));
    Code.ABx(Op::SetGlobal, 1, Source.Program->AddString("escaped"));
    Code.ABx(Op::LoadConst, 1, Source.Program->AddString("original"));
    Code.ABC(Op::MakeError, 1, 1);
    auto Site = Code.ABC(Op::Throw, 1);
    F->Code = std::move(Code).Finish();
    for (unsigned I = 0; I < F->Code.size(); ++I)
        F->Locations.push_back({I, {100 + I, 20 + I, 1}});
    auto Fault = Source.Program->AddFunction(F);
    auto Getter = std::make_shared<FunctionPrototype>();
    Getter->ReturnType = "Function";
    Builder Load;
    Load.ABx(Op::LoadConst, 0, Fault);
    Load.ABC(Op::Return, 0);
    Getter->MaxRegisters = 1;
    Getter->Code = std::move(Load).Finish();
    auto Get = Source.Program->AddFunction(Getter);
    auto Loaded = DeserializeProgram(SerializeProgram(Source));
    AttachSymbols(Loaded, SerializeSymbols(Source));
    for (const auto& P : {Source, Loaded})
    {
        Vm Machine(P.Program);
        P.Initialize(Machine);
        Machine.SetGlobal("fault", Machine.Run(Get));
        auto Error = Machine.Run(P.Functions.at("nested"), {Value::Number(41)});
        auto Origin = Machine.GetErrorLocation(Error);
        Check(Error.IsError() && Origin && Origin->ByteOffset == 100 + Site &&
                  Machine.GetGlobal("seen").AsNumber() == 42,
              "nested catch selection, source, or live caller local");
        auto Ref = Machine.GetGlobal("escaped");
        Check(Ref.GetType() == ValueType::Object && !LocalReference::Resolve(Ref), "unwound reference still resolves");
    }
}

void CheckGlobalAndTailCalls()
{
    for (auto Source : {"def f() {} f = f;", "def f() {} f += 1;"})
    {
        try
        {
            Compile(Source);
        }
        catch (const std::exception& E)
        {
            if (std::string_view(E.what()).find("top-level def") != std::string_view::npos)
                continue;
            throw;
        }
        throw std::runtime_error("accepted assignment to def");
    }
    auto Source = Compile(R"(
        def first(x = 0) { return 1; }
        def second(x = 0) { return 2; }
        var target = first;
        def fixedMarker() { return 1; }
        var marker = fixedMarker;
        def replacement() { return 2; }
        def swap() { target = second; marker = replacement; return 0; }
        def apply() { return target(swap()); }
        def direct() { return fixedMarker(); }
        def shadow() { var fixedMarker = replacement; return fixedMarker(); }
        def invokeValue(fn: ()->number) { return fn(); }
        def mutableCall() { return marker(); }
        def fail(): number { throw Error("caught"); }
        def protect() { try { return fail(); } catch (e) { return 7; } }
        def read(byref x: number): number { return x; }
        def reference(): number { var x = 9; return read(byref x); }
        def recurse(n: number): number {
            if (n < 1) { return 42; }
            return recurse(n - 1);
        }
    )");
    for (const auto& P : {Source, DeserializeProgram(SerializeProgram(Source))})
    {
        auto Body = [&](const char* Name) -> const auto&
        {
            return P.Program->Constants[P.Functions.at(Name)].Function->Code;
        };
        Check(std::ranges::any_of(Body("direct"), [](const auto& I)
                                  { return I.Code == Op::CallDirect && (I.Flags & Instruction::Tail); }),
              "missing direct tail call");
        Check(std::ranges::none_of(
                  Body("protect"), [](const auto& I)
                  { return (I.Code == Op::CallDirect || I.Code == Op::CallGlobal) && (I.Flags & Instruction::Tail); }),
              "tail reuse in try");
        Vm Machine(P.Program);
        P.Initialize(Machine);
        auto Run = [&](const char* Name)
        {
            return Machine.Run(P.Functions.at(Name));
        };
        auto Fixed = Machine.GetGlobal("fixedMarker");
        try
        {
            Machine.SetGlobal("fixedMarker", {});
            throw std::runtime_error("overwrote def");
        }
        catch (const std::invalid_argument&)
        {
        }
        try
        {
            Machine.RegisterNativeFunction("fixedMarker", std::make_shared<EchoArgument>());
            throw std::runtime_error("registered native over def");
        }
        catch (const std::invalid_argument&)
        {
        }
        P.LoadInto(Machine, "bound");
        try
        {
            Machine.SetModuleGlobal("bound", "fixedMarker", {});
            throw std::runtime_error("overwrote module def");
        }
        catch (const std::invalid_argument&)
        {
        }

        struct DebugWrite final : VmDebugController
        {
            void OnError(const VmDebugContext&, const Value&, DebugErrorOrigin) override
            {
            }

            void OnExecutionFinished(bool) override
            {
            }

            bool Rejected = false;

            void OnSafePoint(const VmDebugContext& Context) override
            {
                try
                {
                    Context.SetGlobal(0, "fixedMarker", {});
                }
                catch (const std::invalid_argument&)
                {
                    Rejected = true;
                }
            }
        };

        auto Probe = std::make_shared<DebugWrite>();
        Machine.SetDebugController(Probe);
        Check(Run("direct").AsNumber() == 1 && Probe->Rejected, "debugger overwrote def");
        Machine.SetDebugController({});
        Check(Run("shadow").AsNumber() == 2 && Machine.Run(P.Functions.at("invokeValue"), {Fixed}).AsNumber() == 1,
              "function binding as value");
        P.Initialize(Machine);
        Check(Fixed.Equals(Machine.GetGlobal("fixedMarker")), "initializer changed def identity");
        auto Original = Machine.GetGlobal("marker");
        Check(Run("direct").AsNumber() == 1 && Run("apply").AsNumber() == 1 && Run("mutableCall").AsNumber() == 2 &&
                  Run("direct").AsNumber() == 1,
              "global call lost its captured or rebound target");
        Machine.SetGlobal("marker", Original);
        Check(Run("mutableCall").AsNumber() == 1, "global call cached the host's previous binding");
        Check(Run("reference").AsNumber() == 9, "tail call invalidated a live reference");
        Check(Run("protect").AsNumber() == 7, "tail call bypassed an exception handler");
#ifndef FEATHER_TYPE_CONTRACTS
        Check(Machine.Run(P.Functions.at("recurse"), {Value::Number(12000)}).AsNumber() == 42,
              "tail recursion consumed call frames");
#endif
        struct Depth final : VmDebugController
        {
            std::size_t Maximum = 0;

            void OnSafePoint(const VmDebugContext& Context) override
            {
                Maximum = std::max(Maximum, Context.GetFrameCount());
            }

            void OnError(const VmDebugContext&, const Value&, DebugErrorOrigin) override
            {
            }

            void OnExecutionFinished(bool) override
            {
            }
        };

        auto Debug = std::make_shared<Depth>();
        Machine.SetDebugController(Debug);
        Check(Machine.Run(P.Functions.at("recurse"), {Value::Number(4)}).AsNumber() == 42 && Debug->Maximum == 5,
              "debugger lost tail frames");
    }
}

void CheckWindowClobbers()
{
    auto P = Compile("");
    Builder B;
    B.ABC(Op::Return, 0);
    auto Callee = std::make_shared<FunctionPrototype>();
    Callee->ReturnType = "dynamic";
    Callee->ParameterCount = Callee->LocalCount = Callee->MaxRegisters = 1;
    Callee->ParameterTypes.assign(1, "dynamic");
    Callee->Defaults.resize(1);
    Callee->Code = std::move(B).Finish();
    auto Target = P.Program->AddFunction(Callee);
    Builder C;
    C.ABx(Op::LoadConst, 1, Target);
    C.ABC(Op::LoadBool, 2, 1);
    C.ABC(Op::LoadBool, 3, 1);
    C.ABC(Op::Call, 0, 1, 1);
    C.AsBx(Op::JumpIfFalse, 0, 4);
    for (unsigned Slot = 1; Slot <= 3; ++Slot)
        C.AsBx(Op::JumpIfTrue, Slot, 4 - Slot);
    C.ABC(Op::Return, 0);
    C.ABC(Op::LoadBool, 0, 0);
    C.ABC(Op::Return, 0);
    auto F = std::make_shared<FunctionPrototype>();
    F->ReturnType = "bool";
    F->LocalCount = 1;
    F->MaxRegisters = 4;
    F->Code = std::move(C).Finish();
    auto Id = P.Program->AddFunction(F);

    // The caller cannot see r4 of either callee. The second callee can legally
    // read it before writing it and must see null even at the same stack depth.
    auto Writer = std::make_shared<FunctionPrototype>();
    Writer->ReturnType = "void";
    Writer->MaxRegisters = 5;
    Builder Write;
    Write.ABC(Op::NewObject, 4);
    Write.ABC(Op::ReturnNull, 0);
    Writer->Code = std::move(Write).Finish();
    auto Reader = std::make_shared<FunctionPrototype>();
    Reader->ReturnType = "null";
    Reader->MaxRegisters = 5;
    Builder Read;
    Read.ABC(Op::Return, 4);
    Reader->Code = std::move(Read).Finish();
    Builder Calls;
    Calls.ABx(Op::LoadConst, 0, P.Program->AddFunction(Writer));
    Calls.ABC(Op::Call, 0, 0, 0);
    Calls.ABx(Op::LoadConst, 0, P.Program->AddFunction(Reader));
    Calls.ABC(Op::Call, 0, 0, 0);
    Calls.ABC(Op::Return, 0);
    auto Reuse = std::make_shared<FunctionPrototype>();
    Reuse->ReturnType = "null";
    Reuse->MaxRegisters = 1;
    Reuse->Code = std::move(Calls).Finish();
    auto ReuseId = P.Program->AddFunction(Reuse);
    // Only one predecessor writes r63. Reusing the writer's window on the
    // other path must still produce null, even without an intervening GC.
    auto Conditional = std::make_shared<FunctionPrototype>();
    Conditional->ReturnType = "dynamic";
    Conditional->MaxRegisters = 64;
    Conditional->ParameterCount = Conditional->LocalCount = 1;
    Conditional->ParameterTypes.assign(1, "dynamic");
    Conditional->Defaults.resize(1);
    Builder Branch;
    Branch.AsBx(Op::JumpIfFalse, 0, 1);
    Branch.ABC(Op::Move, 63, 0);
    Branch.ABC(Op::Return, 63);
    Conditional->Code = std::move(Branch).Finish();
    auto ConditionalId = P.Program->AddFunction(Conditional);
    auto Join = std::make_shared<FunctionPrototype>();
    Join->ReturnType = "dynamic";
    Join->MaxRegisters = 2;
    Builder Repeat;
    for (bool Write : {true, false})
    {
        Repeat.ABx(Op::LoadConst, 0, ConditionalId);
        Repeat.ABC(Op::LoadBool, 1, Write);
        Repeat.ABC(Op::Call, 0, 0, 1);
    }
    Repeat.ABC(Op::Return, 0);
    Join->Code = std::move(Repeat).Finish();
    auto JoinId = P.Program->AddFunction(Join);
    Vm Machine(P.Program);
    Check(Machine.Run(Id).AsBool(), "returned window retained an argument, target, or suffix value");
    Check(Machine.Run(ReuseId).GetType() == ValueType::Null, "reused callee temporary was not null");
    Check(Machine.Run(JoinId).GetType() == ValueType::Null, "conditional write survived frame reuse");
}

void CheckWideRegisters()
{
    std::string Text = "def far(x: number,y: number) { if (x < y) {";
    for (unsigned I = 0; I < 32770; ++I)
        Text += "x=x+1;";
    Text += "} return x; }";
    auto Source = Compile(Text);
    auto FarId = Source.Functions.at("far");
    const auto& FarCode = Source.Program->Constants[FarId].Function->Code;
    Check(FarCode[0].Code == Op::BranchLess && FarCode[1].Code == Op::Jump && FarCode[1].sBx > INT16_MAX,
          "compiler truncated distant comparison edge");
    Builder C;
    auto One = Source.Program->AddNumber(1);
    C.ABx(Op::LoadConst, 255, One);
    C.ABC(Op::AddConst, 256, 255, One);
    C.ABC(Op::Add, 65535, 255, 256);
    C.ABC(Op::BranchLess, 255, 256, 1, Instruction::Invert);
    auto Far = C.AsBx(Op::Jump);
    for (unsigned I = 0; I < 32768; ++I)
        C.ABC(Op::LoadNull, 65535);
    C.PatchJump(Far, C.Offset());
    C.ABC(Op::Return, 65535);
    auto F = std::make_shared<FunctionPrototype>();
    F->ReturnType = "dynamic";
    F->MaxRegisters = 65536;
    F->Code = std::move(C).Finish();
    auto Id = Source.Program->AddFunction(F);
    for (const auto& Program : {Source, DeserializeProgram(SerializeProgram(Source))})
    {
        Vm Machine(Program.Program);
        for (bool Debug : {false, true})
        {
            if (Debug)
                Machine.SetDebugController(std::make_shared<Trace>());
            auto Unordered =
                Machine.Run(FarId, {Value::Number(7), Value::Number(std::numeric_limits<double>::quiet_NaN())});
            Check(Unordered.AsNumber() == 7, "inverted far comparison mishandled NaN");
            Check(Machine.Run(Id).AsNumber() == 3, "wide register or far target truncated");
        }
    }
}

} // namespace

int RunBudgetTests(int, char**)
{
    try
    {
        CheckExactBudget();
        CheckLoopInstructions();
        CheckMethodAndIndexBudget();
        CheckWideRegisters();
        CheckWindowClobbers();
        CheckGlobalAndTailCalls();
        CheckCallWindows();
        CheckRegisterLoops();
        CheckPreparedLookup();
        CheckPreparedArrayAdd();
        CheckProtectedCall();
        CheckEqualityAndMoves();
        CheckLocalFields();
        CheckLocalIndices();
        CheckFieldUpdates();
        CheckFieldBranches();
        CheckIndexedCalls();
        CheckFrameLifetimes();
        auto Loop = Compile("def spin() { while (true) { } } def answer() { return 42; }");
        Vm Limited(Loop.Program, std::numeric_limits<std::size_t>::max(), 40);
        Check(!Loop.Initialize(Limited).IsError(), "initializer should fit its budget");
        BudgetExceeded([&] { (void)Limited.Run(Loop.Functions.at("spin")); }, "infinite loop was not stopped");
        Check(Limited.Run(Loop.Functions.at("answer")).AsNumber() == 42,
              "next independent Run should receive a fresh budget");

        auto Nested = Compile("def tiny() { return 1; } "
                              "def outer() { return invoke() + invoke() + invoke(); }",
                              {}, {{"invoke", "()->number"}});
        Vm Reentrant(Nested.Program, std::numeric_limits<std::size_t>::max(), 12);
        Reentrant.RegisterNativeFunction("invoke",
                                         std::make_shared<NestedCall>(Reentrant, Nested.Functions.at("tiny")));
        Check(!Nested.Initialize(Reentrant).IsError(), "nested test initializer failed");
        BudgetExceeded([&] { (void)Reentrant.Run(Nested.Functions.at("outer")); }, "nested Run reset the outer budget");
        Check(Reentrant.Run(Nested.Functions.at("tiny")).AsNumber() == 1,
              "fresh execution after nested failure was rejected");

        bool ZeroRejected = false;
        try
        {
            Vm Invalid(Loop.Program, 100, 0);
        }
        catch (const std::invalid_argument&)
        {
            ZeroRejected = true;
        }
        Check(ZeroRejected, "zero instruction budget should be invalid");
        std::cout << "Budget tests passed\n";
        return 0;
    }
    catch (const std::exception& Failure)
    {
        std::cerr << "Budget tests failed: " << Failure.what() << '\n';
        return 1;
    }
}
