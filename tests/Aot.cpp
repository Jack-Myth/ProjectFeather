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
    Descriptor.Reserved = ""; // A v8 module may carry a non-null pointer in this unused slot.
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
    auto Twice = std::ranges::find(Table, Program.Functions.at("Twice"), &FeatherAotFunction::Constant);
    Check(Twice != Table.end() && Twice->Replay, "missing Twice replay entry");
    auto SavedReplay = Twice->Replay;
    Twice->Replay = nullptr;
    Image->Bind(Machine);
    auto& BoundTwice = FunctionObject::FromObject(Machine.GetGlobal("Twice").AsObject())->Runtime;
    Check(!BoundTwice.Sites.Replay && !BoundTwice.Sites.Pure, "stale entry after image rebind");
    Compare("Apply", {Value::Number(5)});
    Twice->Replay = SavedReplay;
    Image->Bind(Machine);
    Compare("Recover", {Value::Number(2)});
    Compare("Recover", {Value::Number(NAN)});
    auto RunNative = [&](const FunctionRuntime& F, uint32_t Pc, VmValue* Slots, VmValue& Result, bool Pending = false) {
        Check(F.AotEntry != nullptr, "missing bound AOT function");
        FeatherNativeActivation Activation{nullptr, 1};
#ifdef FEATHER_TYPE_CONTRACTS
        Activation.DepthBudget = 0;
#endif
        auto Exit = F.AotEntry(Runtime, &F.Sites, Slots, &Pending, &Activation, F.Constants, Pc);
        if (F.Code[Exit].Code == Op::Return) Result = Slots[F.Code[Exit].A];
        return Exit;
    };
    TestNativeGuards(Machine, RunNative);
    TestLayoutGuards(Machine, RunNative);
    TestLoopGuards(Machine, RunNative);
    {
        auto Probed = *Runtime;
        static unsigned HelperCalls;
        Probed.NumericBinary = [](uint64_t L, uint64_t R, uint32_t Op) {
            ++HelperCalls;
            return FeatherGetRuntimeAbi()->NumericBinary(L, R, Op);
        };
        const auto& F = FunctionObject::FromObject(Machine.GetGlobal("BitOrLeaf").AsObject())->Runtime;
        auto Entry = reinterpret_cast<FeatherAotReplay>(F.Sites.Replay);
        Check(F.Sites.Pure && Entry, "missing bitwise pure entry");
        auto Probe = [&](VmValue L, VmValue R, uint64_t Expected, unsigned Calls) {
            std::array<VmValue, Codegen::LeafRegisterLimit> Slots{L, R};
            bool Pending = false;
            HelperCalls = 0;
            Check(Entry(&Probed, &F.Sites, Slots.data(), &Pending, 1) == Expected && HelperCalls == Calls,
                  "bitwise inline or helper path");
        };
        auto Zero = VmValue::FromNumber(0);
        for (double N : {-7., 0., 2147483647.})
            Probe(VmValue::FromNumber(N), Zero, VmValue::FromNumber(N).Bits, 0);
        for (auto R : {VmValue::FromNumber(-2147483648.), VmValue::FromNumber(4294967297.9),
                       VmValue::FromNumber(1.75), VmValue::FromNumber(NAN), VmValue::FromNumber(INFINITY),
                       VmValue::FromByte(3), VmValue::FromBool(false)})
            Probe(Zero, R, Runtime->NumericBinary(Zero.Bits, R.Bits, static_cast<unsigned>(Op::BitOr)), 1);
    }
    const auto& Wide = *Program.Program->Constants[Program.Functions.at("WideExit")].Function;
    Codegen::Analysis WidePlan(Wide, *Program.Program, Codegen::Analysis::PromotionLimit);
    Check(WidePlan.HotRegisters.size() >= 12, "wide fixture must exercise SSA publication");
    TestPureCalls(Machine, Reference, [&](const FunctionRuntime& F, VmValue* Slots, uint32_t Depth, const bool* Pending) {
        Check(F.Sites.Replay && F.Sites.Pure, "missing AOT pure entry");
        auto Entry = reinterpret_cast<FeatherAotReplay>(F.Sites.Replay);
        return Entry(Runtime, &F.Sites, Slots, Pending, Depth);
    });
    auto Observe = [](const FunctionRuntime& F, uint32_t Pc, auto Test) {
        static FeatherAotEntry Saved;
        static uint32_t Site;
        Saved = F.AotEntry;
        Site = Pc;
        F.AotEntry = [](const FeatherRuntimeAbi* Abi, const Codegen::SiteView* Sites, void* Registers,
                        const bool* Pending, FeatherNativeActivation* A, const void* Constants, uint32_t Pc) {
            auto Enter = [&] { return Saved(Abi, Sites, Registers, Pending, A, Constants, Pc); };
            return Pc == Site ? NativeFrameProbe::Run(A, Enter) : Enter();
        };
        Test();
        F.AotEntry = Saved;
    };
    {
        Vm Generational(Program.Program);
        Generational.SetJitMode(JitMode::Off);
        Image->Bind(Generational);
        Check(!Program.Initialize(Generational).IsError(), "GC fixture initializer");
        TestGenerationalStores(Generational, Observe);
    }
    TestSiteOperations(Machine, Observe);
    TestMutatorCalls(Machine, Reference, [&](const FunctionRuntime& F, VmValue* Slots) {
        Check(F.Sites.Replay && !F.Sites.Pure, "missing effectful AOT replay entry");
        bool Pending = false;
        return reinterpret_cast<FeatherAotReplay>(F.Sites.Replay)(Runtime, &F.Sites, Slots, &Pending, 1);
    }, Observe);
    TestNativeFrames(Machine, Reference, Observe);
    Compare("Loop");
    Check(Entries > 0, "AOT entry never executed");
    Compare("Fib", {Value::Number(10)});
    Compare("Caught");
    Compare("Apply", {Value::Number(5)});
    Reference.SetGlobal("Twice", Reference.GetGlobal("Triple"));
    Machine.SetGlobal("Twice", Machine.GetGlobal("Triple"));
    Compare("Apply", {Value::Number(5)});
    Check(Machine.Run(Program.Functions.at("Apply"), {Value::Number(5)}).AsNumber() == 15, "rebound leaf target");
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
