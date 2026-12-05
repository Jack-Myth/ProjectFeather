#include <Feather/Compiler.h>
#include "../src/Codegen/Analysis.h"
#include "../src/Jit/Backend.h"
#include "NativeGuards.hpp"
#include <fstream>
#include "../src/Codegen/RuntimeAbi.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <iostream>
#include <set>
#if defined(_MSC_VER) && defined(_DEBUG)
#include <crtdbg.h>
#endif

using namespace Feather;

namespace {
void Require(bool Good, const char* Reason) {
    if (!Good) throw std::runtime_error(Reason);
}

#if FEATHER_ENABLE_DEBUGGER
struct DebugTrace final : VmDebugController {
    std::vector<size_t> Sites;
    void OnSafePoint(const VmDebugContext& Context) override { Sites.push_back(Context.GetFrame(0, false).Pc); }
    void OnError(const VmDebugContext&, const Value&, DebugErrorOrigin) override {}
    void OnExecutionFinished(bool) override {}
};
#endif
void CheckObjectPool(const CompiledProgram& Program) {
    std::weak_ptr<const Module> Owner;
    {
        Vm Machine(Program.Program);
        Machine.SetJitMode(JitMode::Off);
        Require(!Program.Initialize(Machine).IsError(), "pool fixture initializer");
        Owner = FunctionObject::FromObject(Machine.GetGlobal("NewDefault").AsObject())->GetOwner();
        auto Keep = Machine.AddToRoot(Machine.Call(Machine.GetGlobal("NewDefault")));
        Machine.CollectGarbage();
        const auto Live = Machine.GetScriptObjectCount();
        constexpr unsigned Batch = 1024;
        std::set<ScriptObject*> Addresses;
        Value Stale;
        for (unsigned N = 0; N < Batch; ++N) {
            auto* Object = Machine.CreateArray();
            Object->AppendArray(Value::Number(N));
            Stale = Value::FromScript(Object);
            Addresses.insert(Object);
        }
        Require(Addresses.size() == Batch && Machine.CollectGarbage() == Batch, "multi-slab sweep");
        for (unsigned N = 0; N < Batch; ++N) {
            auto* Object = Machine.CreateScriptObject();
            Require(Addresses.erase(Object) == 1 && !Object->IsArray() &&
                    !Object->GetRaw(Value::String("key")), "recycled slot has old state");
            Object->SetRaw(Value::String("key"), Value::Number(N));
        }
        bool Rejected = false;
        try { Machine.ValidateOwnedValue(Stale); }
        catch (const std::invalid_argument&) { Rejected = true; }
        Require(Rejected && Machine.CollectGarbage() == Batch && Machine.GetScriptObjectCount() == Live,
                "recycled allocation identity");
        Require(Keep.Get().AsScriptObject()->GetRaw(Value::String("n"))->AsNumber() == 37,
                "sweep corrupted a live neighbor");
        // Leave live instances with shared module ownership for VM teardown.
        for (unsigned N = 0; N < Batch; ++N) Machine.Call(Machine.GetGlobal("NewDefault"));
    }
    Require(Owner.expired(), "pool teardown leaked class instances");
}

void CheckModes(const CompiledProgram& Program) {
    for (auto Mode : {JitMode::Off, JitMode::Auto, JitMode::Eager}) {
        Vm Machine(Program.Program, 48);
        Machine.SetJitMode(Mode);
        Require(!Program.Initialize(Machine).IsError(), "initializer");
        auto Run = [&](const char* Name, std::vector<Value> Args = {}) {
            return Machine.Run(Program.Functions.at(Name), Args);
        };
        Require(Run("Loop").AsNumber() == 499500, "loop OSR");
        Require((Machine.GetJitCompiledFunctionCount() != 0) == (Mode != JitMode::Off), "tier selection");
        for (unsigned I = 0; I < 40; ++I) {
            Require(Run("Fib", {Value::Number(9)}).AsNumber() == 34, "recursion");
            Require(Run("Join", {Value::String("one"), Value::String("two")}).AsString() == "onetwo", "concatenation");
            Require(Run("Join", {Value::Byte(2), Value::Number(3)}).AsNumber() == 5, "byte arithmetic");
            Require(Run("Caught").AsString() == "boom", "handler");
        }
        Require(Run("Stress").AsNumber() == 512, "GC, array or field update");
        Require(Machine.GetGcStatistics().CollectionCount > 0, "GC was never triggered");
        auto Error = Value::Error("passed through");
        Require(Run("Join", {Error, Value::Number(1)}).Equals(Error), "raised operand identity");
        auto Uncaught = Run("Fail");
        Require(Uncaught.IsError() && Machine.GetErrorLocation(Uncaught).has_value(), "missing fault source");
    }
}

void CheckNumbers(const CompiledProgram& Program) {
    Vm Off(Program.Program), Native(Program.Program);
    Off.SetJitMode(JitMode::Off);
    Native.SetJitMode(JitMode::Eager);
    double Values[] = {-0., 0., -1., 3., INFINITY, -INFINITY, NAN};
    for (double A : Values) for (double B : Values) {
        for (auto Name : {"Divide", "Math", "Less", "Same", "Different", "Inclusive"}) {
            const auto Id = Program.Functions.at(Name);
            std::vector<Value> Args{Value::Number(A), Value::Number(B)};
            auto Left = Off.Run(Id, Args), Right = Native.Run(Id, Args);
            bool Same = Left.GetType() == ValueType::Number && Right.GetType() == ValueType::Number ?
                std::bit_cast<uint64_t>(Left.AsNumber()) == std::bit_cast<uint64_t>(Right.AsNumber()) : Left.Equals(Right);
            Require(Same, Name);
        }
    }
}

void CheckLeafCalls(const CompiledProgram& Program) {
    Vm Machine(Program.Program);
    Machine.SetJitMode(JitMode::Eager);
    Require(!Program.Initialize(Machine).IsError(), "leaf call initializer");
    auto Run = [&](const char* Name, std::vector<Value> Args) {
        return Machine.Run(Program.Functions.at(Name), Args);
    };
    auto Pair = Machine.GetGlobal("Pair");
    for (unsigned N = 0; N < 3; ++N) {
        Require(Run("ApplyGlobal", {}).AsNumber() == 27, "global call arguments");
        Require(Run("ApplyValue", {Pair}).AsNumber() == 27, "dynamic call arguments");
        Require(Run("ApplyField", {Pair}).AsNumber() == 27, "callable field omits self");
        Require(Run("ApplyMethod", {}).AsNumber() == 32, "method prepends self");
    }
    Machine.SetGlobal("Pair", Machine.GetGlobal("WithDefault"));
    Require(Run("ApplyGlobal", {}).AsNumber() == 34, "rebound target and default argument");
    Vm Reference(Program.Program);
    Reference.SetJitMode(JitMode::Off);
    auto Recover = Program.Functions.at("Recover");
    for (auto D : {0., 2., 3., double(NAN)}) {
        auto Args = std::vector<Value>{Value::Number(D)};
        auto Expected = Reference.Run(Recover, Args);
        Require(std::bit_cast<uint64_t>(Expected.AsNumber()) ==
                std::bit_cast<uint64_t>(Machine.Run(Recover, Args).AsNumber()), "resident values on division exit");
    }
}

void CheckNativeExit() {
    // Test the machine-code boundary directly. A VM-only result assertion
    // would also pass if every instruction simply took its cold exit.
    auto Owner = std::make_shared<Module>();
    auto Body = std::make_shared<FunctionPrototype>();
    Body->MaxRegisters = Body->LocalCount = Body->ParameterCount = 3;
    Body->Defaults.resize(3);
    Builder Code;
    Code.ABC(Op::Mul, 0, 0, 1);
    Code.ABC(Op::Div, 1, 0, 2);
    Code.ABC(Op::Return, 1);
    Body->Code = std::move(Code).Finish();
    FunctionObject Function(Owner, Body, true, true);
    bool Pending = false;
    auto Backend = Jit::CreateX64Backend();
    auto Native = Backend->Compile(Function.Runtime, &Pending, 65536);
    Require(Native != nullptr, "numeric region compilation");
    VmValue R[]{VmValue::FromNumber(0), VmValue::FromNumber(-INFINITY), VmValue::FromNumber(0)};
    FeatherNativeActivation State{nullptr, 1};
    Require(Native->Entries[0](R, &State) == 1, "division exit PC");
    Require(R[0].Bits == VmValue::FromNumber(NAN).Bits && R[1].AsNumber() == -INFINITY,
            "canonical NaN and pre-division destination at exit");
    R[0] = VmValue::FromNumber(2);
    R[1] = VmValue::FromNumber(5);
    R[2] = VmValue::FromNumber(2);
    Require(Native->Entries[0](R, &State) == 2 && R[1].AsNumber() == 5,
            "numeric region completes natively");
}

void CheckNativeLeaf() {
    auto Owner = std::make_shared<Module>();
    Owner->AddString("Pair");
    auto Body = std::make_shared<FunctionPrototype>();
    Body->MaxRegisters = Body->ParameterCount = Body->LocalCount = 2;
    Body->Defaults.resize(2);
    Builder Return;
    Return.ABC(Op::Return, 1);
    Body->Code = std::move(Return).Finish();
    FunctionObject Callee(Owner, Body, false, true);
    bool Pending = false;
    auto Backend = Jit::CreateX64Backend();
    auto Leaf = Backend->Compile(Callee.Runtime, &Pending, 65536);
    Require(Leaf && Leaf->Replay, "direct leaf entry");
    Callee.Runtime.Replay = Callee.Runtime.Pure = Leaf->Replay;
    VmNativeBox Box;
    Box.Script = &Callee.Runtime;
    auto Callable = VmValue::FromNative(&Box);
    for (auto OpCode : {Op::Call, Op::CallMethod, Op::CallGlobal}) {
        const bool Global = OpCode == Op::CallGlobal;
        Builder Call;
        Call.ABC(OpCode, 0, 0, OpCode == Op::CallMethod ? 1 : 2);
        Call.ABC(Op::Return, 0);
        auto CallerBody = std::make_shared<FunctionPrototype>();
        CallerBody->MaxRegisters = 80;
        CallerBody->Code = std::move(Call).Finish();
        Owner->AddFunction(CallerBody);
        Owner->Validate();
        FunctionObject Caller(Owner, CallerBody, false, true);
        Caller.Runtime.GlobalCache = {&Callable, nullptr};
        auto Native = Backend->Compile(Caller.Runtime, &Pending, 65536);
        Require(Native != nullptr, "caller compilation");
        VmValue R[80]{Global ? VmValue::Null() : Callable, VmValue::FromNumber(Global ? 7 : 5), VmValue::FromNumber(7)};
        R[79] = Callable;
        FeatherNativeActivation State{nullptr, 0};
        Require(Native->Entries[0](R, &State) == 0, "full stack must replay the call");
        State.DepthBudget = 1;
        Require(Native->Entries[0](R, &State) == 1 && R[0].AsNumber() == 7,
                "leaf completes without a VM dispatch");
        Require(R[79].IsNull(), "wide caller suffix not cleared");
    }
}

void CheckFusedInstructions() {
    auto Module = std::make_shared<Feather::Module>();
    auto AddFunction = [&](Builder Code) {
        auto Body = std::make_shared<FunctionPrototype>();
        Body->LocalCount = Body->ParameterCount = 2;
        Body->Defaults.resize(2);
        Body->MaxRegisters = 3;
        Body->Code = std::move(Code).Finish();
        return Module->AddFunction(Body);
    };
    Builder Minimum, Offset, Mutator;
    Minimum.ABC(Op::MinAssign, 0, 1);
    Minimum.ABC(Op::Return, 0);
    Offset.ABC(Op::GetIndexOffset, 2, 0, 1, UINT8_MAX); // signed offset -1
    Offset.ABC(Op::Return, 2);
    const auto Min = AddFunction(std::move(Minimum));
    const auto Read = AddFunction(std::move(Offset));
    const auto X = Module->AddString("x"), Y = Module->AddString("y");
    Mutator.AsBx(Op::Jump, 0, 2);
    Mutator.ABC(Op::SetField, 1, 0, Y);
    Mutator.ABC(Op::Return, 1);
    Mutator.ABC(Op::SetField, 1, 0, X);
    Mutator.AsBx(Op::Jump, 0, -4); // A backward edge with no cycle, after a visible store.
    const auto Write = AddFunction(std::move(Mutator));
    Builder Factory;
    Factory.ABx(Op::LoadConst, 2, Write);
    Factory.ABC(Op::Return, 2);
    const auto GetWriter = AddFunction(std::move(Factory));
    for (auto Mode : {JitMode::Off, JitMode::Auto, JitMode::Eager}) {
        Vm Machine(Module);
        Machine.SetJitMode(Mode);
        auto* Array = Machine.CreateArray();
        Array->AppendArray(Value::Number(17));
        auto Root = Machine.AddToRoot(Value::FromScript(Array));
        if (Mode == JitMode::Eager) {
            auto Point = Machine.AddToRoot(Value::FromScript(Machine.CreateScriptObject()));
            for (auto Name : {"x", "y"}) Point.Get().AsScriptObject()->SetRaw(Value::String(Name), Value::Number(0));
            Require(Machine.Run(Write, {Point.Get(), Value::Number(3)}).AsNumber() == 3, "nonlinear mutator warmup");
            auto Writer = Machine.Run(GetWriter, {Value{}, Value{}});
            auto& F = FunctionObject::FromObject(Writer.AsObject())->Runtime;
            VmValue Slots[3]{Machine.ImportValue(Point.Get()), VmValue::FromNumber(4)};
            bool Pending = true;
            Require(F.Replay && F.Replay(Slots, 1, &Pending) == Slots[1].Bits &&
                    Point.Get().AsScriptObject()->GetRaw(Value::String("y"))->AsNumber() == 4,
                    "acyclic backward edge polled after a store");
        }
        for (unsigned I = 0; I < 36; ++I) {
            Require(Machine.Run(Min, {Value::Number(4), Value::Number(-2)}).AsNumber() == -2, "numeric minimum");
            Require(std::signbit(Machine.Run(Min, {Value::Number(-0.), Value::Number(0.)}).AsNumber()), "minimum signed zero");
            Require(Machine.Run(Min, {Value::Number(1), Value::Number(NAN)}).AsNumber() == 1, "unordered minimum");
            Require(Machine.Run(Read, {Root.Get(), Value::Number(1)}).AsNumber() == 17, "negative index offset");
        }
        Require(Machine.Run(Read, {Root.Get(), Value::Byte(1)}).AsNumber() == 17, "byte index offset");
        Require(Machine.Run(Read, {Root.Get(), Value::Number(0)}).IsError(), "offset underflow");
    }
}

void CheckStorage(const CompiledProgram& Program) {
    for (auto Mode : {JitMode::Off, JitMode::Auto, JitMode::Eager}) {
        Vm Machine(Program.Program);
        Machine.SetJitMode(Mode);
        const auto Read = Program.Functions.at("Read"), Write = Program.Functions.at("Write");
        auto* Array = Machine.CreateArray();
        auto Root = Machine.AddToRoot(Value::FromScript(Array));
        for (unsigned I = 0; I < 128; ++I) {
            Array->AppendArray(Value::Number(I));
            auto Args = std::vector<Value>{Root.Get(), Value::Number(I)};
            Require(Machine.Run(Read, Args).AsNumber() == I, "relocated array backing");
            Args.push_back(Value::Number(I + 10));
            Require(Machine.Run(Write, Args).AsNumber() == I + 10, "indexed overwrite");
        }
        Require(Array->RemoveArrayAt(0), "array shrink");
        for (double Key : {-1., 0.5, 127., 1e150, double(INFINITY), double(NAN)}) {
            Require(Machine.Run(Read, {Root.Get(), Value::Number(Key)}).IsError(), "invalid index accepted");
        }
        Require(Machine.Run(Read, {Root.Get(), Value::Number(-0.)}).AsNumber() == 11, "signed zero index");
        auto* Object = Machine.CreateScriptObject();
        auto Held = Machine.AddToRoot(Value::FromScript(Object));
        auto Field = Program.Functions.at("Field");
        for (unsigned I = 0; I < 96; ++I) {
            Object->SetRaw(Value::String("n"), Value::Number(I));
            Object->SetRaw(Value::String("k" + std::to_string(I)), Value::Number(I));
            Require(Machine.Run(Field, {Held.Get()}).AsNumber() == I, "shape transition or dictionary");
        }
    }
}

void CheckDebugger(const CompiledProgram& Program) {
    const auto Id = Program.Functions.at("Loop");
#if FEATHER_ENABLE_DEBUGGER
    Vm Machine(Program.Program);
    Machine.SetJitMode(JitMode::Eager);
    Require(Machine.Run(Id).AsNumber() == 499500, "warm before attach");
    auto Trace = std::make_shared<DebugTrace>();
    Machine.SetDebugController(Trace);
    Require(Machine.Run(Id).AsNumber() == 499500, "attached result");
    auto Observed = std::move(Trace->Sites);
    Machine.SetJitMode(JitMode::Off);
    Machine.Run(Id);
    Require(Observed.size() > 1000 && Trace->Sites == Observed, "debug tracing on warmed code");
#endif

    Vm Budget(Program.Program, 1024, 12);
    Budget.SetJitMode(JitMode::Eager);
    try { Budget.Run(Id); }
    catch (const std::runtime_error& Error) {
        Require(std::string_view(Error.what()) == "VM instruction budget exceeded", "instruction limit");
        return;
    }
    throw std::runtime_error("native execution bypassed instruction limit");
}
}

