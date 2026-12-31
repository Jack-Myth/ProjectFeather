// `featherc` 编译器命令行入口：将 .fe 源码编译为 .fbc 字节码（可选输出 .fbs 符号表），并支持 --aot 生成 .fnc 原生镜像。
#include "Support.h"
#include <Feather/FileModulePath.hpp>
#include "ExternalLoader.h"
#include "LspServer.h"
#if FEATHER_ENABLE_AOT
#include "../Aot/LlvmLoader.h"
#endif

#include <filesystem>
#include <iostream>
#include <string_view>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#endif

namespace
{
#if FEATHER_ENABLE_AOT
// 处理 --aot 子命令：解析输入/输出路径及 --dump-ir / --cpu 选项，并将 .fe 或 .fbc 编译为 AOT 原生镜像(.fnc)
int CompileNative(std::span<const std::filesystem::path> Arguments)
{
    std::filesystem::path Input, Output;
    Feather::Aot::EmitOptions Options;
    for (size_t I = 0; I < Arguments.size(); ++I)
    {
        const auto& A = Arguments[I];
        const auto Text = Feather::Cli::PathText(A);
        if (Text.starts_with("--dump-ir="))
        {
            Options.DumpFunction = Text.substr(10);
            if (Options.DumpFunction.empty())
                throw std::invalid_argument("expected a function name or *");
        }
        else if (Text.starts_with("--cpu="))
        {
            Options.Cpu = Text.substr(6);
            if (Options.Cpu == "v3")
                Options.Cpu = "x86-64-v3";
            else if (Options.Cpu != "generic" && Options.Cpu != "native")
                throw std::invalid_argument("expected --cpu=generic|v3|native");
        }
        else if (Text == "--keep-bytecode")
        {
            Options.KeepBytecode = true;
        }
        else if (A == "-o")
        {
            if (++I == Arguments.size() || !Output.empty())
                throw std::invalid_argument("expected one output path");
            Output = Arguments[I];
        }
        else if (A.native().starts_with('-'))
            throw std::invalid_argument("unknown AOT option");
        else if (Input.empty())
            Input = A;
        else
            throw std::invalid_argument("expected one AOT input");
    }
    if (Input.empty())
        throw std::invalid_argument(
            "usage: featherc --aot <entry.fe|entry.fbc> [-o output.fnc] [--dump-ir=<fn>] [--cpu=generic|v3|native] [--keep-bytecode]");
    if (Output.empty())
        Output = std::filesystem::path(Input).replace_extension(".fnc");
    Output = std::filesystem::absolute(Output);
    if (std::filesystem::exists(Output) && std::filesystem::equivalent(Input, Output))
        throw std::invalid_argument("input and output need distinct paths");
    Feather::CompiledProgram Program;
    if (Input.extension() == ".fe")
        Program = Feather::Cli::CompileSourceFile(Input);
    else if (Input.extension() == ".fbc")
        Program = Feather::DeserializeProgram(Feather::Cli::ReadFile(Input));
    else
        throw std::invalid_argument("AOT input must be .fe or .fbc");

    Feather::Aot::CompileViaLlvm(Program, Feather::Cli::PathText(Input.filename()), Output,
                               Feather::Cli::ExecutablePath().parent_path(), Options);
    return 0;
}

// 处理 --build-standalone 子命令：编译入口及其本地脚本依赖图，并与 libfeather_runtime + libfeather_exe_main 静态链接为独立单文件可执行文件。
int BuildStandalone(std::span<const std::filesystem::path> Arguments)
{
    std::filesystem::path Input, Output, RuntimeDir, Manifest;
    Feather::Aot::EmitOptions Options;
    for (size_t I = 0; I < Arguments.size(); ++I)
    {
        const auto& A = Arguments[I];
        const auto Text = Feather::Cli::PathText(A);
        if (Text.starts_with("--dump-ir="))
        {
            Options.DumpFunction = Text.substr(10);
            if (Options.DumpFunction.empty())
                throw std::invalid_argument("expected a function name or *");
        }
        else if (Text.starts_with("--cpu="))
        {
            Options.Cpu = Text.substr(6);
            if (Options.Cpu == "v3")
                Options.Cpu = "x86-64-v3";
            else if (Options.Cpu != "generic" && Options.Cpu != "native")
                throw std::invalid_argument("expected --cpu=generic|v3|native");
        }
        else if (Text == "--runtime-dir")
        {
            if (++I == Arguments.size())
                throw std::invalid_argument("missing directory path after --runtime-dir");
            RuntimeDir = Arguments[I];
        }
        else if (Text.starts_with("--runtime-dir="))
        {
            RuntimeDir = std::filesystem::path(Text.substr(14));
        }
        else if (Text == "--manifest")
        {
            if (++I == Arguments.size())
                throw std::invalid_argument("missing path after --manifest");
            Manifest = Arguments[I];
        }
        else if (Text.starts_with("--manifest="))
        {
            Manifest = std::filesystem::path(Text.substr(11));
        }
        else if (Text == "--main-lib")
        {
            if (++I == Arguments.size())
                throw std::invalid_argument("missing path after --main-lib");
            Options.MainLib = Arguments[I];
        }
        else if (Text.starts_with("--main-lib="))
        {
            Options.MainLib = std::filesystem::path(Text.substr(11));
        }
        else if (Text == "--extra-lib")
        {
            if (++I == Arguments.size())
                throw std::invalid_argument("missing path after --extra-lib");
            Options.ExtraLibs.push_back(Arguments[I]);
        }
        else if (Text.starts_with("--extra-lib="))
        {
            Options.ExtraLibs.emplace_back(Text.substr(12));
        }
        else if (Text == "--gui")
        {
            Options.GuiSubsystem = true;
        }
        else if (Text == "--keep-bytecode")
        {
            throw std::invalid_argument(
                "--build-standalone links against interpreter-free libfeather_runtime and does not support --keep-bytecode");
        }
        else if (A == "-o")
        {
            if (++I == Arguments.size() || !Output.empty())
                throw std::invalid_argument("expected one output path");
            Output = Arguments[I];
        }
        else if (A.native().starts_with('-'))
            throw std::invalid_argument("unknown --build-standalone option");
        else if (Input.empty())
            Input = A;
        else
            throw std::invalid_argument("expected one --build-standalone input");
    }
    if (Input.empty() && Manifest.empty())
        throw std::invalid_argument(
            "usage: featherc --build-standalone <entry.fe|entry.fbc|--manifest file> [-o output] [--dump-ir=<fn>] "
            "[--cpu=generic|v3|native] [--runtime-dir=<dir>] [--main-lib=<lib>] [--extra-lib=<lib>] [--gui]");
    if (!Input.empty() && !Manifest.empty())
        throw std::invalid_argument("cannot pass both an input file and --manifest");
    if (Output.empty())
    {
        Output = std::filesystem::path(!Input.empty() ? Input : Manifest);
#ifdef _WIN32
        Output.replace_extension(".exe");
#else
        Output.replace_extension("");
#endif
    }
    Output = std::filesystem::absolute(Output);
    if (!Input.empty() && std::filesystem::exists(Output) && std::filesystem::equivalent(Input, Output))
        throw std::invalid_argument("input and output need distinct paths");

    std::vector<Feather::Aot::BundleUnit> Units;
    if (!Manifest.empty())
    {
        auto Raw = Feather::Cli::ReadFile(Manifest);
        std::string_view Text(reinterpret_cast<const char*>(Raw.data()), Raw.size());
        while (!Text.empty())
        {
            auto End = Text.find('\n');
            auto Line = End == Text.npos ? Text : Text.substr(0, End);
            if (!Line.empty() && Line.back() == '\r')
                Line.remove_suffix(1);
            if (!Line.empty())
            {
                auto Tab = Line.find('\t');
                if (Tab == Line.npos || Tab == 0 || Tab + 1 >= Line.size())
                    throw std::invalid_argument("invalid --manifest line (expected <module_id>\\t<fbc_path>)");
                std::string Id(Line.substr(0, Tab));
                std::string PathStr(Line.substr(Tab + 1));
                auto FbcPath = Feather::FileModulePath::FromUtf8(PathStr);
                auto Program = Feather::DeserializeProgram(Feather::Cli::ReadFile(FbcPath));
                Units.push_back({std::move(Id), std::move(Program)});
            }
            if (End == Text.npos)
                break;
            Text.remove_prefix(End + 1);
        }
        if (Units.empty())
            throw std::invalid_argument("--manifest contains no modules");
    }
    else if (Input.extension() == ".fe")
    {
        auto Bundle = Feather::Cli::CompileSourceBundle(Input);
        Units.reserve(1 + Bundle.Dependencies.size());
        Units.push_back({Feather::Cli::PathText(Input.filename()), std::move(Bundle.Entry)});
        for (auto& [Id, Dep] : Bundle.Dependencies)
            Units.push_back({std::move(Id), std::move(Dep)});
    }
    else if (Input.extension() == ".fbc")
    {
        auto Program = Feather::DeserializeProgram(Feather::Cli::ReadFile(Input));
        Units.push_back({Feather::Cli::PathText(Input.filename()), std::move(Program)});
    }
    else
    {
        throw std::invalid_argument("--build-standalone input must be .fe or .fbc");
    }

    auto CompilerDir = Feather::Cli::ExecutablePath().parent_path();
    Feather::Aot::CompileStandaloneViaLlvm(Units, Output, RuntimeDir, CompilerDir, Options);
    return 0;
}
#endif
// 判断两个路径是否指向同一文件（处理不存在目标文件及 Windows 大小写不敏感文件名比较）
bool SameFile(const std::filesystem::path& A, const std::filesystem::path& B)
{
    const bool ExistsA = std::filesystem::exists(A);
    const bool ExistsB = std::filesystem::exists(B);
    if (ExistsA || ExistsB)
        return ExistsA && ExistsB && std::filesystem::equivalent(A, B);
    const auto Left = std::filesystem::absolute(A);
    const auto Right = std::filesystem::absolute(B);
    if (!std::filesystem::equivalent(Left.parent_path(), Right.parent_path()))
        return false;
#ifdef _WIN32
    return CompareStringOrdinal(Left.filename().c_str(), -1, Right.filename().c_str(), -1, TRUE) == CSTR_EQUAL;
#else
    return Left.filename() == Right.filename();
#endif
}
} // namespace

