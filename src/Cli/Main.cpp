// `feather` 主命令行入口：提供 run（运行 .fe/.fbc/.fnc）、debug（启动调试宿主）与
// export-native（导出原生模块声明）子命令。
#include <Feather/Compiler.h>
#include "ExternalLoader.h"
#include "Support.h"
#include "NativeModules.h"
#if FEATHER_ENABLE_INTERPRETER
#include "../Codegen/CodegenHooks.h"
#endif
#ifdef FEATHER_CLI_DEBUGGER
#include "DebugHost.h"
#endif

#include <filesystem>
#include <iostream>
#include <string_view>

// Windows 使用宽字符入口 wmain 以正确支持 Unicode 路径，其他平台使用标准 main
#ifdef _WIN32
int wmain(int ArgCount, wchar_t** Arguments)
{
#if FEATHER_ENABLE_INTERPRETER
    Feather::Codegen::EnsureCodegenRegistered();
#endif
    const bool IsRun = ArgCount >= 2 && std::wstring_view(Arguments[1]) == L"run";
#ifdef FEATHER_CLI_DEBUGGER
    const bool IsDebug = ArgCount >= 2 && std::wstring_view(Arguments[1]) == L"debug";
    const bool HasListen = ArgCount >= 3 && std::wstring_view(Arguments[2]) == L"--listen";
    const bool HasWaitDebugger = ArgCount >= 5 && std::wstring_view(Arguments[4]) == L"--wait-debugger";
#endif
#else
int main(int ArgCount, char** Arguments)
{
#if FEATHER_ENABLE_INTERPRETER
    Feather::Codegen::EnsureCodegenRegistered();
#endif
    const bool IsRun = ArgCount >= 2 && std::string_view(Arguments[1]) == "run";
#ifdef FEATHER_CLI_DEBUGGER
    const bool IsDebug = ArgCount >= 2 && std::string_view(Arguments[1]) == "debug";
    const bool HasListen = ArgCount >= 3 && std::string_view(Arguments[2]) == "--listen";
    const bool HasWaitDebugger = ArgCount >= 5 && std::string_view(Arguments[4]) == "--wait-debugger";
#endif
#endif
    // export-native 子命令：从原生动态库导出并校验 .fdecl 类型声明文件
    if (ArgCount == 5 && std::filesystem::path(Arguments[1]) == "export-native")
    {
        try
        {
            auto Text = Feather::Cli::NativeModules::Export(Feather::Cli::PathText(Arguments[2]), Arguments[3]);
            if (!Text)
                throw std::runtime_error("module has no native type export");
            Feather::CompileNativeDeclarations(*Text);
            Feather::Cli::WriteFile(Arguments[4], {reinterpret_cast<const std::uint8_t*>(Text->data()), Text->size()});
            return 0;
        }
        catch (const std::exception& Failure)
        {
            std::cerr << "export-native: " << Failure.what() << '\n';
            return 1;
        }
    }
    const bool RunCommand = (ArgCount >= 3) && IsRun;
#ifdef FEATHER_CLI_DEBUGGER
    const bool DebugCommand = IsDebug && HasListen && (ArgCount == 5 || (ArgCount == 6 && HasWaitDebugger));
#else
    constexpr bool DebugCommand = false;
#endif
    if (!RunCommand && !DebugCommand)
    {
        std::cerr << "usage: feather run [--jit=off|auto|eager] [--syntax <config.fgrammar>] <"
                  << Feather::Cli::SourceInputs
                  << "> [--] [args...]\n       feather export-native <module> <library> <output.fdecl>\n";
#ifdef FEATHER_CLI_DEBUGGER
        std::cerr << "       feather debug --listen <host:port> [--wait-debugger] <source.fe>\n";
#endif
        return 2;
    }
    auto ProgramPath = std::filesystem::path(Arguments[ArgCount - 1]);
    try
    {
        Feather::Cli::RunOptions Options;
        if (RunCommand)
            ProgramPath = Feather::Cli::ParseRunArguments(ArgCount, Arguments, 2, Options);
        const auto Extension = ProgramPath.extension();
        // AOT 原生镜像分支：直接加载 .fnc 镜像并在调试或常规模式下运行
#if FEATHER_ENABLE_AOT
        if (Extension == ".fnc")
        {
            auto EntryImage = Feather::Aot::NativeImage::Load(ProgramPath);
#ifdef FEATHER_CLI_DEBUGGER
            if (DebugCommand)
                return Feather::Cli::RunDebugProgram(EntryImage->Program, ProgramPath,
                                                     Feather::Cli::ModuleFileKind::Native,
                                                     Feather::Cli::PathText(Arguments[3]), HasWaitDebugger);
#endif
            Options.EntryImage = EntryImage;
            return Feather::Cli::RunProgram(EntryImage->Program, ProgramPath, Feather::Cli::ModuleFileKind::Native,
                                            std::move(Options));
        }
#endif
        const bool IsExternal = Feather::Cli::HasExternalLoader(ProgramPath);
        if (DebugCommand && Extension != ".fe" && !IsExternal)
            throw std::invalid_argument("debug requires a .fe source file");
        if (!DebugCommand && !Options.SyntaxPath && Extension != ".fe" && Extension != ".fbc" && !IsExternal)
            throw std::invalid_argument("run requires a .fe or .fbc file");
        // 源码/字节码分支：debug 模式强制直接编译源码以保留调试信息，run 模式优先尝试 .fbc 缓存
        const auto Kind =
            (!Options.SyntaxPath && Extension == ".fbc") ? Feather::Cli::ModuleFileKind::Bytecode
                                                         : Feather::Cli::ModuleFileKind::Source;
        auto Program = [&]() -> Feather::CompiledProgram
        {
            if (Kind == Feather::Cli::ModuleFileKind::Bytecode)
                return Feather::DeserializeProgram(Feather::Cli::ReadFile(ProgramPath));
            if (IsExternal)
            {
                auto Ext = Feather::Cli::TryLoadExternalSource(ProgramPath, "run");
                if (!Ext)
                    throw std::runtime_error("external loader unavailable for entry file");
                return Feather::Cli::CompileSourceFile(ProgramPath, Ext->Code);
            }
            if (Options.SyntaxPath)
            {
                auto GrammarPath = Feather::Cli::ResolveSyntaxConfigPath(
                    std::filesystem::current_path(), Feather::Cli::PathText(*Options.SyntaxPath));
                auto Grammar = Feather::Cli::ReadSource(GrammarPath);
                return Feather::Cli::CompileSourceFile(ProgramPath, {}, Grammar);
            }
            return DebugCommand ? Feather::Cli::CompileSourceFile(ProgramPath)
                                : Feather::Cli::LoadSourceProgram(ProgramPath);
        }();
#ifdef FEATHER_CLI_DEBUGGER
        if (DebugCommand)
            return Feather::Cli::RunDebugProgram(Program, ProgramPath, Feather::Cli::ModuleFileKind::Source,
                                                 Feather::Cli::PathText(std::filesystem::path(Arguments[3])),
                                                 HasWaitDebugger);
#endif
        return Feather::Cli::RunProgram(Program, ProgramPath, Kind, std::move(Options));
    }
    catch (const std::exception& Failure)
    {
        std::cerr << "feather: " << Feather::Cli::PathText(ProgramPath) << ": " << Failure.what() << '\n';
        return 1;
    }
}
