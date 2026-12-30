#include <Feather/Import.h>
#include "../src/Aot/FncLoader.h"
#include "../src/Aot/Cpu.h"
#include "../src/Codegen/ObjectLayout.h"
#include "NativeGuards.hpp"
#include "NativeGuardFixture.hpp"
#include <Feather/NativeClass.h>
#include <bit>
#include <cmath>
#include <iostream>

using namespace Feather;

namespace
{
void Check(bool Ok, const char* Message)
{
    if (!Ok)
        throw std::runtime_error(Message);
}
#if FEATHER_ENABLE_DEBUGGER
struct Trace final : VmDebugController
{
    std::vector<size_t> Sites;

    void OnSafePoint(const VmDebugContext& C) override
    {
        Sites.push_back(C.GetFrame(0, false).Pc);
    }

    void OnError(const VmDebugContext&, const Value&, DebugErrorOrigin) override
    {
    }

    void OnExecutionFinished(bool) override
    {
    }
};
#endif
FeatherAotEntry Original;
unsigned Entries;

uint32_t Count(const FeatherRuntimeAbi* Abi, const Codegen::SiteView* Sites, void* R, const bool* Pending,
               FeatherNativeActivation* Activation, const void* Constants, uint32_t Pc)
{
    ++Entries;
    return Original(Abi, Sites, R, Pending, Activation, Constants, Pc);
}

// Count transitions on the real native ABI, including nested fastcc workers.
struct WorkerProbe
{
    static inline FeatherAotEntry Entry;
    static inline unsigned Exits, Steps, FrameSteps, Closures, ParameterChecks, ArrayCalls;
    static inline const VmValue* ModuleConstants;
    static inline bool ForceCollection;

    static uint32_t Run(const FeatherRuntimeAbi* Abi, const Codegen::SiteView* Sites, void* R, const bool* Pending,
                        FeatherNativeActivation* A, const void* Constants, uint32_t Pc)
    {
        ModuleConstants = static_cast<const VmValue*>(Constants);
        auto Hooks = *Abi;
        Hooks.AcceptsParameter =
            [](FeatherNativeActivation* A, uint32_t F, uint32_t Index, uint64_t Bits, uint64_t First, const void* Box)
        {
            ++ParameterChecks;
            return FeatherGetRuntimeAbi()->AcceptsParameter(A, F, Index, Bits, First, Box);
        };
        Hooks.BeginDirectExit = [](FeatherNativeActivation* A, uint32_t F, uint32_t Pc, const void* Box)
        {
            ++Exits;
            return FeatherGetRuntimeAbi()->BeginDirectExit(A, F, Pc, Box);
        };
        Hooks.ArrayOp = [](uint32_t Method, uint64_t Self, uint64_t First, uint64_t Second)
        {
            ++ArrayCalls;
            return FeatherGetRuntimeAbi()->ArrayOp(Method, Self, First, Second);
        };
        Hooks.WorkerOp = [](FeatherNativeActivation* A, uint32_t F, uint32_t Pc, const void* Env,
                            const uint64_t* Inputs, uint32_t Hint)
        {
            ++Steps;
            if (ForceCollection && ModuleConstants[F].NativeBox()->Script->Code[Pc].Code == Op::NewObject)
            {
                auto& Machine = A->Context->Machine;
                auto Threshold = Machine.GetGcStatistics().NextCollectionObjectCount;
                while (Machine.GetScriptObjectCount() < Threshold)
                    Machine.CreateScriptObject();
                ForceCollection = false;
            }
            return FeatherGetRuntimeAbi()->WorkerOp(A, F, Pc, Env, Inputs, Hint);
        };
        Hooks.StepState = [](FeatherNativeActivation* A, uint32_t Pc, const uint64_t* Roots, uint32_t Count,
                             uint32_t Poll, uint32_t* Next)
        {
            ++FrameSteps;
            return FeatherGetRuntimeAbi()->StepState(A, Pc, Roots, Count, Poll, Next);
        };
        Hooks.MaterializeClosure = [](FeatherNativeActivation* A, uint32_t F, const uint64_t* Inputs, const void* Env)
        {
            ++Closures;
            return FeatherGetRuntimeAbi()->MaterializeClosure(A, F, Inputs, Env);
        };
        return Entry(&Hooks, Sites, R, Pending, A, Constants, Pc);
    }

