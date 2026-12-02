#include "../src/Aot/FncLoader.hpp"
#include <bit>
#include <cmath>
#include <iostream>

using namespace Feather;
namespace {
void Check(bool Ok, const char* Message) {
    if (!Ok) throw std::runtime_error(Message);
}
struct Trace final : VmDebugController {
    std::vector<size_t> Sites;
    void OnSafePoint(const VmDebugContext& C) override { Sites.push_back(C.GetFrame(0, false).Pc); }
    void OnError(const VmDebugContext&, const Value&, DebugErrorOrigin) override {}
    void OnExecutionFinished(bool) override {}
};
FeatherAotEntry Original;
unsigned Entries;
uint32_t Count(const FeatherRuntimeAbi* Abi, FeatherFrame* Frame, void* R, const void* Constants,
               const bool* Pending, uint32_t Pc, uint32_t Depth, const FeatherAotSites* Sites) {
    ++Entries;
    return Original(Abi, Frame, R, Constants, Pending, Pc, Depth, Sites);
}
void Test(const std::filesystem::path& File) {
    auto Bundle = Aot::Bundle::Load(File);
    auto Image = Bundle->Entry();
    auto Runtime = FeatherGetRuntimeAbi();
    FeatherAotBundle Header{Aot::Magic, Aot::FormatVersion, Aot::WindowsX64, Runtime->Version,
                           Runtime->StructSize, 1, Image.Descriptor};
    for (auto Field : {&FeatherAotBundle::Magic, &FeatherAotBundle::Version, &FeatherAotBundle::Target,
                       &FeatherAotBundle::AbiVersion, &FeatherAotBundle::AbiSize}) {
        auto Incompatible = Header;
        ++(Incompatible.*Field);
        try { Aot::Bundle::Open(&Incompatible, Image.Library); }
        catch (const std::runtime_error&) { continue; }
        throw std::runtime_error("accepted incompatible native descriptor");
    }
    const auto& Program = Image.Program;
    auto Loop = Program.Functions.at("Loop");
    auto Descriptor = *Image.Descriptor;
    std::vector<FeatherAotFunction> Table(Descriptor.Functions, Descriptor.Functions + Descriptor.FunctionCount);
    for (auto& F : Table) if (F.Constant == Loop) { Original = F.Entry; F.Entry = Count; }
    Descriptor.Functions = Table.data();
    Image.Descriptor = &Descriptor;
    Vm Reference(Program.Program, 48), Machine(Program.Program, 48);
    Reference.SetJitMode(JitMode::Off);
    Machine.SetJitMode(JitMode::Off);
    Image.Bind(Machine);
    Check(!Program.Initialize(Reference).IsError() && !Program.Initialize(Machine).IsError(), "initializer");
    auto Compare = [&](const char* Name, std::vector<Value> Inputs = {}) {
        auto Index = Program.Functions.at(Name);
        auto A = Reference.Run(Index, Inputs), B = Machine.Run(Index, Inputs);
        if (A.GetType() == ValueType::Number)
            Check(B.GetType() == ValueType::Number && std::bit_cast<uint64_t>(A.AsNumber()) ==
                std::bit_cast<uint64_t>(B.AsNumber()), Name);
        else Check(A.Equals(B), Name);
    };
    Compare("Recover", {Value::Number(2)});
    Compare("Recover", {Value::Number(NAN)});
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
    auto NativeTrace = std::make_shared<Trace>(), InterpreterTrace = std::make_shared<Trace>();
    Machine.SetDebugController(NativeTrace);
    Reference.SetDebugController(InterpreterTrace);
    auto Before = Entries;
    Compare("Loop");
    Check(!NativeTrace->Sites.empty() && NativeTrace->Sites == InterpreterTrace->Sites && Entries == Before, "debug fallback");
    Vm Limited(Program.Program, 48, 12);
    Image.Bind(Limited);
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
