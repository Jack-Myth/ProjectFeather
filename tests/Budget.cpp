#include <Feather/Compiler.hpp>
#include "../src/Vm/Internal.hpp"
#include "../src/Vm/Optimize.hpp"
#include "../src/Vm/RegisterCode.hpp"
#include <algorithm>
#include <cmath>

#include <iostream>
#include <limits>
#include <stdexcept>

using namespace Feather;

namespace {

void Check(bool Good, const char* Message) {
    if (!Good) throw std::runtime_error(Message);
}

template <typename Action>
void BudgetExceeded(Action&& Run, const char* Message) {
    try { Run(); }
    catch (const std::runtime_error& Failure) {
        if (std::string_view(Failure.what()) == "VM instruction budget exceeded") return;
        throw;
    }
    throw std::runtime_error(Message);
}

class NestedCall final : public NativeObject {
public:
    NestedCall(Vm& Machine, std::uint32_t Entry) : Machine(Machine), Entry(Entry) {}
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    bool IsCallable() const override { return true; }
    Value Call(const std::vector<Value>& Arguments) override {
        if (!Arguments.empty()) return Value::Error("no arguments expected");
        return Machine.Run(Entry);
    }
private:
    Vm& Machine;
    std::uint32_t Entry;
};

void CheckCompareBranchBudget() {
    auto Branch = Compile("def choose(a,b) { if (a < b) { return 1; } return 2; }");
    const auto Entry = Branch.Functions.at("choose");
    const auto Original = SerializeProgram(Branch);
    const std::vector<Value> Taken{Value::Byte(0), Value::Number(1)};
    const std::vector<Value> NotTaken{Value::Number(1), Value::Number(0)};
    // The mixed numeric path dispatches two loads, one fused branch, Const and Return.
    Vm Four(Branch.Program, 100, 4), Five(Branch.Program, 100, 5);
    BudgetExceeded([&] { Four.Run(Entry, Taken); }, "mixed branch fit below its dispatch count");
    Check(Five.Run(Entry, Taken).AsNumber() == 1, "mixed branch exceeded its dispatch count");
    Vm Three(Branch.Program, 100, 3);
    Check(Three.Run(Entry, NotTaken).AsNumber() == 2, "numeric comparison block exceeded its budget");
    Check(SerializeProgram(Branch) == Original, "branch preparation modified the source program");
}

void CheckEqualityAndMoves() {
    auto Program = Compile(R"(
        def same(a,b) { if (a == b) { return true; } return false; }
        def different(a,b) { if (a != b) { return true; } return false; }
        def inverted(a,b) { if ((a == b) == false) { return true; } return false; }
        def numeric(a) { if (a == 7) { return true; } return false; }
        def isFalse(a) { if (a == false) { return true; } return false; }
        def present(a) { if (a != null) { return true; } return false; }
        def text(a) { if (a != "seven") { return true; } return false; }
        def move(x,y) { x = y; return x; }
        def indexed(a,i,b,j) { if ((a[i] == b[j]) == false) { return true; } return false; }
    )");
    // Each slot block dispatches once, followed by a result load and Return.
    Vm Exact(Program.Program, 100, 3), Short(Program.Program, 100, 2);
    auto Run = [&](const char* Name, std::vector<Value> Args) {
        return Exact.Run(Program.Functions.at(Name), Args);
    };
    auto Object = Value::FromObject(std::make_shared<ErrorObject>("ordinary caught error"));
    auto Other = Value::FromObject(std::make_shared<ErrorObject>("ordinary caught error"));
    std::vector<Value> Values{Value{}, Value::Bool(false), Value::Bool(true), Value::Byte(7),
                              Value::Number(0), Value::Number(7), Value::String("seven"), Object, Other};
    for (const auto& A : Values) {
        Check(Run("move", {Value{}, A}).Equals(A), "local copy lost value or identity");
        Check(Run("numeric", {A}).AsBool() == A.Equals(Value::Number(7)), "constant equality");
        Check(Run("isFalse", {A}).AsBool() == A.Equals(Value::Bool(false)), "boolean literal equality");
        Check(Run("present", {A}).AsBool() != A.Equals(Value{}), "null literal inequality");
        Check(Run("text", {A}).AsBool() != A.Equals(Value::String("seven")), "constant inequality");
        for (const auto& B : Values) {
            Check(Run("same", {A, B}).AsBool() == A.Equals(B), "local equality");
            Check(Run("different", {A, B}).AsBool() != A.Equals(B), "local inequality");
            Check(Run("inverted", {A, B}).AsBool() != A.Equals(B), "inverted local equality");
        }
    }
    auto Error = Value::Error("operand");
    auto IsOperandError = [&](const Value& Result) { return Result.IsError() && Result.Equals(Error); };
    for (auto Name : {"different", "inverted", "same"}) {
        Check(IsOperandError(Run(Name, {Error, Object})), "lost left operand error");
        Check(IsOperandError(Run(Name, {Object, Error})), "lost right operand error");
    }
    Check(IsOperandError(Run("move", {Value{}, Error})), "local copy swallowed error");
    BudgetExceeded([&] { Short.Run(Program.Functions.at("move"), {Value{}, Object}); },
                   "local copy lost a dispatch charge");

    // Two indexed loads, the inverted equality branch, a literal and Return.
    Vm Indexed(Program.Program, 100, 5);
    auto* Items = Indexed.CreateArray();
    Items->AppendArray(Value{});
    Items->AppendArray(Value{});
    const auto Key = Value::Number(0), OtherKey = Value::Number(1);
    auto ItemsValue = Value::FromScript(Items);
    for (const auto& A : Values) {
        Items->SetRaw(Key, A);
        for (const auto& B : Values) {
            Items->SetRaw(OtherKey, B);
            Check(Indexed.Run(Program.Functions.at("indexed"), {ItemsValue, Key, ItemsValue, OtherKey}).AsBool()
                      != A.Equals(B), "indexed inverted equality missed its dispatch budget or result");
        }
    }

    struct StepCounter final : VmDebugController {
        unsigned Steps = 0;
        void OnSafePoint(const VmDebugContext&) override { ++Steps; }
        void OnError(const VmDebugContext&, const Value&, DebugErrorOrigin) override {}
        void OnExecutionFinished(bool) override {}
    };
    Vm Debugged(Program.Program);
    auto Counter = std::make_shared<StepCounter>();
    Debugged.SetDebugController(Counter);
    Check(!Debugged.Run(Program.Functions.at("inverted"), {Object, Object}).AsBool() &&
          Counter->Steps == 9, "debugger skipped comparison, false literal, or branch instructions");
    Counter->Steps = 0;
    Check(Debugged.Run(Program.Functions.at("move"), {Value{}, Object}).Equals(Object) &&
          Counter->Steps == 4, "debugger skipped local copy instructions");
}

void CheckNumericAssignment() {
    auto Program = Compile("def adjust(x) { x = x * 2 + 1; return x; }");
    const auto Entry = Program.Functions.at("adjust");
    const auto Image = SerializeProgram(Program);
    const std::vector<Value> Args{Value::Number(7)};
    // One arithmetic block, GetLocal and Return.
    for (unsigned Limit = 1; Limit < 3; ++Limit) {
        Vm Limited(Program.Program, 100, Limit);
        BudgetExceeded([&] { Limited.Run(Entry, Args); }, "folded assignment lost an instruction charge");
    }
    Vm Exact(Program.Program, 100, 3), Fallback(Program.Program, 100, 7);
    Check(Exact.Run(Entry, Args).AsNumber() == 15, "folded assignment failed at exact budget");
    Check(Fallback.Run(Entry, {Value::Byte(7)}).GetType() == ValueType::Number, "byte promotion failed");
    Check(Fallback.Run(Entry, {Value::String("x")}).IsError(), "assignment lost its arithmetic error");
    Check(SerializeProgram(Program) == Image, "optimization changed the source bytecode");
}

void CheckEntryInsideAssignment() {
    auto Program = std::make_shared<Module>();
    auto Two = Program->AddNumber(2);
    auto Function = std::make_shared<FunctionPrototype>();
    Function->ParameterCount = Function->LocalCount = 3;
    Function->Defaults.resize(3);
    Builder Code;
    Code.EmitU32(Op::GetLocal, 2);
    auto First = Code.EmitJump(Op::JumpIf);
    Code.EmitU32(Op::GetLocal, 1);
    auto Interior = Code.EmitJump(Op::Jump);
    Code.PatchJump(First, Code.Offset());
    Code.EmitU32(Op::GetLocal, 0);
    Code.PatchJump(Interior, Code.Offset());
    Code.EmitU32(Op::MulConst, Two);
    Code.EmitU32(Op::SetLocal, 0);
    Code.Emit(Op::Pop);
    Code.EmitU32(Op::GetLocal, 0);
    Code.Emit(Op::Return);
    Function->Code = std::move(Code).Finish();
    auto Entry = Program->AddFunction(Function);
    Vm Machine(Program);
    for (bool UseFirst : {true, false}) {
        auto Result = Machine.Run(Entry, {Value::Number(3), Value::Number(5), Value::Bool(UseFirst)});
        Check(Result.AsNumber() == (UseFirst ? 6 : 10), "branch into assignment changed its operand");
    }
}

void CheckBinaryAssignment() {
    auto Program = Compile("def divide(x,y) { y = x / y; return y; }");
    const auto Entry = Program.Functions.at("divide");
    const std::vector<Value> Args{Value::Number(7), Value::Number(2)};
    Vm Short(Program.Program, 100, 2), Exact(Program.Program, 100, 3), Fallback(Program.Program, 100, 7);
    BudgetExceeded([&] { (void)Short.Run(Entry, Args); }, "binary assignment skipped a budget charge");
    Check(Exact.Run(Entry, Args).AsNumber() == 3.5, "binary assignment overwrote its right operand");
    Check(Fallback.Run(Entry, {Value::Number(7), Value::Byte(2)}).AsNumber() == 3.5,
          "binary assignment lost byte promotion");
    const auto Infinity = Exact.Run(Entry, {Value::Number(1), Value::Number(-0.0)}).AsNumber();
    Check(std::isinf(Infinity) && std::signbit(Infinity), "division by negative zero lost its sign");
    Check(std::isnan(Exact.Run(Entry, {Value::Number(0), Value::Number(0)}).AsNumber()),
          "zero divided by zero must be NaN");
}

void CheckSlotCall() {
    auto Program = Compile(R"(
        def difference(a,b) { return a-b; }
        def run(f,a,b) { a=f(b,a); return a; }
    )");
    // Obtain the function value without spending this deliberately tiny budget on module initialization.
    Builder LoadTarget;
    LoadTarget.EmitU32(Op::Const, Program.Functions.at("difference"));
    LoadTarget.Emit(Op::Return);
    auto Getter = std::make_shared<FunctionPrototype>();
    Getter->Code = std::move(LoadTarget).Finish();
    const auto GetTarget = Program.Program->AddFunction(Getter);
    auto CheckBudget = [&](std::size_t Limit, bool ExpectSuccess) {
        Vm Machine(Program.Program, 100, Limit);
        auto Target = Machine.Run(GetTarget);
        auto Run = [&] {
            return Machine.Run(Program.Functions.at("run"),
                               {Target, Value::Number(2), Value::Number(7)});
        };
        if (ExpectSuccess) Check(Run().AsNumber() == 5, "call-site argument order or return destination");
        else BudgetExceeded(Run, "slot call skipped an instruction charge");
    };
    // One slot call, four callee instructions, then GetLocal and Return.
    CheckBudget(6, false);
    CheckBudget(7, true);
}

struct CountSteps final : VmDebugController {
    int Count = 0;
    void OnSafePoint(const VmDebugContext&) override { ++Count; }
    void OnError(const VmDebugContext&, const Value&, DebugErrorOrigin) override {}
    void OnExecutionFinished(bool) override {}
};

void CheckLocalFields() {
    auto Program = Compile(R"(
        def bump(p) { p.x = p.x + 1; return p.x; }
        def rebind(p, q) { return p.x = (p = q).x; }
    )");
    auto Key = Value::String("x");
    auto Bump = Program.Functions.at("bump");
    // Prepare the assignment, read x, add, store/discard, read x, return.
    for (std::size_t Limit : {5u, 6u}) {
        Vm Machine(Program.Program, 100, Limit);
        auto* Object = Machine.CreateScriptObject();
        Object->SetRaw(Key, Value::Number(10));
        auto Run = [&] { return Machine.Run(Bump, {Value::FromScript(Object)}); };
        if (Limit == 5) BudgetExceeded(Run, "field update skipped a dispatch charge");
        else Check(Run().AsNumber() == 11, "field update exceeded its fused budget");
    }
    Vm Machine(Program.Program);
    auto* Left = Machine.CreateScriptObject();
    auto* Right = Machine.CreateScriptObject();
    Left->SetRaw(Key, Value::Number(1));
    Right->SetRaw(Key, Value::Number(42));
    auto Result = Machine.Run(Program.Functions.at("rebind"),
                              {Value::FromScript(Left), Value::FromScript(Right)});
    Check(Result.AsNumber() == 42 && Left->GetRaw(Key)->AsNumber() == 42,
          "assignment must retain its original receiver while evaluating the RHS");

    auto Debug = std::make_shared<CountSteps>();
    Machine.SetDebugController(Debug);
    Check(Machine.Run(Bump, {Value::FromScript(Left)}).AsNumber() == 43 && Debug->Count == 10,
          "debugger must observe every original instruction in a local field update");
}

void CheckLocalIndices() {
    auto Program = Compile(R"(
        def update(a,i) { a[i] = a[i-1]; return a[i]; }
        def read(a,i) { return a[i]; }
        def write(a,i,v) { return a[i+1] = v; }
        def grow(a,i) { return a[i] = a.Add(9); }
        def shrink(a,i) { return a[i] = a.RemoveAt(i); }
        def rebind(a,i) { return a[i] = (i = 1); }
        def load(a,i) { var x = a[i]; return x; }
        def previous(a,i) { var x = a[i-1]; return x; }
        def plus(a,i) { var x = a[i]+1; return x; }
        def minus(a,i) { var x = a[i]-1; return x; }
        def concat(a,i) { var x = a[i]+"1"; return x; }
        def store(a,i,v) { a[i] = v; return a[i]; }
        def chain(a,i,v) { var x = a[i] = v; return x; }
        def copy(a,i,b,j) { a[i] = b[j]; return a[i]; }
    )");
    const auto Update = Program.Functions.at("update");
    for (std::size_t Limit = 1; Limit <= 5; ++Limit) {
        Vm Machine(Program.Program, 100, Limit);
        auto* Array = Machine.CreateArray();
        Array->AppendArray(Value::Number(42));
        Array->AppendArray(Value{});
        auto Run = [&] { return Machine.Run(Update, {Value::FromScript(Array), Value::Number(1)}); };
        if (Limit < 5) BudgetExceeded(Run, "array update skipped a dispatch charge");
        else Check(Run().AsNumber() == 42, "array update exceeded its fused budget");
        Check((Array->GetArrayElements()[1].GetType() == ValueType::Null) == (Limit < 3),
              "array copy committed on the wrong instruction charge");
    }
    Vm Machine(Program.Program);
    auto* Array = Machine.CreateArray();
    auto Run = [&](const char* Name, Value Index) {
        return Machine.Run(Program.Functions.at(Name), {Value::FromScript(Array), Index});
    };
    Check(Run("grow", Value::Byte(0)).AsBool() && Array->GetArrayElements()[0].AsBool(),
          "store must allow a slot created by the RHS");
    Check(Run("shrink", Value::Number(0)).IsError() && Array->GetArrayLength() == 0,
          "store must check array bounds after the RHS");
    Array->AppendArray(Value{});
    Array->AppendArray(Value{});
    Check(Run("rebind", Value::Number(0)).AsNumber() == 1 &&
          Array->GetArrayElements()[0].AsNumber() == 1, "store lost its original index");
    auto Write = [&](ScriptObject* Target, Value Index, Value Input) {
        return Machine.Run(Program.Functions.at("write"), {Value::FromScript(Target), Index, Input});
    };
    Check(Write(Array, Value::Number(0), Value::Number(9)).AsNumber() == 9 &&
          Run("read", Value::Byte(1)).AsNumber() == 9, "offset store and byte index read");
    auto* Object = Machine.CreateScriptObject();
    Check(Write(Object, Value::Number(6), Value::Number(23)).AsNumber() == 23 &&
          Machine.Run(Program.Functions.at("read"), {Value::FromScript(Object), Value::Number(7)}).AsNumber() == 23,
          "non-array index operations must replay the generic path");
    const auto Zero = Value::Number(0), One = Value::Number(1);
    const auto Target = Value::FromScript(Array), Dictionary = Value::FromScript(Object);
    auto Call = [&](const char* Name, std::vector<Value> Args) {
        return Machine.Run(Program.Functions.at(Name), Args);
    };
    Check(Run("load", One).AsNumber() == 9 && Run("previous", One).AsNumber() == 1 &&
          Run("plus", One).AsNumber() == 10 && Run("minus", One).AsNumber() == 8,
          "array read consumers lost their index or arithmetic constant");
    auto* Source = Machine.CreateArray();
    Source->AppendArray(Value::String("copied"));
    Check(Call("copy", {Target, Zero, Value::FromScript(Source), Zero}).AsString() == "copied" &&
          Array->GetArrayElements()[0].AsString() == "copied", "copy between distinct arrays");
    Check(Call("store", {Dictionary, One, Value::Byte(31)}).AsByte() == 31 &&
          Call("copy", {Target, Zero, Dictionary, One}).AsByte() == 31 &&
          Call("copy", {Dictionary, Zero, Target, One}).AsNumber() == 9,
          "copy must replay dictionary reads and writes independently");
    Check(Run("plus", Zero).AsNumber() == 32, "byte element must promote on addition");
    Check(Call("chain", {Target, Zero, Value::String("x")}).AsString() == "x" &&
          Run("concat", Zero).AsString() == "x1" && Run("plus", Zero).IsError(),
          "chained assignment and string addition must preserve public semantics");
    const auto Raised = Value::Error("array element error");
    Array->AppendArray(Raised);
    const auto ErrorIndex = Value::Number(2);
    for (auto Result : {Run("load", ErrorIndex), Run("plus", ErrorIndex),
                        Call("copy", {Target, One, Target, ErrorIndex}),
                        Call("store", {Target, One, Raised})})
        Check(Result.IsError() && Result.AsObject() == Raised.AsObject() &&
              Machine.GetErrorLocation(Result).has_value(), "array consumer swallowed a raised error");
    Check(Run("load", One).AsNumber() == 9, "failed array stores changed the destination");
    Call("store", {Target, Zero, One});
    for (auto Key : {Value::Number(-1), Value::Number(0.5), Value::Number(3),
                     Value::Number(std::numeric_limits<double>::infinity()),
                     Value::Number(std::numeric_limits<double>::quiet_NaN()), Value::Bool(false)}) {
        for (auto Error : {Run("load", Key), Call("store", {Target, Key, One}),
                           Call("copy", {Target, One, Target, Key})})
            Check(Error.IsError() && Machine.GetErrorLocation(Error).has_value(), "invalid index lost its origin");
    }
    auto Debug = std::make_shared<CountSteps>();
    Machine.SetDebugController(Debug);
    Check(Run("update", Value::Number(1)).AsNumber() == 1 && Debug->Count == 12,
          "debugger must observe every instruction of an array update");
}

void CheckFieldUpdates() {
    auto Program = Compile(R"(
        class Particle { var x: number = 10; var vx: number = 2; }
        class Octet { var x: byte = byte(10); var vx: number = 2; }
        var particle = Particle(); var octet = Octet();
        def add(p) { p.x = p.x + p.vx; return p.x; }
        def sub(p) { p.x = p.x - p.vx; return p.x; }
    )");
    const auto Add = Program.Functions.at("add");
    const auto X = Value::String("x"), Vx = Value::String("vx");
    for (unsigned Limit = 1; Limit <= 7; ++Limit) {
        Vm Machine(Program.Program, 100, Limit);
        auto* Object = Machine.CreateScriptObject();
        const auto Target = Value::FromScript(Object);
        Object->SetRaw(Vx, Value::Number(2));
        for (int Pass = 0; Pass < 2; ++Pass) {
            Object->SetRaw(X, Value::Number(10));
            auto Run = [&] { return Machine.Run(Add, {Target}); };
            if (Limit < 7) BudgetExceeded(Run, "field update lost a dispatch charge");
            else Check(Run().AsNumber() == 12, "field update exceeded its budget");
            Check(Object->GetRaw(X)->AsNumber() == (Limit < 5 ? 10 : 12),
                  "field update committed at the wrong budget boundary");
        }
    }
    Vm Machine(Program.Program);
    Check(!Program.Initialize(Machine).IsError(), "field test initializer");
    const auto Target = Machine.GetGlobal("particle");
    for (int Pass = 0; Pass < 2; ++Pass) {
        Check(Machine.Run(Add, {Target}).AsNumber() == 12 &&
              Machine.Run(Program.Functions.at("sub"), {Target}).AsNumber() == 10, "class field add/sub");
    }
    auto Octet = Machine.GetGlobal("octet");
    Check(Machine.Run(Add, {Octet}).IsError() && Octet.AsScriptObject()->GetRaw(X)->AsByte() == 10,
          "number assigned to byte field");
    auto* Object = Machine.CreateScriptObject();
    auto Run = [&] { return Machine.Run(Add, {Value::FromScript(Object)}); };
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
          Object->GetRaw(X)->AsString() == "abcd", "raised field error or origin lost");
    for (unsigned I = 0; I < 80; ++I) Object->SetRaw(Value::Number(I), Value{});
    Object->SetRaw(X, Value::Number(5));
    Object->SetRaw(Vx, Value::Number(8));
    Check(Run().AsNumber() == 13, "dictionary-backed field update");
    for (auto Bad : {Value{}, Value::Bool(false)})
        Check(Machine.Run(Add, {Bad}).IsError(), "invalid field receiver");
    auto Debug = std::make_shared<CountSteps>();
    Machine.SetDebugController(Debug);
    Check(Machine.Run(Add, {Target}).AsNumber() == 12 && Debug->Count == 12,
          "debugger skipped public field update instructions");
}