int main(int Count, char** Args) {
    try {
        const auto* Abi = FeatherGetRuntimeAbi();
        Require(Abi->Version == FeatherRuntimeAbiVersion && Abi->StructSize == sizeof(*Abi) && Abi->ExecuteInstruction && Abi->Safepoint && Abi->WriteBarrier, "runtime ABI");
        auto Program = Compile(R"(
            def Loop() { var n = 0; var sum = 0; while (n < 1000) { sum = sum + n; n = n + 1; } return sum; }
            def Fib(n) { if (n < 2) { return n; } return Fib(n - 1) + Fib(n - 2); }
            def Join(a,b) { return a + b; }
            def Pair(a,b) { return a * 10 + b; }
            def WithDefault(a,b,c = 7) { return a * 10 + b + c; }
            def ApplyGlobal() { return Pair(2,7); }
            def ApplyValue(f) { return f(2,7); }
            def ApplyField(f) { var holder = object(); holder.fn = f; return holder.fn(2,7); }
            class Offset { var n = 5; def Pair(a,b) { return this.n + a * 10 + b; } }
            def ApplyMethod() { var target = Offset(); return target.Pair(2,7); }
            def Recover(divisor: number) {
                var n = 0;
                var sum = 0;
                try {
                    while (n < 5) {
                        sum = sum + n;
                        sum = sum + 12 / (divisor - n);
                        n = n + 1;
                    }
                } catch (err) { return sum * 10 + n; }
                return sum;
            }
            def Divide(a,b) { return a / b; }
            def Math(a,b) { return -(a * b - a) + b; }
            def Less(a,b) { if (a < b) { return true; } return false; }
            def Same(a,b) { return a == b; }
            def Different(a,b) { if (a != b) { return true; } return false; }
            def Inclusive(a,b) { return a <= b; }
            def Read(a,k) { return a[k]; }
            def Write(a,k,v) { a[k] = v; return a[k]; }
            def Field(a) { return a.n; }
            def Fail() { throw Error("boom"); }
            def Caught() { try { Fail(); } catch (e) { return e.message; } return ""; }
            class Box { var count: number = 0; }
            def Stress() {
                var box = Box();
                var a = array();
                a.Add(box);
                var i = 0;
                while (i < 512) {
                    var garbage = object();
                    garbage.n = i;
                    box.count = box.count + 1;
                    a[0] = box;
                    i = i + 1;
                }
                return a[0].count;
            }
        )");
        auto& Body = *Program.Program->Constants[Program.Functions.at("Loop")].Function;
        Codegen::Analysis Info(Body, *Program.Program);
        Require(Info.Sites.front().Leader && std::ranges::any_of(Info.Sites, [](auto& S){ return S.BackEdge; }), "loop analysis");
        CheckLeafCalls(Program);
        CheckModes(Program);
        CheckNumbers(Program);
        CheckStorage(Program);
        if (Count != 2) throw std::runtime_error("missing native guard fixture");
        std::ifstream Input(Args[1]);
        auto Guards = Compile(std::string(std::istreambuf_iterator<char>(Input), {}));
        for (std::string_view Name : {"ForBits", "ForAssign", "ForBound", "WhileCompound"}) {
            const auto& F = *Guards.Program->Constants[Guards.Functions.at(std::string(Name))].Function;
            Codegen::Analysis Plan(F, *Guards.Program);
            Require(Plan.Loops.size() == 1 && Plan.Loops[0].Counter && !Plan.Loops[0].Arrays.empty(),
                    "missing indexed natural loop or induction variable");
            const auto& Loop = Plan.Loops[0];
            if (Name == "ForBound")
                Require(Loop.BottomTest && F.Code[Loop.Latch].Code == Op::BranchLess, "missing shared bottom test");
            else
                Require(Loop.Counter->Bounded && Loop.Counter->Update == Loop.Latch &&
                        F.Code[Loop.Latch].Code == Op::IncrementBranchLessConst, "missing fused counted latch");
        }
        CheckObjectPool(Guards);
#if defined(_MSC_VER) && defined(_DEBUG)
        _CrtMemState Before{}, After{}, Difference{};
        _CrtMemCheckpoint(&Before);
        CheckObjectPool(Guards);
        _CrtMemCheckpoint(&After);
        Require(!_CrtMemDifference(&Difference, &Before, &After), "VM teardown leaked debug heap allocations");
#endif
        Vm GuardVm(Guards.Program, 48);
        GuardVm.SetJitMode(JitMode::Eager);
        Require(!Guards.Initialize(GuardVm).IsError(), "guard fixture initializer");
        auto RunNative = [](const FunctionRuntime& F, uint32_t Pc, VmValue* Slots, VmValue& Result, bool Pending = false) {
            Require(F.Native != nullptr, "missing compiled JIT function");
            FeatherNativeActivation State{nullptr, 1};
#ifdef FEATHER_TYPE_CONTRACTS
            State.DepthBudget = 0;
#endif
            auto Backend = Pending ? Jit::CreateX64Backend() : nullptr;
            auto Polled = Backend ? Backend->Compile(F, &Pending, SIZE_MAX) : nullptr;
            Require(!Pending || Polled, "compile with a pending GC poll");
            auto Exit = (Pending ? Polled.get() : F.Native)->Entries.at(Pc)(Slots, &State);
            if (F.Code[Exit].Code == Op::Return) Result = Slots[F.Code[Exit].A];
            return Exit;
        };
        TestNativeGuards(GuardVm, RunNative);
        TestLayoutGuards(GuardVm, RunNative);
        TestLoopGuards(GuardVm, RunNative);
        Vm Interpreter(Guards.Program);
        Interpreter.SetJitMode(JitMode::Off);
        Require(!Guards.Initialize(Interpreter).IsError(), "interpreter initializer");
        TestPureCalls(GuardVm, Interpreter, [](const FunctionRuntime& F, VmValue* Slots, uint32_t Depth, const bool* Pending) {
            Require(F.Pure != nullptr, "missing JIT pure entry");
            return F.Pure(Slots, Depth, Pending);
        });
        auto Observe = [](const FunctionRuntime& F, uint32_t Pc, auto Test) {
            static Jit::NativeEntry Original;
            auto* Saved = F.Native;
            Jit::NativeFunction Instrumented = *Saved;
            Original = Instrumented.Entries.at(Pc);
            Instrumented.Entries[Pc] = [](VmValue* R, FeatherNativeActivation* A) {
                return NativeFrameProbe::Run(A, [&] { return Original(R, A); });
            };
            F.Native = &Instrumented;
            Test();
            F.Native = Saved;
        };
        {
            Vm Generational(Guards.Program);
            Generational.SetJitMode(JitMode::Eager);
            Require(!Guards.Initialize(Generational).IsError(), "GC fixture initializer");
            TestGenerationalStores(Generational, Observe);
            TestGenerationalStores(Interpreter, nullptr);
        }
        TestSiteOperations(GuardVm, Observe);
        TestMutatorCalls(GuardVm, Interpreter, [](const FunctionRuntime& F, VmValue* Slots) {
            Require(F.Replay && !F.Pure, "missing effectful JIT replay entry");
            bool Pending = false;
            return F.Replay(Slots, 1, &Pending);
        }, Observe);
        TestNativeFrames(GuardVm, Interpreter, Observe);
        CheckNativeExit();
        CheckNativeLeaf();
        CheckFusedInstructions();
        CheckDebugger(Program);
        return 0;
    } catch (const std::exception& Error) {
        std::cerr << Error.what() << '\n';
        return 1;
    }
}
