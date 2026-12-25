#include <Feather/Compiler.h>
#include <Feather/Import.h>
#if FEATHER_ENABLE_AOT
#include <Feather/Aot.h>
#endif
#include <array>
#include <fstream>
#include <iostream>

using namespace Feather;

namespace
{
class Observer final : public NativeObject
{
public:
    explicit Observer(Vm& Machine) : Machine(Machine)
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

    Value Call(std::span<const Value> Args) override
    {
        auto Index = size_t(Args[0].AsNumber());
        Counts.at(Index) = Machine.GetGcStatistics().CollectionCount;
        if (Machine.GetNativeCallDepth() < 2)
            return Value::Error("missing outer FFI depth");
        if (!Index)
        {
            auto Threshold = Machine.GetGcStatistics().NextCollectionObjectCount;
            while (Machine.GetScriptObjectCount() <= Threshold)
                Machine.CreateScriptObject();
        }
        return {};
    }

    std::array<size_t, 2> Counts{};

private:
    Vm& Machine;
};

} // namespace

int RunFfiGcTests(int argc, char** argv)
try
{
    CompiledProgram Program;
#if FEATHER_ENABLE_AOT
    std::shared_ptr<const Aot::NativeImage> Image;
    if (std::filesystem::path(argv[1]).extension() == ".fnc")
    {
        Image = Aot::NativeImage::Load(argv[1]);
        Program = Image->Program;
    }
    else
#endif
    {
        std::ifstream Input(argv[1], std::ios::binary);
        Program = Compile(std::string(std::istreambuf_iterator<char>(Input), {}));
    }
    Vm Machine(Program.Program);
#if FEATHER_ENABLE_JIT
    Machine.SetJitMode(argc > 2 ? JitMode::Eager : JitMode::Off);
#endif
#if FEATHER_ENABLE_AOT
    if (Image)
        Image->Bind(Machine);
#endif
    RegisterModuleImport(Machine, [&](std::string_view, std::string_view) { return Machine.GetVmModule(); });
    if (Program.Initialize(Machine).IsError())
        return 1;
    auto Probe = std::make_shared<Observer>(Machine);
    auto Run = [&](const char* Name, std::vector<Value> Args = {})
    {
        auto V = Machine.Run(Program.Functions.at(Name), Args);
        if (V.IsError())
            throw std::runtime_error(static_cast<ErrorObject*>(V.AsObject())->GetMessage());
        return V;
    };
    Run("Install", {Value::FromObject(Probe)});
    Run("InvokeSaved");
    Run("Enable");
    Machine.CollectGarbage();
    auto Result = Run("InvokeSaved");
    auto After = Machine.GetGcStatistics().CollectionCount;
    std::cout << Probe->Counts[0] << " -> " << Probe->Counts[1] << " -> " << After << '\n';
    // Public string constructors validate UTF-8. Inject malformed storage at the VM
    // boundary to exercise the foreign transcoder's independent validation.
    static const char BadUtf8[] = "\xed\xa0\x80";
    VmString Malformed(3, BadUtf8, 0);
    auto Invalid = Machine.Run(Program.Functions.at("CheckUtf16"), {Vm::ExportValue(VmValue::FromString(&Malformed))});
    if (!Invalid.IsError() ||
        static_cast<ErrorObject*>(Invalid.AsObject())->GetMessage() != "Strings: invalid UTF-8 string")
        return 1;
    return Result.AsNumber() == 13 && Probe->Counts == std::array<size_t, 2>{1, 1} && After == 2 &&
                   Machine.GetNativeCallDepth() == 0
               ? 0
               : 1;
}
catch (const std::exception& E)
{
    std::cerr << E.what() << '\n';
    return 1;
}