void CheckFieldBranches() {
    auto Program = Compile(R"(
        class Particle { var x: number = 0; }
        def make() { return Particle(); }
        def low(p) { if (p.x < 0) { return true; } return false; }
        def high(p) { if (255 < p.x) { return true; } return false; }
    )");
    const auto X = Value::String("x");
    Vm Machine(Program.Program);
    const auto Plain = Value::FromScript(Machine.CreateScriptObject());
    const auto Particle = Machine.Run(Program.Functions.at("make"));
    for (auto Name : {"low", "high"}) {
        const auto Entry = Program.Functions.at(Name);
        const bool Low = std::string_view(Name) == "low";
        auto TestNumbers = [&](const Value& Receiver) {
            for (int XValue : {-1, 0, 255, 256}) {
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
        for (auto Bad : {Value::String("256"), Value{}}) {
            Changed.AsScriptObject()->SetRaw(X, Bad);
            auto Error = Machine.Run(Entry, {Changed});
            Check(Error.IsError() && Machine.GetErrorLocation(Error).has_value(), "invalid field comparison");
        }
        auto Raised = Value::Error("field");
        Changed.AsScriptObject()->SetRaw(X, Raised);
        Check(Machine.Run(Entry, {Changed}).Equals(Raised), "raised field lost its identity");
        for (unsigned I = 0; I < 80; ++I) Changed.AsScriptObject()->SetRaw(Value::Number(I), Value{});
        TestNumbers(Changed);
        for (unsigned Limit = 1; Limit <= 5; ++Limit) {
            Vm Limited(Program.Program, 100, Limit);
            auto Object = Value::FromScript(Limited.CreateScriptObject());
            Object.AsScriptObject()->SetRaw(X, Value::Number(Low ? -1 : 256));
            auto Run = [&] { return Limited.Run(Entry, {Object}); };
            if (Limit < 5) BudgetExceeded(Run, "field branch skipped a charge");
            else Check(Run().AsBool(), "field branch overcharged");
        }
        Plain.AsScriptObject()->SetRaw(X, Value::Number(Low ? -1 : 256));
        auto Debug = std::make_shared<CountSteps>();
        Machine.SetDebugController(Debug);
        Check(Machine.Run(Entry, {Plain}).AsBool() && Debug->Count == 7, "debugger skipped field branch PCs");
        Machine.SetDebugController({});
    }
}

class EchoArgument final : public NativeObject {
public:
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    bool IsCallable() const override { return true; }
    Value Call(const std::vector<Value>& Arguments) override { return Arguments.at(0); }
};

void CheckIndexedCalls() {
    auto Program = Compile(R"(
        def work(x) { return x; }
        def alternate(x) { return 19; }
        def read(a,i) { return work(a[i]); }
        def offset(a,i) { return work(a[i-1]); }
        def fixed(a) { return work(a[0]); }
        class Item {}
        def item() { return Item(); }
        def checked(a) { return work(a[0] as Item); }
    )");
    // A constant getter allows setup with budgets too small to run the module initializer.
    Builder Code;
    Code.EmitU32(Op::Const, Program.Functions.at("work"));
    Code.Emit(Op::Return);
    auto Getter = std::make_shared<FunctionPrototype>();
    Getter->Code = std::move(Code).Finish();
    auto Get = Program.Program->AddFunction(Getter);
    const auto Entry = Program.Functions.at("read");
    auto Zero = Value::Number(0), Answer = Value::Number(42);
    for (unsigned Limit = 2; Limit <= 6; ++Limit) {
        Vm Limited(Program.Program, 100, Limit);
        Limited.SetGlobal("work", Limited.Run(Get));
        auto Array = Value::FromScript(Limited.CreateArray());
        Array.AsScriptObject()->AppendArray(Answer);
        auto Run = [&] { return Limited.Run(Entry, {Array, Zero}); };
        if (Limit < 6) BudgetExceeded(Run, "indexed call skipped a charge");
        else Check(Run().Equals(Answer), "indexed call overcharged");
    }
    for (unsigned Limit = 3; Limit <= 7; ++Limit) {
        Vm Limited(Program.Program, 100, Limit);
        Limited.SetGlobal("work", Limited.Run(Get));
        auto Array = Value::FromScript(Limited.CreateArray());
        auto Item = Limited.Run(Program.Functions.at("item"));
        Array.AsScriptObject()->AppendArray(Item);
        auto Run = [&] { return Limited.Run(Program.Functions.at("checked"), {Array}); };
        if (Limit < 7) BudgetExceeded(Run, "checked indexed call skipped a charge");
        else Check(Run().Equals(Item), "checked indexed call overcharged");
    }
    Vm Machine(Program.Program);
    Check(!Program.Initialize(Machine).IsError(), "indexed call initializer");
    auto Array = Value::FromScript(Machine.CreateArray());
    Array.AsScriptObject()->AppendArray(Answer);
    auto Run = [&] { return Machine.Run(Entry, {Array, Zero}); };
    Check(Run().Equals(Answer) && Machine.Run(Program.Functions.at("fixed"), {Array}).Equals(Answer) &&
          Machine.Run(Program.Functions.at("offset"), {Array, Value::Number(1)}).Equals(Answer), "indexed arguments");
    Machine.SetGlobal("work", Machine.GetGlobal("alternate"));
    Check(Run().AsNumber() == 19, "stale indexed callee after rebinding");
    Machine.SetGlobal("work", Value::FromObject(std::make_shared<EchoArgument>()));
    Check(Run().Equals(Answer), "native indexed call fallback");
    Machine.SetGlobal("work", Zero);
    Check(Run().IsError(), "non-callable indexed call");
    Machine.SetGlobal("work", Machine.Run(Get));
    auto Object = Value::FromScript(Machine.CreateScriptObject());
    Object.AsScriptObject()->SetRaw(Zero, Answer);
    Check(Machine.Run(Entry, {Object, Zero}).Equals(Answer), "object index fallback");
    auto BadCast = Machine.Run(Program.Functions.at("checked"), {Array});
    Check(BadCast.IsError() && Machine.GetErrorLocation(BadCast).has_value(), "indexed call skipped its cast");
    auto Oob = Machine.Run(Entry, {Array, Value::Number(1)});
    Check(Oob.IsError() && Machine.GetErrorLocation(Oob).has_value(), "out-of-bounds indexed argument");
    auto Raised = Value::Error("element");
    Array.AsScriptObject()->SetRaw(Zero, Raised);
    auto Error = Run();
    Check(Error.IsError() && Error.Equals(Raised) && Machine.GetErrorLocation(Error).has_value(), "raised array element");
    Array.AsScriptObject()->SetRaw(Zero, Answer);
    auto Debug = std::make_shared<CountSteps>();
    Machine.SetDebugController(Debug);
    Check(Run().Equals(Answer) && Debug->Count == 8, "debugger skipped indexed call PCs");
}

void CheckFusionEntries() {
    auto Program = Compile(R"(
        def low(p) { if (p.x < 0) { return true; } return false; }
        def high(p) { if (255 < p.x) { return true; } return false; }
        def work(x) { return x; }
        def read(a,i) { return work(a[i-1]); }
        class Item {}
        def checked(a) { return work(a[0] as Item); }
    )");
    auto Verify = [&](const char* Name, Op Tag, std::initializer_list<unsigned> Interior) {
        const auto& Source = *Program.Program->Constants[Program.Functions.at(Name)].Function;
        auto Body = Source;
        OptimizeFunction(Body, *Program.Program);
        Check(static_cast<Op>(Body.Code.front()) == Tag, "expected fusion at function entry");
        for (auto Target : Interior) {
            // Add an incoming edge to each interior public PC in the optimizer's input.
            Body = Source;
            Builder Edge;
            Edge.EmitU32(Op::Jump, static_cast<std::uint32_t>(Target - Body.Code.size() - JumpSize));
            auto Jump = std::move(Edge).Finish();
            Body.Code.insert(Body.Code.end(), Jump.begin(), Jump.end());
            OptimizeFunction(Body, *Program.Program);
            Check(static_cast<Op>(Body.Code.front()) != Tag, "fusion crossed an interior jump target");
        }
    };
    Verify("low", BranchLocalField, {5, 10, 15, 16, 21});
    Verify("high", BranchLocalField, {5, 10, 15, 16, 21});
    Verify("read", CallGlobalIndex, {5, 10, 15, 20, 21});
    Verify("checked", CallGlobalIndex, {5, 10, 15, 16, 21});
}

class FrameLifetimeProbe final : public NativeObject {
public:
    explicit FrameLifetimeProbe(Vm& Machine) : Machine(Machine) {}
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    bool IsCallable() const override { return true; }
    Value Call(const std::vector<Value>&) override {
        Machine.SetGlobal("work", {});
        Check(Active.use_count() == 1, "active function has unexpected owners after unbinding");
        auto Result = Machine.Call(Machine.GetGlobal("answer"), {});
        Check(!Active.expired(), "function released across reentrant host call");
        for (unsigned I = 0; I < 1024; ++I) Machine.CreateScriptObject();
        return Result;
    }
    std::weak_ptr<NativeObject> Active;
private:
    Vm& Machine;
};

void CheckFrameLifetimes() {
    auto Program = Compile("def answer() { return 42; } def work() { return probe(); } "
                           "def run() { return work(); }", {}, {{"probe", "()->number"}});
    Vm Machine(Program.Program);
    auto Probe = std::make_shared<FrameLifetimeProbe>(Machine);
    Machine.RegisterNativeFunction("probe", Probe);
    Check(!Program.Initialize(Machine).IsError(), "lifetime test initializer");

    auto Work = Machine.GetGlobal("work");
    auto Owner = FunctionObject::FromObject(Work.AsObject())->GetOwner();
    for (bool Borrowed : {true, false}) {
        if (!Borrowed) {
            // Same module and prototype, but this function has no constant-table root.
            auto Temporary = std::make_shared<FunctionObject>(Owner,
                Program.Program->Constants[Program.Functions.at("work")].Function, false);
            Work = Value::FromObject(std::move(Temporary));
            Machine.SetGlobal("work", Work);
        }
        Work.AsNativeObject()->SetGcVisibleMember("held", Value::FromScript(Machine.CreateScriptObject()));
        Probe->Active = Work.AsNativeObject();
        Work = {};
        const auto Before = Machine.GetGcStatistics().CollectionCount;
        Check(Machine.Run(Program.Functions.at("run")).AsNumber() == 42, "nested host call result");
        auto Stats = Machine.GetGcStatistics();
        Check(Stats.CollectionCount > Before && Stats.ScriptObjectCount == (Borrowed ? 1u : 2u),
              "GC lost a member reachable through the active function");
        Check(Probe->Active.expired() == !Borrowed, "frame retained a returned temporary function");
    }
}

struct MethodSteps final : VmDebugController {
    CompiledProgram Expression = Compile("def evaluate() { var f = @() { return 7; }; return f(); }");
    std::vector<std::size_t> CallerPcs;
    bool Evaluated = false;
    void OnSafePoint(const VmDebugContext& Context) override {
        auto Top = Context.GetFrame(0);
        if (Context.GetFrameCount() == 1) {
            CallerPcs.push_back(Top.Pc);
            if (Top.Pc == 10)
                Check(Top.Stack.size() == 2 && Top.Stack[0].GetObjectType() == ObjectType::Function &&
                      Top.Stack[1].IsScriptObject(), "debugger lost prepared method operands");
        } else if (!Evaluated) {
            Check(Context.GetFrame(1).Pc == 13 && Top.Locals[0].IsScriptObject(),
                  "debugger lost the caller resume PC or method receiver");
            auto Result = Context.Evaluate(0, Expression.Program, Expression.Functions.at("evaluate"), {});
            Check(Result.AsNumber() == 7 && Context.GetFrame(0).Locals[0].Equals(Top.Locals[0]),
                  "temporary debug function disturbed the paused frame");
            Evaluated = true;
        }
    }
    void OnError(const VmDebugContext&, const Value&, DebugErrorOrigin) override {}
    void OnExecutionFinished(bool) override {}
};

void CheckZeroArgMethodBudget() {
    auto Program = Compile("class Counter { def Read(): number { return 42; } }");
    for (auto Prepare : {Op::ResolveMethod, Op::PrepareCallField}) {
        Builder Code;
        Code.EmitU32(Op::NewInstance, 0);
        Code.EmitU32(Prepare, Program.Program->AddString("Read"));
        const bool Direct = Prepare == Op::PrepareCallField;
        Code.EmitU16(Direct ? Op::CallField : Op::Call, Direct ? 0 : 1);
        Code.Emit(Op::Return);
        auto Body = std::make_shared<FunctionPrototype>();
        Body->Code = std::move(Code).Finish();
        const auto Entry = Program.Program->AddFunction(Body);
        // Caller executes four instructions, Read executes Const and Return.
        for (unsigned Limit = 1; Limit <= 6; ++Limit) {
            Vm Machine(Program.Program, 100, Limit);
            for (int Pass = 0; Pass < 2; ++Pass) {
                auto Run = [&] { return Machine.Run(Entry); };
                if (Limit < 6) BudgetExceeded(Run, "zero-arg method call lost a charge");
                else Check(Run().AsNumber() == 42, "zero-arg method call overcharged");
            }
        }
        Vm Machine(Program.Program);
        auto Debug = std::make_shared<MethodSteps>();
        Machine.SetDebugController(Debug);
        Check(Machine.Run(Entry).AsNumber() == 42 && Debug->Evaluated &&
              Debug->CallerPcs == std::vector<std::size_t>{0, 5, 10, 13},
              "debugger skipped a zero-arg method instruction");
    }
}

void CheckDiscardReturn() {
    auto Program = Compile("def value() { return 9; } def run(f) { f(); return 42; }");
    Builder Code;
    Code.EmitU32(Op::Const, Program.Functions.at("value"));
    Code.Emit(Op::Return);
    auto Getter = std::make_shared<FunctionPrototype>();
    Getter->Code = std::move(Code).Finish();
    const auto Get = Program.Program->AddFunction(Getter);
    // Slot call, callee constant and return, caller Pop, constant and return.
    for (unsigned Limit = 3; Limit <= 6; ++Limit) {
        Vm Machine(Program.Program, 100, Limit);
        auto Target = Machine.Run(Get);
        auto Run = [&] { return Machine.Run(Program.Functions.at("run"), {Target}); };
        if (Limit < 6) BudgetExceeded(Run, "discarded return skipped its Pop charge");
        else Check(Run().AsNumber() == 42, "discarded return exceeded its budget");
    }
    Vm Machine(Program.Program);
    auto Target = Machine.Run(Get);
    auto Debug = std::make_shared<CountSteps>();
    Machine.SetDebugController(Debug);
    Check(Machine.Run(Program.Functions.at("run"), {Target}).AsNumber() == 42 && Debug->Count == 7,
          "debugger skipped call or caller Pop");
}

void CheckRegisterLoopBoundaries() {
    Module Program;
    auto Add = [&](Builder Code, unsigned Slots) {
        auto Body = std::make_shared<FunctionPrototype>();
        Body->Code = std::move(Code).Finish();
        Body->LocalCount = Slots;
        return Program.AddFunction(Body);
    };
    // A verified loop can carry an operand across every trip.
    Builder Stack;
    Stack.Emit(Op::Null);
    auto Start = Stack.Offset();
    Stack.EmitU32(Op::GetLocal, 0);
    auto Done = Stack.EmitJump(Op::JumpIf);
    auto Back = Stack.EmitJump(Op::Jump);
    Stack.PatchJump(Back, Start);
    Stack.PatchJump(Done, Stack.Offset());
    Stack.Emit(Op::Return);
    Add(std::move(Stack), 1);
    for (auto Slot : {255u, 256u}) {
        Builder Code;
        Code.EmitU32(Op::GetLocal, 0);
        Done = Code.EmitJump(Op::JumpIf);
        Code.Emit(Op::True);
        Code.EmitU32(Op::StoreLocal, Slot);
        Back = Code.EmitJump(Op::Jump);
        Code.PatchJump(Back, 0);
        Code.PatchJump(Done, Code.Offset());
        Code.Emit(Op::Null);
        Code.Emit(Op::Return);
        auto Id = Add(std::move(Code), Slot + 1);
        auto Regions = BuildRegisterRegions(Program);
        Check(!Regions.contains(0) && Regions.contains(Id) == (Slot == 255), "register eligibility boundary");
    }
    // A forward edge may land on the jump of an otherwise fusible increment/backedge.
    // Such a loop must keep its public entry points.
    Builder Interior;
    Interior.EmitU32(Op::GetLocal, 0);
    auto SkipIncrement = Interior.EmitJump(Op::JumpIf);
    Interior.EmitU32(Op::AddConstToLocal, Program.AddNumber(1) << 16);
    Interior.PatchJump(SkipIncrement, Interior.Offset());
    Back = Interior.EmitJump(Op::Jump);
    Interior.PatchJump(Back, 0);
    auto Id = Add(std::move(Interior), 1);
    Check(!BuildRegisterRegions(Program).contains(Id), "branch entered the middle of a fused increment");
}

void CheckRegisterLoops() {
    auto Source = Compile(R"(
        def merge(v,s,a,b,middle,out,stop) {
            var start = out;
            while (out < stop) {
                var take = false;
                if (b == stop) { take = true; }
                else { if (a < middle) { take = v[a] < v[b]; } }
                if (take) { s[out] = v[a]; a = a + 1; }
                else { s[out] = v[b]; b = b + 1; }
                out = out + 1;
            }
            return out;
        }
        def row(a,b,p,c,i,j,end) {
            var start = j;
            while (j < end) {
                var best = p[j-1];
                if ((a[i] == b[j]) == false) { best = best + 1; }
                var del = p[j] + 1;
                if (del < best) { best = del; }
                var ins = c[j-1] + 1;
                if (ins < best) { best = ins; }
                c[j] = best;
                j = j + 1;
            }
            return j;
        }
        def access(a,k,i,n,v) {
            var start = i;
            while (i < n) {
                v = a[k];
                i = i + 1;
            }
            return v;
        }
        def update(a,i,n,v) {
            var start = i;
            while (i < n) {
                a[i] = v;
                v = v + 1;
                i = i + 1;
            }
            return v;
        }
        def protected_loop(i,n) {
            try { while (i < n) { i = i + 1; } } catch (e) { return e; }
            return i;
        }
        def scan(a,i,n,v) {
            var start = i;
            while (i < n) { v = a[i]; i = i + 1; }
            return v;
        }
    )");
    auto Image = SerializeProgram(Source);
    for (bool Loaded : {false, true}) {
        auto Program = Loaded ? DeserializeProgram(Image) : Source;
        auto Regions = BuildRegisterRegions(*Program.Program);
        auto Region = [&](const char* Name) -> const RegRegion& {
            const auto& List = Regions.at(Program.Functions.at(Name));
            Check(List.size() == 1, "expected a complete register loop");
            return List.front();
        };
        Check(!Regions.contains(Program.Functions.at("protected_loop")), "lowered protected loop");
        auto HasOp = [](const RegRegion& R, RegOp Op) {
            return std::any_of(R.Code.begin(), R.Code.end(), [Op](auto Inst) { return Inst.Op == Op; });
        };
        Check(HasOp(Region("merge"), RegOp::ArrayCmpLt) && HasOp(Region("merge"), RegOp::ArrayCopy) &&
              HasOp(Region("row"), RegOp::ArrayCmpNeqJmp) && HasOp(Region("row"), RegOp::ArrayGetAddConst) &&
              HasOp(Region("row"), RegOp::AddConstJmp), "missing register loop operations");
        Vm Machine(Program.Program);
        auto Array = [&](std::initializer_list<Value> Items) {
            auto V = Value::FromScript(Machine.CreateArray());
            for (const auto& Item : Items) V.AsScriptObject()->AppendArray(Item);
            return V;
        };
        auto N = Value::Number;
        auto V = Array({N(1),N(3),N(0),N(2)}), S = Array({{},{},{},{}});
        auto Merge = Program.Functions.at("merge");
        Check(Machine.Run(Merge, {V,S,N(0),N(2),N(2),N(0),N(4)}).AsNumber() == 4, "merge loop");
        for (unsigned I = 0; I < 4; ++I)
            Check(S.AsScriptObject()->GetArrayElements()[I].AsNumber() == I, "merge output");
        auto Flags = Array({Value::Bool(false),Value::Bool(true),Value::Bool(false)});
        auto P = Array({N(0),N(1),N(2)}), C = Array({N(1),{},{}});
        Check(Machine.Run(Program.Functions.at("row"), {Flags,Flags,P,C,N(1),N(1),N(3)}).AsNumber() == 3 &&
              C.AsScriptObject()->GetArrayElements()[1].AsNumber() == 0 &&
              C.AsScriptObject()->GetArrayElements()[2].AsNumber() == 1, "edit row with aliased input sequences");
        auto Alias = Array({N(3),N(4),N(1),N(2)});
        Check(Machine.Run(Merge, {Alias,Alias,N(0),N(2),N(2),N(0),N(4)}).AsNumber() == 4 &&
              Alias.AsScriptObject()->GetArrayElements()[1].AsNumber() == 1 &&
              Alias.AsScriptObject()->GetArrayElements()[2].AsNumber() == 1, "aliased array copy");

        auto Access = Program.Functions.at("access");
        auto& Read = Region("access");
        auto PcOf = [](const RegRegion& R, RegOp Op) {
            auto It = std::find_if(R.Code.begin(), R.Code.end(), [Op](auto Inst) { return Inst.Op == Op; });
            Check(It != R.Code.end(), "register op missing");
            return R.BailoutPc[It - R.Code.begin()];
        };
        const auto ReadPc = PcOf(Read, RegOp::ArrayGet);
        auto Object = Value::FromScript(Machine.CreateScriptObject());
        Object.AsScriptObject()->SetRaw(N(0), N(7));
        auto Raised = Value::Error("register operand");
        auto Data = Array({N(7),Value::Byte(2),Raised});
        auto CheckRead = [&](Value Receiver, Value Key, bool Fault) {
            std::vector<Value> Slots{Receiver,Key,N(1),N(3),Value::String("original")};
            Check(ExecuteRegisterRegion(Read, Slots.data(), false) == ReadPc &&
                  Slots[2].AsNumber() == 1 && Slots[4].AsString() == "original", "partial array read on bailout");
            auto Result = Machine.Run(Access, Slots);
            Machine.SetDebugController(std::make_shared<CountSteps>());
            auto Expected = Machine.Run(Access, Slots);
            Machine.SetDebugController({});
            Check(Result.IsError() == Fault && Expected.IsError() == Fault, "register bailout error state");
            if (Fault) {
                auto ErrorText = [](const Value& Error) { return static_cast<ErrorObject*>(Error.AsObject())->GetMessage(); };
                Check(ErrorText(Result) == ErrorText(Expected), "register bailout error message");
                auto Location = Machine.GetErrorLocation(Result), Other = Machine.GetErrorLocation(Expected);
                Check(Location.has_value() == Other.has_value() && (!Location || Location->ByteOffset == Other->ByteOffset),
                      "register bailout error location");
            } else Check(Result.Equals(Expected) && Result.GetType() == Expected.GetType(), "register bailout result");
        };
        CheckRead(Object, N(0), false);
        for (double Bad : {3., -1., .5, std::numeric_limits<double>::infinity(),
                           std::numeric_limits<double>::quiet_NaN()}) CheckRead(Data, N(Bad), true);
        CheckRead(Data, Value::Byte(0), false);
        CheckRead(Data, N(1), false);
        CheckRead(Data, N(2), true);
        CheckRead(Data, Value::Error("raised key"), true);

        auto Native = std::make_shared<EchoArgument>();
        std::weak_ptr<NativeObject> Lifetime = Native;
        std::vector<Value> Owned{Data,N(0),N(0),N(2),Value::FromObject(std::move(Native))};
        Check(ExecuteRegisterRegion(Read, Owned.data(), false) == Read.BailoutPc.back() &&
              Lifetime.expired() && Owned[4].AsNumber() == 7, "register overwrite retained native owner");
        // The first iteration uses public dispatch. The second read faults inside
        // the register region after it has passed the header and selected its body.
        auto ElementError = Value::Error("second element");
        auto Faulting = Array({N(4),ElementError});
        auto Scan = Program.Functions.at("scan");
        auto Fault = Machine.Run(Scan, {Faulting,N(0),N(2),{}});
        Check(Fault.IsError() && Fault.Equals(ElementError), "late guard lost raised element");
        auto Location = Machine.GetErrorLocation(Fault);
        auto Observer = std::make_shared<CountSteps>();
        Machine.SetDebugController(Observer);
        Fault = Machine.Run(Scan, {Array({N(4),Value::Error("second element")}),N(0),N(2),{}});
        Machine.SetDebugController({});
        auto PublicLocation = Machine.GetErrorLocation(Fault);
        Check(Fault.IsError() && Location.has_value() == PublicLocation.has_value() &&
              (!Location || Location->ByteOffset == PublicLocation->ByteOffset), "late bailout changed fault PC");

        const auto& Update = Region("update");
        auto Empty = Array({{},{},{}});
        std::vector<Value> Slots{Empty,N(1),N(3),Value::String("mixed")};
        Check(ExecuteRegisterRegion(Update, Slots.data(), false) == PcOf(Update, RegOp::AddConst) &&
              Slots[1].AsNumber() == 1 && Empty.AsScriptObject()->GetArrayElements()[1].AsString() == "mixed",
              "mixed addition replayed a committed array write");
        auto Updated = Machine.Run(Program.Functions.at("update"), Slots);
        Machine.SetDebugController(std::make_shared<CountSteps>());
        auto Expected = Machine.Run(Program.Functions.at("update"), Slots);
        Machine.SetDebugController({});
        Check(Updated.IsError() == Expected.IsError() && (Updated.IsError() || Updated.Equals(Expected)),
              "mixed addition fallback");
        Slots[3] = Raised;
        Check(ExecuteRegisterRegion(Update, Slots.data(), false) == PcOf(Update, RegOp::ArraySet) &&
              Empty.AsScriptObject()->GetArrayElements()[1].AsString() == "mixed", "committed raised local");
        Slots[3] = N(8);
        Check(ExecuteRegisterRegion(Update, Slots.data(), true) == PcOf(Update, RegOp::AddConstJmp) &&
              Slots[1].AsNumber() == 1 && Slots[3].AsNumber() == 9, "pending collection lost backedge state");
        auto Debug = std::make_shared<CountSteps>();
        Machine.SetDebugController(Debug);
        Check(Machine.Run(Access, {Data,N(0),N(0),N(3),{}}).AsNumber() == 7 && Debug->Count == 39,
              "debugger skipped register-loop bytecode");
        Vm Limited(Program.Program, 100, 20);
        auto Single = Value::FromScript(Limited.CreateArray());
        Single.AsScriptObject()->AppendArray(N(7));
        BudgetExceeded([&] { Limited.Run(Access, {Single,N(0),N(0),N(100),{}}); }, "register loop bypassed finite budget");
    }
}

} // namespace

int main() {
    try {
        CheckCompareBranchBudget();
        CheckEqualityAndMoves();
        CheckNumericAssignment();
        CheckEntryInsideAssignment();
        CheckBinaryAssignment();
        CheckSlotCall();
        CheckLocalFields();
        CheckLocalIndices();
        CheckFieldUpdates();
        CheckFieldBranches();
        CheckIndexedCalls();
        CheckFusionEntries();
        CheckFrameLifetimes();
        CheckZeroArgMethodBudget();
        CheckDiscardReturn();
        CheckRegisterLoopBoundaries();
        CheckRegisterLoops();
        auto Loop = Compile("def spin() { while (true) { } } def answer() { return 42; }");
        Vm Limited(Loop.Program, std::numeric_limits<std::size_t>::max(), 40);
        Check(!Loop.Initialize(Limited).IsError(), "initializer should fit its budget");
        BudgetExceeded([&] { (void)Limited.Run(Loop.Functions.at("spin")); },
                       "infinite loop was not stopped");
        Check(Limited.Run(Loop.Functions.at("answer")).AsNumber() == 42,
              "next independent Run should receive a fresh budget");

        auto Nested = Compile(
            "def tiny() { return 1; } "
            "def outer() { return invoke() + invoke() + invoke(); }", {}, {{"invoke", "()->number"}});
        Vm Reentrant(Nested.Program, std::numeric_limits<std::size_t>::max(), 12);
        Reentrant.RegisterNativeFunction("invoke",
            std::make_shared<NestedCall>(Reentrant, Nested.Functions.at("tiny")));
        Check(!Nested.Initialize(Reentrant).IsError(), "nested test initializer failed");
        BudgetExceeded([&] { (void)Reentrant.Run(Nested.Functions.at("outer")); },
                       "nested Run reset the outer budget");
        Check(Reentrant.Run(Nested.Functions.at("tiny")).AsNumber() == 1,
              "fresh execution after nested failure was rejected");

        bool ZeroRejected = false;
        try { Vm Invalid(Loop.Program, 100, 0); }
        catch (const std::invalid_argument&) { ZeroRejected = true; }
        Check(ZeroRejected, "zero instruction budget should be invalid");
        std::cout << "Budget tests passed\n";
        return 0;
    } catch (const std::exception& Failure) {
        std::cerr << "Budget tests failed: " << Failure.what() << '\n';
        return 1;
    }
}
