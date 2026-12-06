#include "../src/Aot/FncLoader.h"
#include "NativeGuards.hpp"
#include <bit>
#include <cmath>
#include <iostream>

using namespace Feather;
namespace {
void Check(bool Ok, const char* Message) {
    if (!Ok) throw std::runtime_error(Message);
}
#if FEATHER_ENABLE_DEBUGGER
struct Trace final : VmDebugController {
    std::vector<size_t> Sites;
    void OnSafePoint(const VmDebugContext& C) override { Sites.push_back(C.GetFrame(0, false).Pc); }
    void OnError(const VmDebugContext&, const Value&, DebugErrorOrigin) override {}
    void OnExecutionFinished(bool) override {}
};
#endif
FeatherAotEntry Original;
unsigned Entries;
uint32_t Count(const FeatherRuntimeAbi* Abi, const Codegen::SiteView* Sites, void* R, const bool* Pending,
               FeatherNativeActivation* Activation, const void* Constants, uint32_t Pc) {
    ++Entries;
    return Original(Abi, Sites, R, Pending, Activation, Constants, Pc);
}
void Test(const std::filesystem::path& File) {
    auto Loaded = Aot::NativeImage::Load(File);
    const auto& OriginalDescriptor = Aot::ImageLoader::Descriptor(*Loaded);
    auto Runtime = FeatherGetRuntimeAbi();
    FeatherAotHeader Header{Aot::Magic, Aot::FormatVersion, Aot::CurrentTarget(), Runtime->Version,
                           Runtime->StructSize, 1, &OriginalDescriptor};
    for (auto Field : {&FeatherAotHeader::Magic, &FeatherAotHeader::Version, &FeatherAotHeader::Target,
                       &FeatherAotHeader::AbiVersion, &FeatherAotHeader::AbiSize}) {
        auto Incompatible = Header;
        ++(Incompatible.*Field);
        try { Aot::ImageLoader::Open(&Incompatible, {}); }
        catch (const std::runtime_error&) { continue; }
        throw std::runtime_error("accepted incompatible native descriptor");
    }
    auto Loop = Loaded->Program.Functions.at("Loop");
    auto Descriptor = OriginalDescriptor;
    Descriptor.Reserved = ""; // A module may carry a non-null pointer in this unused slot.
    std::vector<FeatherAotFunction> Table(Descriptor.Functions, Descriptor.Functions + Descriptor.FunctionCount);
    for (auto& F : Table) if (F.Constant == Loop) { Original = F.Entry; F.Entry = Count; }
    Descriptor.Functions = Table.data();
    Header.Modules = &Descriptor;
    auto Image = Aot::ImageLoader::Open(&Header, {});
    const auto& Program = Image->Program;
    Vm Reference(Program.Program, 48), Machine(Program.Program, 48);
    Reference.SetJitMode(JitMode::Off);
    Machine.SetJitMode(JitMode::Off);
    Image->Bind(Machine);
    Check(!Program.Initialize(Reference).IsError() && !Program.Initialize(Machine).IsError(), "initializer");
    auto Compare = [&](const char* Name, std::vector<Value> Inputs = {}) {
        auto Index = Program.Functions.at(Name);
        auto A = Reference.Run(Index, Inputs), B = Machine.Run(Index, Inputs);
        if (A.GetType() == ValueType::Number)
            Check(B.GetType() == ValueType::Number && std::bit_cast<uint64_t>(A.AsNumber()) ==
                std::bit_cast<uint64_t>(B.AsNumber()), Name);
        else Check(A.Equals(B), Name);
    };
    Image->Bind(Machine);
    TestNumericAndBufferOperations(Machine, Reference);
    Compare("Recover", {Value::Number(2)});
    Compare("Recover", {Value::Number(NAN)});
    auto Point = Machine.AddToRoot(Machine.Call(Machine.GetGlobal("MakePoint"), {}));
    auto Commit = Machine.GetGlobal("CommitThenDivide");
    auto RunCommit = [&](double D) { return Machine.Call(Commit, {Point.Get(), Value::Number(D)}); };
    Check(RunCommit(1).AsNumber() == 4, "cold field fill");
    Check(RunCommit(1).AsNumber() == 6, "second field fill");
    auto& F = FunctionObject::FromObject(Commit.AsObject())->Runtime;
    std::vector<VmValue> Slots(F.RegisterCount);
    Slots[0] = Machine.ImportValue(Point.Get());
    Slots[1] = VmValue::FromNumber(0);
    FeatherNativeActivation Activation{nullptr, 8};
    bool Pending = false;
    auto Exit = F.AotEntry(Runtime,&F.Sites,Slots.data(),&Pending,&Activation,F.Constants,0);
    Check(F.Code[Exit].Code == Op::Div && Slots[F.Code[Exit].BC.B].AsNumber() == 8 &&
          Point.Get().AsScriptObject()->GetRaw(Value::String("x"))->AsNumber() == 4,
          "committed field or numerator lost on division exit");
    const auto& Wide = FunctionObject::FromObject(Machine.GetGlobal("WideExit").AsObject())->Runtime;
    std::vector<VmValue> WideSlots(Wide.RegisterCount,VmValue::FromNumber(0));
    auto WidePc = Wide.AotEntry(Runtime,&Wide.Sites,WideSlots.data(),&Pending,&Activation,Wide.Constants,0);
    Check(Wide.Code[WidePc].Code == Op::Div,"wide deopt PC");
    for (unsigned J=0; J<12; ++J) Check(WideSlots[J].AsNumber()==J+1,"wide deopt local");
    auto Observe = [](const FunctionRuntime& F, uint32_t Site, auto Test) {
        static FeatherAotEntry Saved;
        static uint32_t Observed;
        Saved = F.AotEntry;
        Observed = Site;
        F.AotEntry = [](const FeatherRuntimeAbi* Abi, const Codegen::SiteView* Sites, void* Registers,
                        const bool* Pending, FeatherNativeActivation* A, const void* Constants, uint32_t Pc) {
            auto Enter = [&] { return Saved(Abi, Sites, Registers, Pending, A, Constants, Pc); };
            return Pc == Observed ? NativeFrameProbe::Run(A, Enter) : Enter();
        };
        Test();
        F.AotEntry = Saved;
    };
    {
        Vm Generational(Program.Program);
        Generational.SetJitMode(JitMode::Off);
        Image->Bind(Generational);
        Check(!Program.Initialize(Generational).IsError(), "GC fixture initializer");
        TestGenerationalStores(Generational,nullptr);
    }
    TestSiteOperations(Machine,Observe,false);
    TestNativeFrames(Machine,Reference,Observe);
    auto Open = Point.Get();
    auto SetX = [&](double X) { Open.AsScriptObject()->SetRaw(Value::String("x"),Value::Number(X)); };
    for (unsigned J=0; J<3; ++J) {
        SetX(3);
        Check(Machine.Call(Machine.GetGlobal("AliasCells"),{Open,Open,Value::Number(7)}).AsNumber()==10,"field alias");
        Check(Machine.Call(Machine.GetGlobal("AcrossIndex"),{Open,Value::String("x"),Value::Number(2)}).AsNumber()==9,"index alias");
        Check(Machine.Call(Machine.GetGlobal("AcrossCall"),{Open}).AsNumber()==14,"call invalidation");
    }
    Compare("Loop");
    Check(Entries > 0, "AOT entry never executed");
    Compare("Fib", {Value::Number(10)});
    Compare("Caught");
    Compare("Apply", {Value::Number(5)});
    Reference.SetGlobal("twiceTarget", Reference.GetGlobal("Triple"));
    Machine.SetGlobal("twiceTarget", Machine.GetGlobal("Triple"));
    Compare("Apply", {Value::Number(5)});
    Check(Machine.Run(Program.Functions.at("Apply"), {Value::Number(5)}).AsNumber() == 10, "fixed leaf target");
    Compare("ApplyMutable", {Value::Number(5)});
    Check(Machine.Run(Program.Functions.at("ApplyMutable"), {Value::Number(5)}).AsNumber() == 15, "rebound leaf target");
    Compare("Stress");
    Check(Machine.GetGcStatistics().CollectionCount > 0, "GC stress did not collect");
    Compare("Add", {Value::Byte(7), Value::Number(5)});
    Compare("Add", {Value::String("feath"), Value::String("er")});
    for (double A : {-0., 0., -2., double(NAN), double(INFINITY)})
        for (double B : {-0., 1., double(NAN)}) Compare("Divide", {Value::Number(A), Value::Number(B)});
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
    Check(!NativeTrace->Sites.empty() && NativeTrace->Sites == InterpreterTrace->Sites && Entries == Before, "debug fallback");
#endif

    Vm Limited(Program.Program, 48, 12);
    Image->Bind(Limited);
    try { Limited.Run(Loop); }
    catch (const std::runtime_error& E) {
        Check(Entries == Before && std::string_view(E.what()) == "VM instruction budget exceeded", "budget fallback");
        return;
    }
    throw std::runtime_error("budget did not expire");
}
}
int main(int Count, char** Args) {
    try {
        if (Count != 2) return 2;
        Test(Args[1]);
        return 0;
    } catch (const std::exception& E) {
        std::cerr << E.what() << '\n';
        return 1;
    }
}
