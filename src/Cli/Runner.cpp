// Feather CLI 程序执行器：组装 Vm、NativeModules 与 ModuleLoader，运行初始化器与 main 函数并格式化运行期错误位置。
#include "Support.h"
#include "ModuleLoader.h"
#include <Feather/Import.h>

#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>

namespace Feather::Cli
{
namespace
{

// 将源码位置（模块 ID、字节偏移与行列号）格式化为可读的错误前缀
std::string FormatSource(const SourceLocation& Source)
{
    return (Source.ModuleId.empty() ? std::string{} : "module " + Source.ModuleId + ": ") + "source byte " +
           std::to_string(Source.ByteOffset) + " (" + std::to_string(Source.Line) + ":" +
           std::to_string(Source.Column) + "): ";
}

// 检查执行结果是否为脚本 Error 对象，若是则附带源码位置并抛出异常
void CheckResult(const Value& Result, const char* Stage, const Vm& Machine)
{
    if (!Result.IsError())
        return;
    auto* Error = dynamic_cast<ErrorObject*>(Result.AsObject());
    std::string Message = std::string(Stage) + ": ";
    if (auto Source = Machine.GetErrorLocation(Result))
        Message += FormatSource(*Source);
    Message += Error ? Error->GetMessage() : "unknown language error";
    throw std::runtime_error(Message);
}

} // namespace

// 执行已编译程序：初始化 VM 与模块加载器、运行顶层初始化器与无参 main()、收尾原生模块并返回退出码
int RunProgram(const CompiledProgram& Program, const std::filesystem::path& EntryPath, ModuleFileKind Kind,
               RunOptions Options)
{
    if (Program.UsesQuickOperators)
        throw std::runtime_error("quick operators require host-provided __quick_operator_ functions");
    constexpr std::size_t MaxCliScriptObjects = 1'000'000;
    // constexpr std::size_t MaxCliInstructions = 10'000'000;
    NativeModules Native(std::cin, std::cout);
    Vm Machine(Program.Program, MaxCliScriptObjects);
    Machine.SetScriptArgs(std::move(Options.Arguments));
    if (Options.Mode)
        Machine.SetJitMode(*Options.Mode);
#if FEATHER_ENABLE_DEBUGGER
    Machine.SetDebugController(std::move(Options.Debugger));
#endif
    auto Loader = std::make_shared<ModuleLoader>(Machine, EntryPath, Kind, Native, &Program, MaxCliScriptObjects);
#if FEATHER_ENABLE_AOT
    Loader->SetEntryImage(std::move(Options.EntryImage));
    Loader->SetStaticModules(std::move(Options.StaticModules));
#endif
    NativeExecutionGuard Guard{*Loader, Native};
    Loader->InstallImport();
    try
    {
        CheckResult(Program.Initialize(Machine), "initializer failed", Machine);
        if (auto Main = Program.Functions.find("main"); Main != Program.Functions.end())
        {
            const auto& Prototype = Program.Program->Constants.at(Main->second).Function;
            if (!Prototype || Prototype->ParameterCount != 0)
                throw std::runtime_error("main must have no parameters");
            CheckResult(Machine.Run(Main->second), "main failed", Machine);
        }
        Loader->FinishNativeModules();
    }
    catch (const std::exception& Failure)
    {
        if (auto Source = Machine.GetFaultLocation())
            throw std::runtime_error(FormatSource(*Source) + Failure.what());
        throw;
    }
    return Machine.GetExitCode();
}

} // namespace Feather::Cli
