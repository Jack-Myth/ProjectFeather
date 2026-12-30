#include <Feather/Compiler.h>
#include "../src/Jit/X64/LinearScan.h"
#include "../src/Jit/Backend.h"
#include "../src/Jit/JitConfig.h"
#include "NativeGuards.hpp"
#include "NativeGuardFixture.hpp"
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
void CheckRegisterAllocation(const FunctionRuntime& F);

namespace
{
void Require(bool Good, const char* Reason)
{
    if (!Good)
        throw std::runtime_error(Reason);
}

#if FEATHER_ENABLE_DEBUGGER
struct DebugTrace final : VmDebugController
{
    std::vector<size_t> Sites;

    void OnSafePoint(const VmDebugContext& Context) override
    {
        Sites.push_back(Context.GetFrame(0, false).Pc);
    }

    void OnError(const VmDebugContext&, const Value&, DebugErrorOrigin) override
    {
    }

    void OnExecutionFinished(bool) override
    {
    }
};
#endif
void CheckObjectPool(const CompiledProgram& Program)
{
    std::weak_ptr<const Module> Owner;
    {
        Vm Machine(Program.Program);
        RegisterGuardFixtureImports(Machine);
        Machine.SetJitMode(JitMode::Off);
        Require(!Program.Initialize(Machine).IsError(), "pool fixture initializer");
        Owner = FunctionObject::FromObject(Machine.GetGlobal("NewDefault").AsObject())->GetOwner();
        auto Keep = Machine.AddToRoot(Machine.Call(Machine.GetGlobal("NewDefault")));
        Machine.CollectGarbage();
        const auto Live = Machine.GetScriptObjectCount();
        constexpr unsigned Batch = 1024;
        // Arrays and open objects have separate pool bins. Force address
        // reuse in each bin, including arrays that grew out of inline storage.
        for (bool Arrays : {true, false})
        {
            std::set<ScriptObject*> Addresses;
            Value Stale;
            for (unsigned N = 0; N < Batch; ++N)
            {
                auto* Object = Arrays ? Machine.CreateArray() : Machine.CreateScriptObject();
                if (Arrays)
                {
                    if (N % 2)
                        Object->ReserveArray(64);
                    Object->AppendArray(Value::Number(N));
                }
                else
                    Object->SetRaw(Value::String("key"), Value::Number(N));
                Stale = Value::FromScript(Object);
                Addresses.insert(Object);
            }
            Require(Addresses.size() == Batch && Machine.CollectGarbage() == Batch, "multi-slab sweep");
            for (unsigned N = 0; N < Batch; ++N)
            {
                auto* Object = Arrays ? Machine.CreateArray(Machine.PrimitiveDescriptor(ValueType::Bool))
                                      : Machine.CreateScriptObject();
                Require(Addresses.erase(Object) == 1 && Object->IsArray() == Arrays, "pool did not recycle its slots");
                if (Arrays)
                {
                    Require(!Object->GetArrayLength(), "recycled array has old elements");
                    Object->AppendArray(Value::Bool(true));
                }
                else
                    Require(!Object->GetRaw(Value::String("key")), "recycled object has old fields");
            }
            bool Rejected = false;
            try
            {
                Machine.ValidateOwnedValue(Stale);
            }
            catch (const std::invalid_argument&)
            {
                Rejected = true;
            }
            Require(Rejected && Machine.CollectGarbage() == Batch && Machine.GetScriptObjectCount() == Live,
                    "recycled allocation identity");
        }
        Require(Keep.Get().AsScriptObject()->GetRaw(Value::String("n"))->AsNumber() == 37,
                "sweep corrupted a live neighbor");
        // Leave live instances with shared module ownership for VM teardown.
        for (unsigned N = 0; N < Batch; ++N)
            Machine.Call(Machine.GetGlobal("NewDefault"));
    }
    Require(Owner.expired(), "pool teardown leaked class instances");
}

void CheckModes(const CompiledProgram& Program)
{
    for (auto Mode : {JitMode::Off, JitMode::Auto, JitMode::Eager})
    {
        Vm Machine(Program.Program, 48);
        Machine.SetJitMode(Mode);
        Require(!Program.Initialize(Machine).IsError(), "initializer");
        auto Run = [&](const char* Name, std::vector<Value> Args = {})
        {
            return Machine.Run(Program.Functions.at(Name), Args);
        };
        Require(Run("Loop").AsNumber() == 499500, "loop OSR");
        Require((Machine.GetJitCompiledFunctionCount() != 0) == (Mode != JitMode::Off), "tier selection");
        for (unsigned I = 0; I < 40; ++I)
        {
            Require(Run("Fib", {Value::Number(9)}).AsNumber() == 34, "recursion");
            Require(Run("Join", {Value::String("one"), Value::String("two")}).AsString() == "onetwo", "concatenation");
            Require(Run("Join", {Value::Byte(2), Value::Number(3)}).AsNumber() == 5, "byte arithmetic");
            Require(Run("Caught").AsString() == "boom", "handler");
        }
        for (unsigned Batch = 0; Batch < 3; ++Batch)
        {
            for (unsigned I = 0; I < 600; ++I)
            {
                auto Suffix = std::to_string(Batch * 600 + I);
                Require(Run("Join", {Value::String("key"), Value::String(Suffix)}).AsString() == "key" + Suffix,
                        "unique short concat");
            }
            Machine.CollectGarbage();
            Require(Run("Join", {Value::String("one"), Value::String("two")}).AsString() == "onetwo",
                    "short concat after wrapper sweep");
        }
        const auto BeforeSlices = Machine.GetGcStatistics().CollectionCount;
        Require(Run("SliceStress").AsNumber() == 512, "live slice receiver or sibling lost during GC");
        Require(Machine.GetGcStatistics().CollectionCount > BeforeSlices, "slice stress did not collect");
        Require(Run("Stress").AsNumber() == 512, "GC, array or field update");
        Require(Machine.GetGcStatistics().CollectionCount > 0, "GC was never triggered");
        auto Error = Value::Error("passed through");
        Require(Run("Join", {Error, Value::Number(1)}).Equals(Error), "raised operand identity");
        auto Uncaught = Run("Fail");
        Require(Uncaught.IsError() && Machine.GetErrorLocation(Uncaught).has_value(), "missing fault source");
    }
}

void CheckNumbers(const CompiledProgram& Program)
{
    Vm Off(Program.Program), Native(Program.Program);
    Off.SetJitMode(JitMode::Off);
    Native.SetJitMode(JitMode::Eager);
    double Values[] = {-0., 0., -1., 3., INFINITY, -INFINITY, NAN};
    Require(!Program.Initialize(Native).IsError(), "numeric fixture initializer");
    for (double A : Values)
        for (double B : Values)
        {
            for (auto Name : {"Divide", "Math", "Less", "Same", "Different", "Inclusive", "PhiExit"})
            {
                const auto Id = Program.Functions.at(Name);
                std::vector<Value> Args{Value::Number(A), Value::Number(B)};
                auto Left = Off.Run(Id, Args), Right = Native.Run(Id, Args);
                bool Same = Left.GetType() == ValueType::Number && Right.GetType() == ValueType::Number
                                ? std::bit_cast<uint64_t>(Left.AsNumber()) == std::bit_cast<uint64_t>(Right.AsNumber())
                                : Left.Equals(Right);
                Require(Same, Name);
            }
        }
    for (auto Args : std::initializer_list<std::array<double, 3>>{
             {4, 3, 12}, {4, 0.5, 5}, {-0., 2, -1}, {2, -0., 1}, {9007199254740991., 4, 9007199254740991.}})
    {
        std::vector<Value> Actual{Value::Number(Args[0]), Value::Number(Args[1]), Value::Number(Args[2])};
        auto Id = Program.Functions.at("StrideEnd");
        auto Want = Off.Run(Id, Actual).AsNumber();
        Require(std::bit_cast<uint64_t>(Want) == std::bit_cast<uint64_t>(Native.Run(Id, Actual).AsNumber()),
                "inexact stride, last addition or signed zero");
    }
    const auto& Fn = FunctionObject::FromObject(Native.GetGlobal("PhiExit").AsObject())->Runtime;
    std::vector<VmValue> Slots(Fn.RegisterCount);
    Slots[0] = VmValue::FromNumber(INFINITY);
    Slots[1] = VmValue::FromNumber(0);
    FeatherNativeActivation Activation{nullptr, 0};
    Require(Fn.Sites.Native != nullptr, "numeric join was not compiled");
    auto Pc = Fn.Sites.Native->Entry(Slots.data(), &Activation, 0);
    auto Fault = Fn.Body->Code.at(Pc);
    Require((Fault.Code == Op::Div || (Fault.Code == Op::NumBin && Fault.Flags == unsigned(Op::Div))) &&
                Slots[2].Bits == UINT64_C(0x7ff8000000000000),
            "numeric phi cold PC or canonical NaN bits");
}

void CheckLeafCalls(const CompiledProgram& Program)
{
    Vm Machine(Program.Program);
    Machine.SetJitMode(JitMode::Eager);
    Require(!Program.Initialize(Machine).IsError(), "leaf call initializer");
    auto Run = [&](const char* Name, std::vector<Value> Args)
    {
        return Machine.Run(Program.Functions.at(Name), Args);
    };
    auto MayCollect = [&](const char* Name)
    {
        auto* Fn = FunctionObject::FromObject(Machine.GetGlobal(Name).AsObject())->Runtime.Sites.Native;
        Require(Fn && Fn->DirectEntry, "missing direct entry");
        return Fn->MayCollect;
    };
    auto Receiver = Run("MakeOffset", {});
    Require(Run("Walk", {Receiver, Value::Number(8)}).AsNumber() == 45 && !MayCollect("Walk"),
            "non-collecting recursion with a live receiver needs no root span");
    Require(Run("RecurSlice", {Value::String("test"), Value::Number(2)}).AsString() == "st" && MayCollect("RecurSlice"),
            "recursive string allocation lost its GC roots");
    auto Pair = Machine.GetGlobal("Pair");
    for (unsigned N = 0; N < 3; ++N)
    {
        Require(Run("ApplyGlobal", {}).AsNumber() == 27, "global call arguments");
        Require(Run("ApplyValue", {Pair}).AsNumber() == 27, "dynamic call arguments");
        Require(Run("ApplyField", {Pair}).AsNumber() == 27, "callable field omits self");
        Require(Run("ApplyMethod", {}).AsNumber() == 32, "method prepends self");
    }
    auto First = Machine.AddToRoot(Run("NewPicker", {}));
    auto Second = Machine.AddToRoot(Run("NewOtherPicker", {}));
    auto CheckVirtual = [&](const char* Name, bool Proven)
    {
        auto Choose = [&](const Value& Receiver)
        {
            return Run(Name, {Receiver, Value::Number(5)}).AsNumber();
        };
        // Let auto JIT see only the base implementation before the override
        // appears. Both receivers must still reach the native direct entry.
        if (Proven)
        {
            Machine.SetJitMode(JitMode::Auto);
            for (unsigned I = 0; I < Jit::HotThreshold; ++I)
                Require(Choose(First.Get()) == 11, "single-target virtual warmup");
            Machine.SetJitMode(JitMode::Eager);
        }
        Require(Choose(First.Get()) == 11 && Choose(Second.Get()) == 21, "virtual call warmup");
        auto& Caller = FunctionObject::FromObject(Machine.GetGlobal(Name).AsObject())->Runtime;
        auto Site = std::ranges::find(Caller.Body->Code, Op::CallVirtual, &Instruction::Code);
        Require(Site != Caller.Body->Code.end() && bool(Site->Flags & Instruction::ArgumentsProven) == Proven,
                "unexpected virtual call argument proof");
        auto& Cache = Caller.MethodCache.at(Site - Caller.Body->Code.begin());
        auto& Worker = Cache.Entries[0].Target.NativeBox()->Script->Sites.Native;
        Require(Worker && Worker->DirectEntry, "override did not compile");
        auto* Original = Worker;
        Jit::NativeFunction Override = *Original;
        Override.DirectEntry = reinterpret_cast<const void*>(+[](FeatherNativeActivation*, uint32_t, uint64_t, uint64_t)
                                                             { return VmValue::FromNumber(30).Bits; });
        Worker = &Override;
        auto Chosen = Choose(Second.Get());
        Worker = Original;
        Require(Chosen == 31 && Choose(First.Get()) == 11, "virtual call missed the cached direct entry");
    };
    CheckVirtual("ChooseValue", false);
    CheckVirtual("ScoreValue", true);
    auto Closure = Machine.AddToRoot(Run("Capture", {Value::Number(7), Value::Number(11)}));
    auto Zero = Machine.AddToRoot(Run("CaptureZero", {Value::Number(42)}));
    auto Nested = Machine.AddToRoot(Run("CaptureNested", {Value::Number(41)}));
    Machine.CollectGarbage();
    Require(Run("InvokeZero", {Nested.Get()}).AsNumber() == 42, "escaping closure lost a nested capture");
    Require(Run("InvokeZero", {Zero.Get()}).AsNumber() == 42, "capture without arguments");
    Require(Run("Invoke", {Closure.Get(), Value::Number(2)}).AsNumber() == 43, "captures and stack arguments");
    Require(std::isinf(Run("Invoke", {Closure.Get(), Value::Number(0)}).AsNumber()), "closure division exit");
    Require(Run("Invoke", {Closure.Get(), Value::Number(-1)}).IsError(), "throw from captured worker");
    auto& Target = CallablePrototype(Closure.Get().AsObject())->Runtime;
    Require(Target.Sites.Native && Target.Sites.Native->DirectEntry, "missing captured worker");
    // Distinguish direct dispatch from an equivalent result through the VM.
    auto* Saved = Target.Sites.Native;
    Jit::NativeFunction Probe = *Saved;
    Probe.DirectEntry = reinterpret_cast<const void*>(
        +[](FeatherNativeActivation*, uint32_t, uint64_t, uint64_t, uint64_t, uint64_t Callable)
        { return VmValue::FromNumber(VmValue{Callable}.IsNativeObject() ? 123 : 0).Bits; });
    Target.Sites.Native = &Probe;
    auto Probed = Run("Invoke", {Closure.Get(), Value::Number(2)});
    Probe.Constants = nullptr; // Same signature id in a different module must not authorize a direct call.
    auto Mismatch = Run("Invoke", {Closure.Get(), Value::Number(2)});
    Target.Sites.Native = Saved;
    Require(Probed.AsNumber() == 123, "dynamic invocation missed its direct worker");
    Require(Mismatch.AsNumber() == 43, "indirect call ignored the worker's module binding");
    Machine.SetGlobal("pairTarget", Machine.GetGlobal("WithDefault"));
    Require(Run("ApplyMutable", {}).AsNumber() == 34 && Run("ApplyGlobal", {}).AsNumber() == 27,
            "rebound target and default argument");
    Vm Reference(Program.Program);
    Reference.SetJitMode(JitMode::Off);
    auto Recover = Program.Functions.at("Recover");
    for (auto D : {0., 2., 3., double(NAN)})
    {
        auto Args = std::vector<Value>{Value::Number(D)};
        auto Expected = Reference.Run(Recover, Args);
        Require(std::bit_cast<uint64_t>(Expected.AsNumber()) ==
                    std::bit_cast<uint64_t>(Machine.Run(Recover, Args).AsNumber()),
                "resident values on division exit");
    }
}

void CheckNativeExit()
{
    // Test the machine-code boundary directly. A VM-only result assertion
    // would also pass if every instruction simply took its cold exit.
    auto Owner = std::make_shared<Module>();
    auto Body = std::make_shared<FunctionPrototype>();
    Body->ReturnType = "dynamic";
    Body->MaxRegisters = Body->LocalCount = Body->ParameterCount = 3;
    Body->ParameterTypes.assign(3, "dynamic");
    Body->Defaults.resize(3);
    Builder Code;
    Code.ABC(Op::Mul, 0, 0, 1);
    Code.ABC(Op::Div, 1, 0, 2);
    Code.ABC(Op::Return, 1);
    Body->Code = std::move(Code).Finish();
    auto Id = Owner->AddFunction(Body);
    Owner->Validate();
    FunctionObject Function(Owner->FreezeModule(), Id, true);
    bool Pending = false;
    auto Backend = Jit::CreateX64Backend();
    auto Native = Backend->Compile(Function.Runtime, &Pending, 65536);
    Require(Native != nullptr, "numeric SSA compilation");
    VmValue R[]{VmValue::FromNumber(0), VmValue::FromNumber(-INFINITY), VmValue::FromNumber(0)};
    FeatherNativeActivation State{nullptr, 1};
    Require(Native->Entry(R, &State, 0) == 1, "division exit PC");
    Require(R[0].Bits == VmValue::FromNumber(NAN).Bits && R[1].AsNumber() == -INFINITY,
            "canonical NaN and pre-division destination at exit");
    R[0] = VmValue::FromNumber(2);
    R[1] = VmValue::FromNumber(5);
    R[2] = VmValue::FromNumber(2);
    Require(Native->Entry(R, &State, 0) == 2 && R[1].AsNumber() == 5, "numeric SSA completes natively");
}

void CheckHelperLiveness()
{
    // Every partial sum is live across a native NumericBinary helper call.
    auto Owner = std::make_shared<Module>();
    auto Body = std::make_shared<FunctionPrototype>();
    Body->ReturnType = "number";
    Body->LocalCount = Body->ParameterCount = 2;
    Body->MaxRegisters = 27;
    Body->ParameterTypes = {"number", "number"};
    Body->Defaults.resize(2);
    Builder Code;
    unsigned Expected = 0, Last = 7;
    for (unsigned R = 2; R <= 25; ++R)
    {
        Code.ABC(Op::Add, R, R - 1, 0);
        Last += 3;
        Expected += Last;
    }
    Code.ABC(Op::Mod, 26, 25, 1);
    for (unsigned R = 2; R <= 25; ++R)
        Code.ABC(Op::Add, 26, 26, R);
    Code.ABC(Op::Return, 26);
    Body->Code = std::move(Code).Finish();
    auto Id = Owner->AddFunction(Body);
    Owner->Validate();
    FunctionObject Function(Owner->FreezeModule(), Id, true);
    bool Pending = false;
    auto Backend = Jit::CreateX64Backend();
    auto Native = Backend->Compile(Function.Runtime, &Pending, 1u << 20);
    Require(bool(Native), "cross-helper pressure compilation");
    std::vector<VmValue> R(27, VmValue::Null());
    R[0] = VmValue::FromNumber(3);
    R[1] = VmValue::FromNumber(7);
    FeatherNativeActivation State{nullptr, 1};
    Require(Native->Entry(R.data(), &State, 0) == Body->Code.size() - 1 && R[26].AsNumber() == Expected + Last % 7,
            "native register or spill corrupted across helper call");
}

void CheckNativeOsr()
{
    auto Owner = std::make_shared<Module>();
    auto Body = std::make_shared<FunctionPrototype>();
    Body->ReturnType = "dynamic";
    Body->MaxRegisters = Body->LocalCount = Body->ParameterCount = 3;
    Body->ParameterTypes.assign(3, "dynamic");
    Body->Defaults.resize(3);
    Builder Code;
    Code.ABC(Op::Move, 0, 1);
    Code.ABC(Op::Add, 0, 0, 1);
    Code.ABC(Op::BranchLess, 0, 2, uint16_t(-2));
    Code.ABC(Op::Return, 0);
    Body->Code = std::move(Code).Finish();
    auto Id = Owner->AddFunction(Body);
    Owner->Validate();
    FunctionObject Function(Owner->FreezeModule(), Id, true);
    bool Pending = false;
    auto Backend = Jit::CreateX64Backend();
    auto Native = Backend->Compile(Function.Runtime, &Pending, 65536);
    Require(bool(Native), "OSR fixture compilation");
    FeatherNativeActivation State{nullptr, 1};
    VmValue R[]{VmValue::FromNumber(7), VmValue::FromNumber(2), VmValue::FromNumber(10)};
    Require(Native->Entry(R, &State, 2) == 2 && R[0].AsNumber() == 7, "reject non-entry PC without side effects");
    Require(Native->Entry(R, &State, 1) == 3 && R[0].AsNumber() == 11,
            "checked OSR used preheader or lost its incoming value");
}

void CheckFusedInstructions()
{
    auto Module = std::make_shared<Feather::Module>();
    auto AddFunction = [&](Builder Code)
    {
        auto Body = std::make_shared<FunctionPrototype>();
        Body->ReturnType = "dynamic";
        Body->LocalCount = Body->ParameterCount = 2;
        Body->ParameterTypes.assign(2, "dynamic");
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
    for (auto Mode : {JitMode::Off, JitMode::Auto, JitMode::Eager})
    {
        Vm Machine(Module);
        Machine.SetJitMode(Mode);
        auto* Array = Machine.CreateArray();
        Array->AppendArray(Value::Number(17));
        auto Root = Machine.AddToRoot(Value::FromScript(Array));
        if (Mode == JitMode::Eager)
        {
            auto Point = Machine.AddToRoot(Value::FromScript(Machine.CreateScriptObject()));
            for (auto Name : {"x", "y"})
                Point.Get().AsScriptObject()->SetRaw(Value::String(Name), Value::Number(0));
            Require(Machine.Run(Write, {Point.Get(), Value::Number(3)}).AsNumber() == 3, "nonlinear mutator warmup");
            Require(Machine.Run(Write, {Point.Get(), Value::Number(4)}).AsNumber() == 4 &&
                        Point.Get().AsScriptObject()->GetRaw(Value::String("y"))->AsNumber() == 4,
                    "backward edge after store");
        }
        for (unsigned I = 0; I < 36; ++I)
        {
            Require(Machine.Run(Min, {Value::Number(4), Value::Number(-2)}).AsNumber() == -2, "numeric minimum");
            Require(std::signbit(Machine.Run(Min, {Value::Number(-0.), Value::Number(0.)}).AsNumber()),
                    "minimum signed zero");
            Require(Machine.Run(Min, {Value::Number(1), Value::Number(NAN)}).AsNumber() == 1, "unordered minimum");
            Require(Machine.Run(Read, {Root.Get(), Value::Number(1)}).AsNumber() == 17, "negative index offset");
        }
        Require(Machine.Run(Read, {Root.Get(), Value::Byte(1)}).AsNumber() == 17, "byte index offset");
        Require(Machine.Run(Read, {Root.Get(), Value::Number(0)}).IsError(), "offset underflow");
    }
}

void CheckStorage(const CompiledProgram& Program)
{
    for (auto Mode : {JitMode::Off, JitMode::Auto, JitMode::Eager})
    {
        Vm Machine(Program.Program);
        Machine.SetJitMode(Mode);
        const auto Read = Program.Functions.at("Read"), Write = Program.Functions.at("Write");
        auto* Array = Machine.CreateArray();
        auto Root = Machine.AddToRoot(Value::FromScript(Array));
        for (unsigned I = 0; I < 128; ++I)
        {
            Array->AppendArray(Value::Number(I));
            auto Args = std::vector<Value>{Root.Get(), Value::Number(I)};
            Require(Machine.Run(Read, Args).AsNumber() == I, "relocated array backing");
            Args.push_back(Value::Number(I + 10));
            Require(Machine.Run(Write, Args).AsNumber() == I + 10, "indexed overwrite");
        }
        Require(Array->RemoveArrayAt(0), "array shrink");
        for (double Key : {-1., 0.5, 127., 1e150, double(INFINITY), double(NAN)})
        {
            Require(Machine.Run(Read, {Root.Get(), Value::Number(Key)}).IsError(), "invalid index accepted");
        }
        Require(Machine.Run(Read, {Root.Get(), Value::Number(-0.)}).AsNumber() == 11, "signed zero index");
        auto* Object = Machine.CreateScriptObject();
        auto Held = Machine.AddToRoot(Value::FromScript(Object));
        auto Field = Program.Functions.at("Field");
        for (unsigned I = 0; I < 96; ++I)
        {
            Object->SetRaw(Value::String("n"), Value::Number(I));
            Object->SetRaw(Value::String("k" + std::to_string(I)), Value::Number(I));
            Require(Machine.Run(Field, {Held.Get()}).AsNumber() == I, "shape transition or dictionary");
        }
    }
}

void CheckDebugger(const CompiledProgram& Program)
{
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
    try
    {
        Budget.Run(Id);
    }
    catch (const std::runtime_error& Error)
    {
        Require(std::string_view(Error.what()) == "VM instruction budget exceeded", "instruction limit");
        return;
    }
    throw std::runtime_error("native execution bypassed instruction limit");
}
} // namespace

int RunJitTests(int Count, char** Args)
{
    try
    {
        const auto* Abi = FeatherGetRuntimeAbi();
        Require(Abi->Version == FeatherRuntimeAbiVersion && Abi->StructSize == sizeof(*Abi) && Abi->StepState &&
                    Abi->ResumeDirect,
                "runtime ABI");
        // A hash match must never stand in for content equality.
        VmString Left(2, "ax", 42);
        VmString Right(2, "ay", 42);
        auto L = VmValue::FromString(&Left), R = VmValue::FromString(&Right);
        Require(!L.Equals(R) && !Abi->EqualStringBytes(L.Bits, R.Bits), "string hash collision");
        auto Program = Compile(R"(
            def Loop() { var n = 0; var sum = 0; while (n < 1000) { sum = sum + n; n = n + 1; } return sum; }
            def Fib(n:number):number { if (n < 2) { return n; } return Fib(n - 1) + Fib(n - 2); }
            def RecurSlice(s:string,n:number):string {
                if (n == 0) { return s; }
                return RecurSlice(s.Substring(1), n - 1);
            }
            def Join(a:dynamic,b:dynamic):dynamic {
                if (a is string) { return (a as string) + (b as string); }
                return (a as number) + (b as number);
            }
            def Pair(a:number,b:number) { return a * 10 + b; }
            def WithDefault(a:number,b:number,c = 7) { return a * 10 + b + c; }
            var pairTarget = Pair;
            def ApplyMutable() { return pairTarget(2,7); }
            def Capture(a:number,b:number) {
                return @[a,b](x:number,y:number,z:number):number {
                    if (z < 0) { throw Error("closure failure"); }
                    return a*x + b*y + 14/z;
                };
            }
            def CaptureZero(a:number) { return @[a]():number { return a; }; }
            def CaptureNested(n:number) {
                var a = [n];
                var inner = @[a]():number { return a[0]; };
                return @[inner]():number { return inner() + 1; };
            }
            def InvokeZero(f:()->number):number { return f(); }
            def Invoke(f:(number,number,number)->number,z:number):number { return f(2,2,z); }
            def ApplyGlobal() { return Pair(2,7); }
            def ApplyValue(f:(number,number)->number) { return f(2,7); }
            def ApplyField(f:(number,number)->number) { var holder = object(); holder.fn = f; return (holder.fn as (number,number)->number)(2,7); }
            class Offset { var n = 5; def Pair(a:number,b:number) { return this.n + a * 10 + b; } }
            def MakeOffset():Offset { return Offset(); }
            def Walk(c:Offset,n:number):number {
                if (n == 0) { return c.n; }
                return Walk(c,n-1) + c.n;
            }
            def ApplyMethod() { var target = Offset(); return target.Pair(2,7); }
            class Picker<T> {
                def Choose(x:T):number { return 10; }
                def Score(x:number):number { return 10; }
            }
            class OtherPicker<T> extend Picker<T> {
                override def Choose(x:T):number { return 20; }
                override def Score(x:number):number { return 20; }
            }
            // More same-name targets in the module than entries in a call site's cache.
            class A1 { def Choose(x:number):number { return 1; } def Score(x:number):number { return 1; } }
            class A2 { def Choose(x:number):number { return 2; } def Score(x:number):number { return 2; } }
            class A3 { def Choose(x:number):number { return 3; } def Score(x:number):number { return 3; } }
            def NewPicker():Picker<number> { return Picker<number>(); }
            def NewOtherPicker():Picker<number> { return OtherPicker<number>(); }
            def ChooseValue(p:Picker<number>, x:number):number { return p.Choose(x) + 1; }
            def ScoreValue(p:Picker<number>, x:number):number { return p.Score(x) + 1; }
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
            def Divide(a:number,b:number) { return a / b; }
            def PhiExit(a:number,b:number):number {
                var x=a*b;
                if (a<=b) { x=a-b; }
                return x + x/b;
            }
            def StrideEnd(j:number,s:number,limit:number):number {
                while(j<=limit) { j=j+s; }
                return j;
            }
            def Math(a:number,b:number) { return -(a * b - a) + b; }
            def Less(a:number,b:number) { if (a < b) { return true; } return false; }
            def Same(a:number,b:number) { return a == b; }
            def Different(a:number,b:number) { if (a != b) { return true; } return false; }
            def Inclusive(a:number,b:number) { return a <= b; }
            def Read(a:Array,k:number):dynamic { return a[k]; }
            def Write(a:Array,k:number,v:dynamic):dynamic { a[k] = v; return a[k]; }
            def Field(a:object):dynamic { return a.n; }
            def Fail() { throw Error("boom"); }
            def Caught() { try { Fail(); } catch (e) { return e.message; } return ""; }
            class Box { var count: number = 0; }
            def SliceStress():number {
                var total = 0;
                for (var i=0; i<512; i+=1) {
                    var live = [i+1];
                    var a = [0,i];
                    var b = a.Slice(1).Slice(0);
                    total += live[0] - b[0];
                }
                return total;
            }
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
                return (a[0] as Box).count;
            }
        )");
        CheckLeafCalls(Program);
        CheckModes(Program);
        CheckNumbers(Program);
        CheckStorage(Program);
        if (Count != 2)
            throw std::runtime_error("missing native guard fixture");
        auto Guards = NativeGuardFixture(Args[1]);
        CheckObjectPool(Guards);
#if defined(_MSC_VER) && defined(_DEBUG)
        _CrtMemState Before{}, After{}, Difference{};
        _CrtMemCheckpoint(&Before);
        CheckObjectPool(Guards);
        _CrtMemCheckpoint(&After);
        Require(!_CrtMemDifference(&Difference, &Before, &After), "VM teardown leaked debug heap allocations");
#endif
        Vm GuardVm(Guards.Program, 48);
        RegisterGuardFixtureImports(GuardVm);
        GuardVm.SetJitMode(JitMode::Eager);
        Require(!Guards.Initialize(GuardVm).IsError(), "guard fixture initializer");
        auto RunNative =
            [](const FunctionRuntime& F, uint32_t Pc, VmValue* Slots, VmValue& Result, bool Pending = false)
        {
            Require(F.Sites.Native != nullptr, "missing compiled JIT function");
            FeatherNativeActivation State{nullptr, 0};
            auto Backend = Pending ? Jit::CreateX64Backend() : nullptr;
            auto Polled = Backend ? Backend->Compile(F, &Pending, SIZE_MAX) : nullptr;
            Require(!Pending || Polled, "compile with a pending GC poll");
            auto Exit = (Pending ? Polled.get() : F.Sites.Native)->Entry(Slots, &State, Pc);
            if (F.Code[Exit].Code == Op::Return)
                Result = Slots[F.Code[Exit].A];
            return Exit;
        };
        TestFastNative(GuardVm,
                       [](const FunctionRuntime& F, VmValue& Returned, VmValue* Slots)
                       {
                           FeatherNativeActivation Activation{nullptr, 8};
                           auto Exit = F.Sites.Native->Entry(Slots, &Activation, 0);
                           if (Exit < F.Body->Code.size() && F.Code[Exit].Code == Op::Return)
                               Returned = Slots[F.Code[Exit].A];
                           return Exit;
                       });
        TestLayoutGuards(GuardVm, RunNative);
        CheckRegisterAllocation(FunctionObject::FromObject(GuardVm.GetGlobal("WideExit").AsObject())->Runtime);
        Vm Interpreter(Guards.Program);
        RegisterGuardFixtureImports(Interpreter);
        Interpreter.SetJitMode(JitMode::Off);
        Require(!Guards.Initialize(Interpreter).IsError(), "interpreter initializer");
        TestNumericAndBufferOperations(GuardVm, Interpreter);
        TestCallableValues(GuardVm);
        TestCallableValues(Interpreter);
        TestScalarCalls(GuardVm, Interpreter);
        GuardVm.CollectGarbage();
        auto BeforeArray = GuardVm.GetGcStatistics().TotalAllocatedScriptObjects;
        Require(GuardVm.Call(GuardVm.GetGlobal("ScalarArray"), {Value::Number(5), Value::Number(7)}).AsNumber() == 19 &&
                    GuardVm.GetGcStatistics().TotalAllocatedScriptObjects == BeforeArray,
                "private scalar array");
        auto Observe = [](const FunctionRuntime& F, uint32_t Pc, auto Test)
        {
            static Jit::NativeEntry Original;
            auto* Saved = F.Sites.Native;
            Jit::NativeFunction Instrumented = *Saved;
            static uint32_t Observed;
            Observed = Pc;
            Original = Instrumented.Entry;
            Instrumented.Entry = [](VmValue* R, FeatherNativeActivation* A, uint32_t At)
            {
                auto Enter = [&]
                {
                    return Original(R, A, At);
                };
                return At == Observed ? NativeFrameProbe::Run(A, Enter) : Enter();
            };
            F.Sites.Native = &Instrumented;
            Test();
            F.Sites.Native = Saved;
        };
        {
            Vm Generational(Guards.Program);
            RegisterGuardFixtureImports(Generational);
            Generational.SetJitMode(JitMode::Eager);
            Require(!Guards.Initialize(Generational).IsError(), "GC fixture initializer");
            TestGenerationalStores(Generational, nullptr);
            TestGenerationalStores(Interpreter, nullptr);
        }
        TestOpenObjectGuard(GuardVm, Observe);
        TestSiteOperations(GuardVm, Observe, false);
        auto Cell = GuardVm.AddToRoot(GuardVm.Call(GuardVm.GetGlobal("MakePoint")));
        Require(GuardVm.Call(GuardVm.GetGlobal("AliasCells"), {Cell.Get(), Cell.Get(), Value::Number(7)}).AsNumber() ==
                    8,
                "aliased field store");
        auto Snapshot = GuardVm.GetGlobal("SnapshotCallback");
        GuardVm.Call(Snapshot, {Value::Number(7)});
        GuardVm.CollectGarbage();
        const auto Registry = GuardVm.GetGcStatistics().NativeRegistryEntries;
        for (unsigned I = 0; I < 16; ++I)
            Require(GuardVm.Call(Snapshot, {Value::Number(7)}).AsNumber() == 35, "JIT capture snapshot");
        Require(GuardVm.GetGcStatistics().NativeRegistryEntries == Registry, "JIT allocated a non-escaping callback");
        TestNativeFrames(GuardVm, Interpreter, Observe);
        CheckNativeExit();
        CheckNativeOsr();
        CheckHelperLiveness();
        CheckFusedInstructions();
        CheckDebugger(Program);
        return 0;
    }
    catch (const std::exception& Error)
    {
        std::cerr << Error.what() << '\n';
        return 1;
    }
}