    static Value Call(Vm& Machine, const char* Name, std::vector<Value> Args = {})
    {
        auto Function = Machine.GetGlobal(Name);
        auto& Fn = FunctionObject::FromObject(Function.AsObject())->Runtime;
        Entry = std::exchange(Fn.AotEntry, Run);
        Exits = Steps = FrameSteps = Closures = ParameterChecks = ArrayCalls = 0;
        auto Result = Machine.Call(Function, Args);
        Fn.AotEntry = Entry;
        return Result;
    }
};

void TestWorkers(Vm& Machine, Vm& Reference)
{
    {
        auto A =
            Machine.AddToRoot(Value::FromScript(Machine.CreateArray(Machine.PrimitiveDescriptor(ValueType::Number))));
        auto Length = WorkerProbe::Call(Machine, "ResizeNumberArray", {A.Get(), Value::Number(9)});
        Check(Length.AsNumber() == 9 && WorkerProbe::ArrayCalls == 2 && !WorkerProbe::Steps &&
                  !WorkerProbe::FrameSteps && !WorkerProbe::Exits,
              "non-collecting array operations used a generic worker or materialized the frame");
    }
    const auto Hot = Machine.GetGlobal("ScalarLoop");
    const std::vector<Value> Size{Value::Number(1000)};
    const auto Interpreted = Reference.GetGcStatistics().TotalAllocatedScriptObjects;
    const auto Expected = Reference.Call(Reference.GetGlobal("ScalarLoop"), Size).AsNumber();
    Check(Reference.GetGcStatistics().TotalAllocatedScriptObjects - Interpreted == 1000, "allocation control loop");
    Check(Expected == 502500 && Machine.Call(Hot, Size).AsNumber() == Expected,
          "scalarized field defaults or constructor");
    Machine.CollectGarbage();
    const auto Allocations = Machine.GetGcStatistics().TotalAllocatedScriptObjects;
    Check(WorkerProbe::Call(Machine, "ScalarLoop", Size).AsNumber() == Expected &&
              Machine.GetGcStatistics().TotalAllocatedScriptObjects == Allocations && !WorkerProbe::Exits,
          "scalar loop allocated a script object or left its native worker");
    Check(Machine.Call(Machine.GetGlobal("FreshScalarCall"), {Value::Number(7)}).AsNumber() == 12,
          "wrong exact method across inlined base parameter");
    auto ScalarResult = [&](const char* Name, std::vector<Value> Args, double ExpectedResult)
    {
        auto Before = Machine.GetGcStatistics().TotalAllocatedScriptObjects;
        auto Actual = WorkerProbe::Call(Machine, Name, Args);
        Check(Actual.AsNumber() == ExpectedResult && !WorkerProbe::Exits &&
                  Machine.GetGcStatistics().TotalAllocatedScriptObjects == Before,
              Name);
    };
    ScalarResult("ScalarDiamond", {Value::Bool(true), Value::Number(7)}, 11);
    ScalarResult("ScalarDiamond", {Value::Bool(false), Value::Number(7)}, 13);
    ScalarResult("ScalarCarriedField", {Value::Number(0)}, 1);
    ScalarResult("ScalarCarriedField", {Value::Number(8)}, 9);
    ScalarResult("ScalarArray", {Value::Number(5), Value::Number(7)}, 19);
    ScalarResult("ScalarPair", {Value::Number(5)}, 17);
    auto Point = Machine.AddToRoot(Machine.Call(Machine.GetGlobal("ScalarEscapeBranch"), {Value::Bool(true), Value{}}));
    Check(Machine.Call(Machine.GetGlobal("ScalarEscapeBranch"), {Value::Bool(false), Point.Get()}).AsObject() ==
              Point.Get().AsObject(),
          "branch lost object identity");
    Check(Machine.Call(Machine.GetGlobal("ScalarObjectPhi"), {Value::Number(2), Point.Get()}).AsNumber() == 38,
          "loop-carried object identity");
    Check(Machine.Call(Machine.GetGlobal("ScalarCatch"), {Value::String("bad")}).AsNumber() == 8,
          "failed store lost private object at catch");
    auto Recovery = Machine.GetGlobal("ScalarRecoveryOnly");
    Check(Machine.Call(Recovery, {Value::Number(2)}).AsNumber() == 10 &&
              Machine.Call(Recovery, {Value::String("bad")}).IsError(),
          "cast recovery with a live local object");
    auto BeforeRecord = Machine.GetGcStatistics().TotalAllocatedScriptObjects;
    Check(WorkerProbe::Call(Machine, "ScalarReference", {Point.Get(), Value::String("written")}).AsString() ==
                  "written" &&
              Point.Get().AsScriptObject()->GetRaw(Value::String("x"))->AsNumber() == 11 &&
              Machine.GetGcStatistics().TotalAllocatedScriptObjects == BeforeRecord,
          "reference or string field not forwarded");
    auto Replay = Machine.GetGlobal("ScalarReplay");
    Check(Machine.Call(Replay, {Point.Get(), Value{}, Value::Bool(false)}).AsNumber() == 6 &&
              Point.Get().AsScriptObject()->GetRaw(Value::String("x"))->AsNumber() == 14,
          "speculative miss on untaken branch");
    Check(Machine.Call(Replay, {Point.Get(), Value{}, Value::Bool(true)}).IsError() &&
              Point.Get().AsScriptObject()->GetRaw(Value::String("x"))->AsNumber() == 17,
          "replayed a committed store");
    auto Observe = [&](const char* Name, std::vector<Value> Args = {})
    {
        Machine.Call(Machine.GetGlobal(Name), Args); // Fill global binding sites.
        return WorkerProbe::Call(Machine, Name, std::move(Args));
    };
    auto Indirect = [&](Value Input)
    {
        return WorkerProbe::Call(Machine, "IndirectArgument", {Machine.GetGlobal("InspectScalarBase"), Input});
    };
    auto Base = Machine.AddToRoot(Machine.Call(Machine.GetGlobal("MakeScalarBase"), {}));
    Check(Indirect(Base.Get()).AsNumber() == 42 && !WorkerProbe::ParameterChecks && !WorkerProbe::FrameSteps &&
              !WorkerProbe::Exits,
          "exact argument needed a helper");
    Check(Indirect(Point.Get()).AsNumber() == 42 && !WorkerProbe::ParameterChecks && !WorkerProbe::FrameSteps &&
              !WorkerProbe::Exits,
          "positive subtype witness was not reused");
    Check(Indirect(Value{}).AsNumber() == 1 && !WorkerProbe::ParameterChecks && !WorkerProbe::Exits &&
              !WorkerProbe::FrameSteps,
          "nullable class argument lost its signature proof");
    Check(Observe("VirtualArgument", {Point.Get(), Value{}}).AsNumber() == 42 && !WorkerProbe::ParameterChecks &&
              !WorkerProbe::Exits && !WorkerProbe::FrameSteps,
          "virtual override lost the verified argument proof");
    Check(
        WorkerProbe::Call(Machine, "UncheckedArgument", {Machine.GetGlobal("InspectScalarBase"), Value{}}).AsNumber() ==
                0 &&
            WorkerProbe::ParameterChecks,
        "dynamic argument incorrectly inherited a signature proof");
    auto Other = Machine.AddToRoot(Machine.Call(Machine.GetGlobal("MakeDynamicCell"), {}));
    Check(Indirect(Other.Get()).IsError(), "unrelated object passed a cached parameter check");
    Check(Observe("DefaultWorkerCaller").AsNumber() == 8 && !WorkerProbe::Exits && !WorkerProbe::FrameSteps &&
              !WorkerProbe::Steps,
          "default worker left native code");
    Check(Observe("ReflectDefaultCaller").AsNumber() == 14, "lost omitted argument count or value");
    Check(Observe("SnapshotCallback", {Value::Number(7)}).AsNumber() == 35 && !WorkerProbe::Exits &&
              !WorkerProbe::FrameSteps && !WorkerProbe::Steps && !WorkerProbe::Closures,
          "literal callback allocation or snapshot");
    for (auto Name : {"DefaultFaultCaller", "FaultCallback"})
    {
        std::vector<Value> Args{Value::FromObject(std::make_shared<ErrorObject>("worker fault"))};
        auto A = Reference.Call(Reference.GetGlobal(Name), Args), B = Observe(Name, Args);
        Check(A.IsError() && B.IsError() &&
                  Machine.GetErrorLocation(B).value().ByteOffset == Reference.GetErrorLocation(A).value().ByteOffset,
              "callback or default argument fault PC");
    }
    Observe("RootedCallback", {Value::Number(7)});
    Machine.CollectGarbage();
    auto Collections = Machine.GetGcStatistics().CollectionCount;
    WorkerProbe::ForceCollection = true;
    Check(WorkerProbe::Call(Machine, "RootedCallback", {Value::Number(7)}).AsNumber() == 35 &&
              !WorkerProbe::ForceCollection && Machine.GetGcStatistics().CollectionCount > Collections &&
              !WorkerProbe::Closures,
          "virtual capture across a collecting worker helper");
    auto NewCell = [&](const char* Name)
    {
        return Machine.AddToRoot(Machine.Call(Machine.GetGlobal(Name), {}));
    };
    auto Byte = NewCell("ByteCell"), Bool = NewCell("BoolCell");
    Observe("WorkerClosureCaller", {Byte.Get(), Value::Byte(8)});
    auto Escaped =
        Machine.AddToRoot(WorkerProbe::Call(Machine, "WorkerClosureCaller", {Bool.Get(), Value::Bool(true)}));
    Check(!WorkerProbe::Exits && !WorkerProbe::FrameSteps && WorkerProbe::Steps >= 2 &&
              Bool.Get().AsScriptObject()->GetRaw(Value::String("right"))->AsBool(),
          "worker failed to continue after field cache miss and escaping closure");
    Machine.CollectGarbage();
    Check(Machine.Call(Escaped.Get(), {Value::Number(3)}).AsNumber() == 10, "escaping closure lifetime");
    Check(WorkerProbe::Call(Machine, "WorkerClosureCaller", {Bool.Get(), Value::Byte(1)}).IsError() &&
              Bool.Get().AsScriptObject()->GetRaw(Value::String("right"))->AsBool(),
          "failed worker store committed");
}

void Test(const std::filesystem::path& File, const char* Symbols)
{
    auto Loaded = Aot::NativeImage::Load(File);
    const auto& OriginalDescriptor = Aot::ImageLoader::Descriptor(*Loaded);
    auto Runtime = FeatherGetRuntimeAbi();
    FeatherAotHeader Header{Aot::Magic,
                            Aot::FormatVersion,
                            Aot::CurrentTarget(),
                            Runtime->Version,
                            Runtime->StructSize,
                            1,
                            1,
                            &OriginalDescriptor,
                            NativeObjectLayout::Fingerprint()};
    auto WrongLayout = Header;
    WrongLayout.Layout ^= 1;
    bool Rejected = false;
    try
    {
        Aot::ImageLoader::Open(&WrongLayout, {});
    }
    catch (const std::runtime_error&)
    {
        Rejected = true;
    }
    Check(Rejected, "accepted incompatible object layout");
    for (auto Field : {&FeatherAotHeader::Magic, &FeatherAotHeader::Version, &FeatherAotHeader::Target,
                       &FeatherAotHeader::AbiVersion, &FeatherAotHeader::AbiSize})
    {
        auto Incompatible = Header;
        if (Field == &FeatherAotHeader::Version)
            --Incompatible.Version;
        else
            ++(Incompatible.*Field);
        try
        {
            Aot::ImageLoader::Open(&Incompatible, {});
        }
        catch (const std::runtime_error&)
        {
            continue;
        }
        throw std::runtime_error("accepted incompatible native descriptor");
    }
    for (uint32_t Level : {0u, Aot::HostIsaLevel() + 1, UINT32_MAX})
    {
        auto Invalid = Header;
        Invalid.IsaLevel = Level;
        try
        {
            Aot::ImageLoader::Open(&Invalid, {});
        }
        catch (const std::runtime_error&)
        {
            continue;
        }
        throw std::runtime_error("accepted invalid x86-64 ISA level");
    }
    auto Loop = Loaded->Program.Functions.at("Loop");
    auto Descriptor = OriginalDescriptor;
    for (uint32_t BadFlags : {2u, Descriptor.Flags ^ Aot::FncFlagHasBytecode})
    {
        auto Invalid = Descriptor;
        Invalid.Flags = BadFlags;
        auto BadHeader = Header;
        BadHeader.Modules = &Invalid;
        bool FlagRejected = false;
        try
        {
            Aot::ImageLoader::Open(&BadHeader, {});
        }
        catch (const std::runtime_error&)
        {
            FlagRejected = true;
        }
        Check(FlagRejected, "accepted invalid .fnc bytecode flags");
    }
    std::ifstream Input(Symbols, std::ios::binary);
    std::vector<uint8_t> DebugInfo(std::istreambuf_iterator<char>(Input), {});
    Descriptor.Symbols = DebugInfo.data();
    Descriptor.SymbolSize = static_cast<uint32_t>(DebugInfo.size());
    Descriptor.Reserved = ""; // A module may carry a non-null pointer in this unused slot.
    std::vector<FeatherAotFunction> Table(Descriptor.Functions, Descriptor.Functions + Descriptor.FunctionCount);
    for (auto& F : Table)
        if (F.Constant == Loop)
        {
            Original = F.Entry;
            F.Entry = Count;
        }
    Descriptor.Functions = Table.data();
    Header.Modules = &Descriptor;
    auto Image = Aot::ImageLoader::Open(&Header, {});
    const auto& Program = Image->Program;
    Vm Reference(Program.Program, 48), Machine(Program.Program, 48);
    Reference.SetJitMode(JitMode::Off);
    Machine.SetJitMode(JitMode::Off);
    Image->Bind(Machine);
    RegisterGuardFixtureImports(Machine);
    RegisterGuardFixtureImports(Reference);
    Check(!Program.Initialize(Reference).IsError() && !Program.Initialize(Machine).IsError(), "initializer");
    auto Compare = [&](const char* Name, std::vector<Value> Inputs = {})
    {
        auto Index = Program.Functions.at(Name);
        auto A = Reference.Run(Index, Inputs), B = Machine.Run(Index, Inputs);
        if (A.GetType() == ValueType::Number)
            Check(B.GetType() == ValueType::Number &&
                      std::bit_cast<uint64_t>(A.AsNumber()) == std::bit_cast<uint64_t>(B.AsNumber()),
                  Name);
        else
            Check(A.Equals(B), Name);
    };
    Image->Bind(Machine);
    TestWorkers(Machine, Reference);
    TestFastNative(Reference);
    TestFastNative(Machine,
                   [](const FunctionRuntime& F, VmValue& Returned, VmValue* Slots)
                   {
                       bool Pending = false;
                       FeatherNativeActivation Activation{nullptr, 8};
                       auto Exit = F.AotEntry(FeatherGetRuntimeAbi(), &F.Sites, Slots, &Pending, &Activation,
                                              F.Constants, 0);
                       Returned = VmValue{Activation.ReturnValue};
                       return Exit;
                   });
    TestNumericAndBufferOperations(Machine, Reference);
    Compare("Recover", {Value::Number(2)});
    Compare("Recover", {Value::Number(NAN)});
    auto Point = Machine.AddToRoot(Machine.Call(Machine.GetGlobal("MakePoint"), {}));
    auto Commit = Machine.GetGlobal("CommitThenDivide");
    auto RunCommit = [&](double D)
    {
        return Machine.Call(Commit, {Point.Get(), Value::Number(D)});
    };
    Check(RunCommit(1).AsNumber() == 4, "cold field fill");
    Check(RunCommit(1).AsNumber() == 6, "second field fill");
    auto CaptureExit = [&](Value Target, std::vector<Value> Args, std::vector<VmValue>& Captured)
    {
        auto& Fn = FunctionObject::FromObject(Target.AsObject())->Runtime;
        static FeatherAotEntry Saved;
        static std::vector<VmValue>* Out;
        static uint32_t SlotCount;
        static uint32_t ExitPc;
        Saved = Fn.AotEntry;
        Out = &Captured;
        SlotCount = Fn.RegisterCount;
        ExitPc = UINT32_MAX;
        Fn.AotEntry = [](const FeatherRuntimeAbi* Abi, const Codegen::SiteView* Sites, void* Registers,
                         const bool* Pending, FeatherNativeActivation* A, const void* Constants, uint32_t Pc)
        {
            auto Result = Saved(Abi, Sites, Registers, Pending, A, Constants, Pc);
            if (ExitPc == UINT32_MAX)
            {
                ExitPc = Result;
                auto* Base = static_cast<const VmValue*>(Registers);
                Out->assign(Base, Base + SlotCount);
            }
            return Result;
        };
        Machine.Call(Target, std::move(Args));
        Fn.AotEntry = Saved;
        return ExitPc;
    };
    auto& F = FunctionObject::FromObject(Commit.AsObject())->Runtime;
    std::vector<VmValue> Slots;
    auto Exit = CaptureExit(Commit, {Point.Get(), Value::Number(0)}, Slots);
    Check((Exit == FEATHER_NATIVE_RETURN_EXIT ||
           (Exit < F.Body->Code.size() &&
            (F.Code[Exit].Code == Op::Return ||
             (IsNumericInstruction(F.Code[Exit], Op::Div) && Slots[F.Code[Exit].BC.B].AsNumber() == 8)))) &&
              Point.Get().AsScriptObject()->GetRaw(Value::String("x"))->AsNumber() == 4,
          "committed field or numerator lost on division exit");
    auto WideFn = Machine.GetGlobal("WideExit");
    const auto& Wide = FunctionObject::FromObject(WideFn.AsObject())->Runtime;
    std::vector<VmValue> WideSlots;
    auto WidePc = CaptureExit(WideFn, std::vector<Value>(Wide.Body->ParameterCount, Value::Number(0)), WideSlots);
    Check(WidePc == FEATHER_NATIVE_RETURN_EXIT ||
              (WidePc < Wide.Body->Code.size() &&
               (Wide.Code[WidePc].Code == Op::Return || IsNumericInstruction(Wide.Code[WidePc], Op::Div))),
          "wide deopt PC");
    if (WidePc < Wide.Body->Code.size() && IsNumericInstruction(Wide.Code[WidePc], Op::Div))
        for (unsigned J = 0; J < 12; ++J)
            Check(WideSlots[J].AsNumber() == J + 1, "wide deopt local");
    Compare("WideExit", std::vector<Value>(Wide.Body->ParameterCount, Value::Number(0)));
    auto Observe = [](const FunctionRuntime& F, uint32_t Site, auto Test)
    {
        static FeatherAotEntry Saved;
        static uint32_t Observed;
        Saved = F.AotEntry;
        Observed = Site;
        F.AotEntry = [](const FeatherRuntimeAbi* Abi, const Codegen::SiteView* Sites, void* Registers,
                        const bool* Pending, FeatherNativeActivation* A, const void* Constants, uint32_t Pc)
        {
            auto Enter = [&]
            {
                return Saved(Abi, Sites, Registers, Pending, A, Constants, Pc);
            };
            return Pc == Observed ? NativeFrameProbe::Run(A, Enter) : Enter();
        };
        Test();
        F.AotEntry = Saved;
    };
    {
        Vm Generational(Program.Program);
        Generational.SetJitMode(JitMode::Off);
        Image->Bind(Generational);
        RegisterGuardFixtureImports(Generational);
        Check(!Program.Initialize(Generational).IsError(), "GC fixture initializer");
        TestGenerationalStores(Generational, nullptr);
    }
    for (auto Name : {"ParseScalar", "ParseWith", "TailParse"})
    {
        const auto& Fn = FunctionObject::FromObject(Machine.GetGlobal(Name).AsObject())->Runtime;
        auto Parse = [&](Vm& M, const char* Text)
        {
            auto Target = M.GetTypeModule();
            if (std::string_view(Name) == "ParseWith")
            {
                Target = Target.AsNativeObject()->GetMember(Value::String("Number"));
                Target = Target.AsNativeObject()->GetMember(Value::String("Parse"));
            }
            return M.Call(M.GetGlobal(Name), {Target, Value::String(Text)});
        };
        auto Warm = Parse(Machine, "17");
        if (Warm.IsError())
            throw std::runtime_error(std::string(Name) + " " +
                                     static_cast<ErrorObject*>(Warm.AsObject())->GetMessage());
        Check(Warm.AsNumber() == 17, "warm native parser");
        const bool Collect = std::string_view(Name) == "ParseWith";
        NativeFrameProbe::CollectAtEntry = Collect;
        Observe(Fn, 0, [&] { Check(Parse(Machine, "23").AsNumber() == 23, "native parser result"); });
        NativeFrameProbe::CollectAtEntry = false;
        Check(!Collect || NativeFrameProbe::Collected, "native call did not service GC with its arguments rooted");
        Check(NativeFrameProbe::Exit == FEATHER_NATIVE_RETURN_EXIT ||
                  (NativeFrameProbe::Exit < Fn.Body->Code.size() && Fn.Code[NativeFrameProbe::Exit].Code == Op::Return),
              "native parser did not reach return");
        auto Expected = Parse(Reference, "?");
        Value Actual;
        Observe(Fn, 0, [&] { Actual = Parse(Machine, "?"); });
#ifndef FEATHER_TYPE_CONTRACTS
        if (std::string_view(Name) == "TailParse")
            Check((NativeFrameProbe::Exit == FEATHER_NATIVE_ERROR_EXIT && NativeFrameProbe::Fault.empty()) ||
                      (NativeFrameProbe::Fault.size() == 1 && NativeFrameProbe::Fault.front().first == "ParseScalar"),
                  "sibling tail exit reconstructed a discarded caller");
#endif
        Check(Expected.IsError() && Actual.IsError(), "native parser accepted invalid input");
        Check(Machine.GetErrorLocation(Actual).value().ByteOffset ==
                  Reference.GetErrorLocation(Expected).value().ByteOffset,
              "native parser error location");
    }
    {
        auto& Type = Machine.CreateNativeObjectType<NativeClass<int>>(NativeModuleGuid{{1}}, "Counter");
        Type.Method(
            "ReadValue", {NativeValueType::Number, {}}, [&](NativeCallFrame& Call)
            { return Value::Number(Type.Get(Call.Receiver())); }, NativeCallMode::Replayable);
        auto Receiver = Machine.AddToRoot(Type.New(41));
        auto Read = Machine.GetGlobal("ReadNative");
        auto& Fn = FunctionObject::FromObject(Read.AsObject())->Runtime;
        Check(Machine.Call(Read, {Receiver.Get()}).AsNumber() == 41, "warm native class method");
        Observe(Fn, 0, [&] { Check(Machine.Call(Read, {Receiver.Get()}).AsNumber() == 41, "native receiver"); });
        Check(NativeFrameProbe::Exit == FEATHER_NATIVE_RETURN_EXIT ||
                  (NativeFrameProbe::Exit < Fn.Body->Code.size() && Fn.Code[NativeFrameProbe::Exit].Code == Op::Return),
              "cached native class method did not reach return");
    }
    {
        auto Empty = Machine.AddToRoot(Machine.Call(Machine.GetGlobal("EmptyBoolArray"), {}));
        // Fill the initial buffer so the next append must exercise the growth miss.
        constexpr size_t Count = 64;
        Empty.Get().AsScriptObject()->SetArrayLength(Count);
        auto Append = Machine.GetGlobal("AppendBool");
        const auto& Fn = FunctionObject::FromObject(Append.AsObject())->Runtime;
        static FeatherAotEntry Saved;
        static unsigned Misses;
        Saved = Fn.AotEntry;
        Misses = 0;
        Fn.AotEntry = [](const FeatherRuntimeAbi* Abi, const Codegen::SiteView* Sites, void* Slots, const bool* Pending,
                         FeatherNativeActivation* A, const void* Constants, uint32_t Pc)
        {
            auto WithMiss = *Abi;
            WithMiss.TryGrowArray = [](FeatherNativeActivation*, uint64_t) -> uint32_t
            {
                ++Misses;
                return 0;
            };
            return Saved(&WithMiss, Sites, Slots, Pending, A, Constants, Pc);
        };
        auto Result = Machine.Call(Append, {Empty.Get(), Value::Bool(true)});
        Fn.AotEntry = Saved;
        auto* Array = Empty.Get().AsScriptObject();
        Check(Misses == 1 && !Result.IsError() && Array->GetArrayLength() == Count + 1 &&
                  Array->GetArrayElement(Count).AsBool(),
              "failed native growth must replay the append once");
    }
    TestCallableValues(Machine);
    const auto& CallValue = FunctionObject::FromObject(Machine.GetGlobal("CallValue").AsObject())->Runtime;
    auto WarmedWorker = [&](Value Fn, Value Argument)
    {
        auto Invoke = [&]
        {
            return Machine.Call(Machine.GetGlobal("CallValue"), {Fn, Argument});
        };
        Check(!Invoke().IsError(), "worker warmup");
        Value Result;
        NativeFrameProbe::Exit = FEATHER_NATIVE_TRANSFER;
        Observe(CallValue, 0, [&] { Result = Invoke(); });
        Check(NativeFrameProbe::Exit == FEATHER_NATIVE_RETURN_EXIT ||
                  (NativeFrameProbe::Exit < CallValue.Body->Code.size() &&
                   CallValue.Code[NativeFrameProbe::Exit].Code == Op::Return),
              "warmed callable transferred out of the native caller");
        return Result;
    };
    auto Sixth = Machine.AddToRoot(Machine.Call(Machine.GetGlobal("MakeSixth")));
    Check(WarmedWorker(Machine.GetGlobal("ReadPick"), Sixth.Get()).AsNumber() == 16,
          "runtime PIC target with six overrides");
    auto Allocator = Machine.AddToRoot(Machine.Call(Machine.GetGlobal("NumberAllocator")));
    Check(WarmedWorker(Allocator.Get(), Value::Number(5)).AsScriptObject()->GetArrayElement(0).AsNumber() == 5,
          "allocation in a bound closure worker");
    auto Offset = Machine.AddToRoot(Machine.Call(Machine.GetGlobal("MakeOffset"), {Value::Number(1)}));
    for (auto Fn : {Machine.GetGlobal("PlusOne"), Offset.Get()})
    {
        Observe(CallValue, 0,
                [&]
                {
                    auto Result = Machine.Call(Machine.GetGlobal("CallValue"), {Fn, Value::Number(2)});
                    Check(Result.AsNumber() == 3, "leaf worker result");
                });
        Check(NativeFrameProbe::Exit == FEATHER_NATIVE_RETURN_EXIT ||
                  (NativeFrameProbe::Exit < CallValue.Body->Code.size() &&
                   CallValue.Code[NativeFrameProbe::Exit].Code == Op::Return),
              "leaf function value left native code at the call");
    }
    {
        auto Slice = Machine.AddToRoot(Machine.Call(Machine.GetGlobal("MakeSlicingClosure"), {Value::Number(19)}));
        static FeatherAotEntry Saved;
        static bool RootedCollection;
        Saved = CallValue.AotEntry;
        CallValue.AotEntry = [](const FeatherRuntimeAbi* Abi, const Codegen::SiteView* Sites, void* Slots,
                                const bool* Flag, FeatherNativeActivation* A, const void* Constants, uint32_t Pc)
        {
            auto Probe = *Abi;
            Probe.Substring =
                [](FeatherNativeActivation* A, uint64_t Self, uint64_t Start, uint64_t Length, uint32_t HasLength)
            {
                auto& Vm = A->Context->Machine;
                const auto Before = Vm.GetGcStatistics();
                while (Vm.GetScriptObjectCount() < Before.NextCollectionObjectCount)
                    Vm.CreateScriptObject();
                auto Result = FeatherGetRuntimeAbi()->Substring(A, Self, Start, Length, HasLength);
                RootedCollection =
                    A->Roots && A->Roots->Parent && Before.CollectionCount < Vm.GetGcStatistics().CollectionCount;
                return Result;
            };
            return Saved(&Probe, Sites, Slots, Flag, A, Constants, Pc);
        };
        auto Result = Machine.Call(Machine.GetGlobal("CallValue"), {Slice.Get(), Value::String("abcd")});
        CallValue.AotEntry = Saved;
        Check(RootedCollection && Result.AsNumber() == 22, "collection inside a capturing worker");
    }
    {
        auto MakeThrower = [](Vm& Vm, const Value& State)
        {
            return Vm.AddToRoot(Vm.Call(Vm.GetGlobal("MakeThrowingClosure"), {State}));
        };
        auto State = Machine.AddToRoot(Machine.Call(Machine.GetGlobal("NumberCell")));
        auto RefState = Reference.AddToRoot(Reference.Call(Reference.GetGlobal("NumberCell")));
        auto Fn = MakeThrower(Machine, State.Get()), RefFn = MakeThrower(Reference, RefState.Get());
        auto Invoke = [](Vm& Vm, const char* Name, const Value& Fn)
        {
            return Vm.Call(Vm.GetGlobal(Name), {Fn, Value::Number(2)});
        };
        auto Expected = Invoke(Reference, "CallValue", RefFn.Get());
        Value Actual;
        Observe(CallValue, 0, [&] { Actual = Invoke(Machine, "CallValue", Fn.Get()); });
        auto* Body = &ClosureObject::FromObject(Fn.Get().AsObject())->Function->GetBody();
        const auto ThrowPc = std::ranges::find(Body->Code, Op::Throw, &Instruction::Code) - Body->Code.begin();
        Check(Actual.IsError() && Expected.IsError() &&
                  Machine.GetErrorLocation(Actual).value().ByteOffset ==
                      Reference.GetErrorLocation(Expected).value().ByteOffset,
              "closure throw origin");
        const auto CallPc =
            std::ranges::find(CallValue.Body->Code, Op::Call, &Instruction::Code) - CallValue.Body->Code.begin();
        Check((NativeFrameProbe::Exit == FEATHER_NATIVE_ERROR_EXIT && NativeFrameProbe::Fault.empty()) ||
                  NativeFrameProbe::Fault ==
                      FrameTrace{{Body->DebugName, size_t(ThrowPc)}, {CallValue.Body->DebugName, size_t(CallPc)}},
              "closure logical frames");
        Check(Invoke(Machine, "CatchValue", Fn.Get()).AsString() == "closure failure" &&
                  State.Get().AsScriptObject()->GetArrayElement(0).AsNumber() == 4,
              "closure recovery or repeated store");
    }
    TestOpenObjectGuard(Machine, Observe);
    TestSiteOperations(Machine, Observe, false);
    TestNativeFrames(Machine, Reference, Observe);
    auto Open = Point.Get();
    auto SetX = [&](double X)
    {
        Open.AsScriptObject()->SetRaw(Value::String("x"), Value::Number(X));
    };
    for (unsigned J = 0; J < 3; ++J)
    {
        SetX(3);
        Check(Machine.Call(Machine.GetGlobal("AliasCells"), {Open, Open, Value::Number(7)}).AsNumber() == 10,
              "field alias");
        Check(Machine.Call(Machine.GetGlobal("AcrossIndex"), {Open, Value::String("x"), Value::Number(2)}).AsNumber() ==
                  9,
              "index alias");
        Check(Machine.Call(Machine.GetGlobal("AcrossCall"), {Open}).AsNumber() == 14, "call invalidation");
        SetX(5);
        Check(Machine.Call(Machine.GetGlobal("AcrossAliasedCall"), {Open, Open}).AsNumber() == 16, "aliased call");
    }
    Compare("Loop");
    Check(Entries > 0, "AOT entry never executed");
    Compare("Fib", {Value::Number(10)});
    for (bool Start : {false, true})
        for (double N : {0., 13., 40.})
            Compare("Toggle", {Value::Number(N), Value::Bool(Start)});
    Compare("Caught");
    Compare("CastConvert");
    Compare("Apply", {Value::Number(5)});
    Reference.SetGlobal("twiceTarget", Reference.GetGlobal("Triple"));
    Machine.SetGlobal("twiceTarget", Machine.GetGlobal("Triple"));
    Compare("Apply", {Value::Number(5)});
    Check(Machine.Run(Program.Functions.at("Apply"), {Value::Number(5)}).AsNumber() == 10, "fixed leaf target");
    Compare("ApplyMutable", {Value::Number(5)});
    Check(Machine.Run(Program.Functions.at("ApplyMutable"), {Value::Number(5)}).AsNumber() == 15,
          "rebound leaf target");
    Compare("Stress");
    Check(Machine.GetGcStatistics().CollectionCount > 0, "GC stress did not collect");
    Compare("Add", {Value::Byte(7), Value::Number(5)});
    Compare("Add", {Value::String("feath"), Value::String("er")});
    for (double A : {-0., 0., -2., double(NAN), double(INFINITY)})
        for (double B : {-0., 1., double(NAN)})
            Compare("Divide", {Value::Number(A), Value::Number(B)});
    auto Fail = Program.Functions.at("Fail");
    auto Error = Machine.Run(Fail);
    auto Source = Machine.GetErrorLocation(Error);
    auto ReferenceSite = Reference.GetErrorLocation(Reference.Run(Fail));
    Check(Error.IsError() && Source && ReferenceSite && Source->ByteOffset == ReferenceSite->ByteOffset, "throw site");
    auto Before = Entries;
#if FEATHER_ENABLE_DEBUGGER
    auto NativeTrace = std::make_shared<Trace>(), InterpreterTrace = std::make_shared<Trace>();
    Machine.SetDebugController(NativeTrace);
    Reference.SetDebugController(InterpreterTrace);
    Compare("Loop");
    Check(!NativeTrace->Sites.empty() && NativeTrace->Sites == InterpreterTrace->Sites && Entries == Before,
          "debug fallback");
#endif

    Vm Limited(Program.Program, 48, 12);
    Image->Bind(Limited);
    try
    {
        Limited.Run(Loop);
    }
    catch (const std::runtime_error& E)
    {
        Check(Entries == Before && std::string_view(E.what()) == "VM instruction budget exceeded", "budget fallback");
        return;
    }
    throw std::runtime_error("budget did not expire");
}
void TestPureBytecodeFree(const std::filesystem::path& PureFile, const std::filesystem::path& KeepFile,
                          const char* Symbols)
{
    auto Loaded = Aot::NativeImage::Load(PureFile);
    Check(Loaded->Program.Program->BytecodeStripped, "default .fnc should be bytecode-stripped");
    Check(std::filesystem::file_size(PureFile) < std::filesystem::file_size(KeepFile),
          "bytecode-free .fnc should be smaller than --keep-bytecode .fnc");
    for (const auto& C : Loaded->Program.Program->Constants)
    {
        if (C.Type == Constant::Kind::Function)
            Check(C.Function->Code.empty() && C.Function->OriginalInstructionCount > 0,
                  "stripped .fnc retained bytecode or lost instruction count");
    }
    const auto& OriginalDescriptor = Aot::ImageLoader::Descriptor(*Loaded);
    auto Runtime = FeatherGetRuntimeAbi();
    auto Descriptor = OriginalDescriptor;
    std::ifstream Input(Symbols, std::ios::binary);
    std::vector<uint8_t> DebugInfo(std::istreambuf_iterator<char>(Input), {});
    Descriptor.Symbols = DebugInfo.data();
    Descriptor.SymbolSize = static_cast<uint32_t>(DebugInfo.size());
    FeatherAotHeader Header{Aot::Magic,
                            Aot::FormatVersion,
                            Aot::CurrentTarget(),
                            Runtime->Version,
                            Runtime->StructSize,
                            1,
                            1,
                            &Descriptor,
                            NativeObjectLayout::Fingerprint()};
    auto Image = Aot::ImageLoader::Open(&Header, {});
    const auto& Program = Image->Program;

    // Build an interpreter reference from the --keep-bytecode image (with symbols attached for error offset checks).
    auto KeepLoaded = Aot::NativeImage::Load(KeepFile);
    auto KeepDescriptor = Aot::ImageLoader::Descriptor(*KeepLoaded);
    KeepDescriptor.Symbols = DebugInfo.data();
    KeepDescriptor.SymbolSize = static_cast<uint32_t>(DebugInfo.size());
    FeatherAotHeader KeepHeader{Aot::Magic,
                                Aot::FormatVersion,
                                Aot::CurrentTarget(),
                                Runtime->Version,
                                Runtime->StructSize,
                                1,
                                1,
                                &KeepDescriptor,
                                NativeObjectLayout::Fingerprint()};
    auto KeepImage = Aot::ImageLoader::Open(&KeepHeader, {});
    Vm Reference(KeepImage->Program.Program, 48);
    Reference.SetJitMode(JitMode::Off);
    RegisterGuardFixtureImports(Reference);
    Check(!KeepImage->Program.Initialize(Reference).IsError(), "reference initializer");

    Vm PureVm(Program.Program, 48);
    PureVm.SetJitMode(JitMode::Off);
    Image->Bind(PureVm);
    RegisterGuardFixtureImports(PureVm);
    Check(!Program.Initialize(PureVm).IsError(), "pure initializer");

    auto Compare = [&](const char* Name, std::vector<Value> Inputs = {})
    {
        auto Index = Program.Functions.at(Name);
        auto A = Reference.Run(Index, Inputs), B = PureVm.Run(Index, Inputs);
        if (A.GetType() == ValueType::Number)
            Check(B.GetType() == ValueType::Number &&
                      std::bit_cast<uint64_t>(A.AsNumber()) == std::bit_cast<uint64_t>(B.AsNumber()),
                  Name);
        else
            Check(A.Equals(B), Name);
    };
    Compare("Loop");
    Compare("Fib", {Value::Number(10)});
    for (bool Start : {false, true})
        for (double N : {0., 13., 40.})
            Compare("Toggle", {Value::Number(N), Value::Bool(Start)});
    Compare("Caught");
    Compare("CastConvert");
    Compare("Apply", {Value::Number(5)});
    Compare("ApplyMutable", {Value::Number(5)});
    Compare("Stress");
    Compare("Add", {Value::Byte(7), Value::Number(5)});
    Compare("Add", {Value::String("feath"), Value::String("er")});
    for (double A : {-0., 0., -2., double(NAN), double(INFINITY)})
        for (double B : {-0., 1., double(NAN)})
            Compare("Divide", {Value::Number(A), Value::Number(B)});
    Compare("ScalarLoop", {Value::Number(1000)});
    Compare("ScalarDiamond", {Value::Bool(true), Value::Number(7)});
    Compare("ScalarDiamond", {Value::Bool(false), Value::Number(7)});
    Compare("ScalarArray", {Value::Number(5), Value::Number(7)});
    Compare("ScalarCatch", {Value::String("bad")});
    Compare("ScalarRecoveryOnly", {Value::Number(2)});
    Check(Reference.Run(Program.Functions.at("ScalarRecoveryOnly"), {Value::String("bad")}).IsError() &&
              PureVm.Run(Program.Functions.at("ScalarRecoveryOnly"), {Value::String("bad")}).IsError(),
          "ScalarRecoveryOnly error");

    auto Fail = Program.Functions.at("Fail");
    auto Error = PureVm.Run(Fail);
    auto Source = PureVm.GetErrorLocation(Error);
    auto ReferenceSite = Reference.GetErrorLocation(Reference.Run(Fail));
    Check(Error.IsError() && Source && ReferenceSite && Source->ByteOffset == ReferenceSite->ByteOffset,
          "pure throw site");

    auto ExpectKeepBytecodeError = [&](auto Fn, const char* What)
    {
        try
        {
            Fn();
        }
        catch (const std::runtime_error& E)
        {
            if (std::string_view(E.what()).find("--keep-bytecode") != std::string_view::npos)
                return;
            throw std::runtime_error(std::string(What) + ": unexpected error: " + E.what());
        }
        throw std::runtime_error(std::string(What) + ": expected --keep-bytecode rejection");
    };

#if FEATHER_ENABLE_DEBUGGER
    auto DebugTrace = std::make_shared<Trace>();
    PureVm.SetDebugController(DebugTrace);
    ExpectKeepBytecodeError([&] { PureVm.Run(Program.Functions.at("Loop")); }, "pure debugger rejection");
    PureVm.SetDebugController({});
#endif
    Vm LimitedPure(Program.Program, 48, 12);
    Image->Bind(LimitedPure);
    ExpectKeepBytecodeError([&] { LimitedPure.Run(Program.Functions.at("Loop")); }, "pure budget rejection");

    Vm UnboundPure(Program.Program);
    ExpectKeepBytecodeError([&] { UnboundPure.Run(Program.Functions.at("Loop")); }, "pure unbound rejection");
}
} // namespace

int RunAotTests(int Count, char** Args)
{
    try
    {
        if (Count == 5 && std::string_view(Args[1]) == "prepare")
        {
            auto Program = NativeGuardFixture(Args[2]);
            auto Write = [](const char* Path, const std::vector<uint8_t>& Data)
            {
                std::ofstream Out(Path, std::ios::binary);
                Out.exceptions(std::ios::badbit | std::ios::failbit);
                Out.write(reinterpret_cast<const char*>(Data.data()), Data.size());
            };
            Write(Args[3], SerializeProgram(Program));
            Write(Args[4], SerializeSymbols(Program));
            return 0;
        }
        if (Count != 3 && Count != 4)
            return 2;
        Test(Args[1], Args[2]);
        if (Count == 4)
            TestPureBytecodeFree(Args[3], Args[1], Args[2]);
        return 0;
    }
    catch (const std::exception& E)
    {
        std::cerr << E.what() << '\n';
        return 1;
    }
}