// Windows 使用 wmain 支持 Unicode 路径，其他平台使用标准 main
#ifdef _WIN32
int wmain(int ArgCount, wchar_t** Arguments)
{
#else
int main(int ArgCount, char** Arguments)
{
#endif
    if (ArgCount > 1 && std::filesystem::path(Arguments[1]) == "--lsp")
    {
        std::optional<std::filesystem::path> ModulePath;
        for (int I = 2; I < ArgCount; ++I)
        {
            auto Text = Feather::Cli::PathText(Arguments[I]);
            if (Text == "--module-path" && I + 1 < ArgCount)
                ModulePath = std::filesystem::path(Arguments[++I]);
            else if (Text.starts_with("--module-path="))
                ModulePath = std::filesystem::path(Text.substr(14));
        }
        return Feather::Cli::RunLspServer(std::move(ModulePath));
    }
#if FEATHER_ENABLE_AOT
    if (ArgCount > 1 && std::filesystem::path(Arguments[1]) == "--aot")
    {
        try
        {
            return CompileNative(std::vector<std::filesystem::path>(Arguments + 2, Arguments + ArgCount));
        }
        catch (const std::exception& Error)
        {
            std::cerr << "featherc: " << Error.what() << '\n';
            return 1;
        }
    }
    if (ArgCount > 1 && std::filesystem::path(Arguments[1]) == "--build-standalone")
    {
        try
        {
            return BuildStandalone(std::vector<std::filesystem::path>(Arguments + 2, Arguments + ArgCount));
        }
        catch (const std::exception& Error)
        {
            std::cerr << "featherc: " << Error.what() << '\n';
            return 1;
        }
    }
#endif
    std::filesystem::path SourcePath, OutputPath, SymbolPath, SyntaxPath;
    bool HasSymbols = false;
    {
        std::vector<std::filesystem::path> Args(Arguments + 1, Arguments + ArgCount);
        for (std::size_t I = 0; I < Args.size(); ++I)
        {
            auto Text = Feather::Cli::PathText(Args[I]);
            if (Text == "-o")
            {
                if (++I >= Args.size() || !OutputPath.empty())
                {
                    SourcePath.clear();
                    break;
                }
                OutputPath = Args[I];
            }
            else if (Text == "--symbols")
            {
                if (++I >= Args.size() || HasSymbols)
                {
                    SourcePath.clear();
                    break;
                }
                SymbolPath = Args[I];
                HasSymbols = true;
            }
            else if (Text == "--syntax")
            {
                if (++I >= Args.size() || !SyntaxPath.empty())
                {
                    SourcePath.clear();
                    break;
                }
                SyntaxPath = Args[I];
            }
            else if (Text.starts_with("--syntax="))
            {
                if (!SyntaxPath.empty())
                {
                    SourcePath.clear();
                    break;
                }
                SyntaxPath = std::filesystem::path(Text.substr(9));
            }
            else if (SourcePath.empty())
            {
                SourcePath = Args[I];
            }
            else
            {
                SourcePath.clear();
                break;
            }
        }
    }
    if (SourcePath.empty() || OutputPath.empty())
    {
        std::cerr << "usage: featherc [--syntax <config.fgrammar>] <source.fe> -o <program.fbc> [--symbols <program.fbs>]\n";
#if FEATHER_ENABLE_AOT
        std::cerr << "       featherc --aot <entry.fe|entry.fbc> [-o output.fnc] [--dump-ir=<fn>] "
                     "[--cpu=generic|v3|native] [--keep-bytecode]\n";
        std::cerr << "       featherc --build-standalone <entry.fe|entry.fbc> [-o output] [--dump-ir=<fn>] "
                     "[--cpu=generic|v3|native] [--runtime-dir=<dir>]\n";
#endif
        return 2;
    }
    // 校验源码、字节码输出与符号表输出路径互不冲突，防止覆盖输入文件
    try
    {
        if (SameFile(SourcePath, OutputPath) ||
            (HasSymbols && (SameFile(SourcePath, SymbolPath) || SameFile(OutputPath, SymbolPath))))
        {
            std::cerr << "featherc: source, bytecode and symbols need distinct paths\n";
            return 2;
        }
    }
    catch (const std::filesystem::filesystem_error& Failure)
    {
        std::cerr << "featherc: " << Failure.what() << '\n';
        return 2;
    }
    std::vector<std::uint8_t> Bytes;
    std::vector<std::uint8_t> Symbols;
    // 阶段 1：读取并编译源码，序列化字节码与可选调试符号
    try
    {
        std::string Source;
        if (auto Ext = Feather::Cli::TryLoadExternalSource(SourcePath, "compile"))
            Source = std::move(Ext->Code);
        else
            Source = Feather::Cli::ReadSource(SourcePath);
        std::string Grammar;
        std::optional<std::string_view> GrammarView;
        if (!SyntaxPath.empty())
        {
            auto GrammarPath = Feather::Cli::ResolveSyntaxConfigPath(
                std::filesystem::current_path(), Feather::Cli::PathText(SyntaxPath));
            Grammar = Feather::Cli::ReadSource(GrammarPath);
            GrammarView = Grammar;
        }
        auto Program = Feather::Cli::CompileSourceFile(SourcePath, Source, GrammarView);
        Bytes = Feather::SerializeProgram(Program, Feather::Cli::MaxFileBytes, Source.size());
        if (HasSymbols)
            Symbols = Feather::SerializeSymbols(Program);
    }
    catch (const std::exception& Failure)
    {
        std::cerr << "featherc: " << Feather::Cli::PathText(SourcePath) << ": " << Failure.what() << '\n';
        return 1;
    }
    // 阶段 2：写出 .fbc 字节码及可选 .fbs 符号文件
    try
    {
        Feather::Cli::WriteFile(OutputPath, Bytes);
    }
    catch (const std::exception& Failure)
    {
        std::cerr << "featherc: " << Feather::Cli::PathText(OutputPath) << ": " << Failure.what() << '\n';
        return 1;
    }
    if (HasSymbols)
        try
        {
            Feather::Cli::WriteFile(SymbolPath, Symbols);
        }
        catch (const std::exception& Failure)
        {
            std::cerr << "featherc: " << Feather::Cli::PathText(SymbolPath) << ": " << Failure.what() << '\n';
            return 1;
        }
    return 0;
}
