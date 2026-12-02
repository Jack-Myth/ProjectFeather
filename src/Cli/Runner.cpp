#include "Support.hpp"
#include "ModuleLoader.hpp"
#include <Feather/Import.hpp>

#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>

namespace Feather::Cli {
namespace {

std::string FormatSource(const SourceLocation& Source) {
    return (Source.ModuleId.empty() ? std::string{} : "module " + Source.ModuleId + ": ") +
           "source byte " + std::to_string(Source.ByteOffset) + " (" +
           std::to_string(Source.Line) + ":" + std::to_string(Source.Column) + "): ";
}

void CheckResult(const Value& Result, const char* Stage, const Vm& Machine) {
    if (!Result.IsError()) return;
    auto* Error = dynamic_cast<ErrorObject*>(Result.AsObject());
    std::string Message = std::string(Stage) + ": ";
    if (auto Source = Machine.GetErrorLocation(Result))
        Message += FormatSource(*Source);
    Message += Error ? Error->GetMessage() : "unknown language error";
    throw std::runtime_error(Message);
}

} // namespace

int RunProgram(const CompiledProgram& Program, const std::filesystem::path& EntryPath,
               ModuleFileKind Kind, std::shared_ptr<VmDebugController> DebugController, std::optional<JitMode> Mode
#if FEATHER_ENABLE_AOT
               , std::shared_ptr<const Aot::Bundle> Bundle
#endif
               ) {
    if (Program.UsesQuickOperators)
        throw std::runtime_error("quick operators require host-provided __quick_operator_ functions");
    constexpr std::size_t MaxCliScriptObjects = 100'000;
    // constexpr std::size_t MaxCliInstructions = 10'000'000;
    NativeModules Native(std::cin, std::cout);
    Vm Machine(Program.Program, MaxCliScriptObjects);
    if (Mode) Machine.SetJitMode(*Mode);
    Machine.SetDebugController(DebugController);
    auto Loader = std::make_shared<ModuleLoader>(Machine, EntryPath, Kind, Native,
                                                 &Program, MaxCliScriptObjects);
#if FEATHER_ENABLE_AOT
    Loader->SetBundle(std::move(Bundle));
#endif
    NativeExecutionGuard Guard{*Loader, Native};
    Loader->InstallImport();
    try {
        CheckResult(Program.Initialize(Machine), "initializer failed", Machine);
        if (auto Main = Program.Functions.find("main"); Main != Program.Functions.end()) {
            const auto& Prototype = Program.Program->Constants.at(Main->second).Function;
            if (!Prototype || Prototype->ParameterCount != 0)
                throw std::runtime_error("main must have no parameters");
            CheckResult(Machine.Run(Main->second), "main failed", Machine);
        }
        Loader->FinishNativeModules();
    } catch (const std::exception& Failure) {
        if (auto Source = Machine.GetFaultLocation())
            throw std::runtime_error(FormatSource(*Source) + Failure.what());
        throw;
    }
    return 0;
}

} // namespace Feather::Cli
