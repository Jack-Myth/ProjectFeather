#include <Feather/Compiler.h>
#include <Feather/Import.h>
#if FEATHER_ENABLE_AOT
#include <Feather/Aot.h>
#endif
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

    Value Call(std::span<const Value>) override
    {
        Counts.push_back(Machine.GetGcStatistics().CollectionCount);
        return Value::Number(17);
    }

    std::vector<size_t> Counts;

private:
    Vm& Machine;
};

void Check(bool Condition, const char* Message)
{
    if (!Condition)
        throw std::runtime_error(Message);
}

void ExpectError(const Value& V, std::string_view Text)
{
    Check(V.IsError() && static_cast<ErrorObject*>(V.AsObject())->GetMessage() == Text, "unexpected diagnostic");
}
} // namespace

int RunVmGcTests(int argc, char** argv)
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
    for (std::string_view Name : {"Nested", "Fail", "Explicit", "Emergency", "LocalLifetime", "CatchLifetime",
                                  "CollectNow", "Wrappers", "Callables", "Invalid"})
    {
        Vm Machine(Program.Program, Name == "Emergency" ? 64 : 8192);
#if FEATHER_ENABLE_JIT
        Machine.SetJitMode(argc > 2 ? JitMode::Eager : JitMode::Off);
#endif
#if FEATHER_ENABLE_AOT
        if (Image)
            Image->Bind(Machine);
#endif
        RegisterModuleImport(Machine, [&](std::string_view, std::string_view) { return Machine.GetVmModule(); });
        Check(!Program.Initialize(Machine).IsError(), "initialization failed");
        auto Probe = std::make_shared<Observer>(Machine);
        auto Run = [&](std::string_view Fn, std::vector<Value> Args = {})
        {
            return Machine.Run(Program.Functions.at(std::string(Fn)), Args);
        };
        Check(!Run("Install", {Value::FromObject(Probe)}).IsError(), "install failed");
        if (Name == "Invalid")
        {
            ExpectError(Run("BadCallable"), "vm.GC.RunSuppressed expects a callable");
            ExpectError(Run("BadCount"), "wrong native argument count");
            ExpectError(Run("MissingCallback"), "wrong native argument count");
            auto Gc = Machine.GetVmModule().AsNativeObject()->GetMember(Value::String("GC"));
            ExpectError(Gc.AsNativeObject()->SetMember(Value::String("Collect"), Value::Number(0)),
                        "member is not writable");
            continue;
        }
        auto Result = Run(Name);
        auto Stats = Machine.GetGcStatistics();
        auto& Counts = Probe->Counts;
        if (Name == "Fail")
        {
            ExpectError(Result, "scope fault");
            Check(Counts == std::vector<size_t>{0} && Stats.CollectionCount == 1, "exception exit collection");
            Check(!Run("Churn").IsError() && Machine.GetGcStatistics().CollectionCount > 1, "suppression leaked");
            continue;
        }
        if (Result.IsError())
            throw std::runtime_error(static_cast<ErrorObject*>(Result.AsObject())->GetMessage());
        if (Name == "Wrappers")
        {
            Check(Counts == std::vector<size_t>{0} && Stats.MajorCollectionCount == 1 && Stats.CollectionCount == 1,
                  "wrapper threshold");
            continue;
        }
        Check(Result.AsNumber() == 42, "callback or caller lost its result");
        if (Name == "Nested" || Name == "Explicit")
        {
            Check(Counts == std::vector<size_t>{0, 1} && Stats.CollectionCount == 1, "collection timing");
            Check(Stats.TotalCollectedScriptObjects >= 1299, "garbage survived");
            Check(Stats.MajorCollectionCount == (Name == "Explicit" ? 1 : 0), "wrong collection kind");
        }
        else if (Name == "Emergency")
        {
            Check(Counts.size() == 1 && Counts[0] > 0 && Counts[0] == Stats.MajorCollectionCount &&
                      Stats.MinorCollectionCount == 0 && Stats.TotalCollectedScriptObjects >= 1200,
                  "emergency major");
        }
        else if (Name == "LocalLifetime")
        {
            Check(Stats.TotalCollectedScriptObjects == 3 && Stats.ScriptObjectCount == 1,
                  "dead local arrays survived a full collection or a live array was lost");
        }
        else if (Name == "CatchLifetime")
        {
            Check(Stats.TotalCollectedScriptObjects == 1 && Stats.ScriptObjectCount == 1, "exception edge liveness");
        }
        else if (Name == "CollectNow")
        {
            Check(Stats.CollectionCount == 1 && Stats.MajorCollectionCount == 1 &&
                      Stats.TotalCollectedScriptObjects >= 15,
                  "explicit major below threshold");
        }
        else if (Name == "Callables")
        {
            Check(Counts == std::vector<size_t>{0} && Stats.CollectionCount == 0, "below-threshold scope");
        }
    }
    return 0;
}
catch (const std::exception& E)
{
    std::cerr << E.what() << '\n';
    return 1;
}
