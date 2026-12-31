// `feathervm` 独立虚拟机命令行入口：直接加载并执行预编译的 .fbc 字节码或 .fnc AOT 原生镜像（不包含源码编译器）。
#include "Support.h"
#if FEATHER_ENABLE_INTERPRETER
#include "../Codegen/CodegenHooks.h"
#endif
#include <filesystem>
#include <iostream>

// Windows 使用 wmain 支持 Unicode 路径，其他平台使用标准 main
#ifdef _WIN32
int wmain(int ArgCount, wchar_t** Arguments)
{
#else
int main(int ArgCount, char** Arguments)
{
#endif
    if (ArgCount < 2)
    {
        std::cerr << "usage: feathervm [--jit=off|auto|eager] <" << Feather::Cli::BinaryInputs << "> [--] [args...]\n";
        return 2;
    }
#if FEATHER_ENABLE_INTERPRETER
    Feather::Codegen::EnsureCodegenRegistered();
#endif
    auto ArtifactPath = std::filesystem::path(Arguments[ArgCount - 1]);
    try
    {
        Feather::Cli::RunOptions Options;
        ArtifactPath = Feather::Cli::ParseRunArguments(ArgCount, Arguments, 1, Options);
        // 仅允许执行二进制产物（启用解释器时支持 .fbc，启用 AOT 时支持 .fnc）
        if (
#if FEATHER_ENABLE_INTERPRETER
            ArtifactPath.extension() != ".fbc"
#if FEATHER_ENABLE_AOT
            && ArtifactPath.extension() != ".fnc"
#endif
#elif FEATHER_ENABLE_AOT
            ArtifactPath.extension() != ".fnc"
#endif
        )
        {
            std::cerr << "feathervm: expected " << Feather::Cli::BinaryInputs << '\n';
            return 2;
        }

#if FEATHER_ENABLE_AOT
        if (ArtifactPath.extension() == ".fnc")
        {
            auto EntryImage = Feather::Aot::NativeImage::Load(ArtifactPath);
            Options.EntryImage = EntryImage;
            return Feather::Cli::RunProgram(EntryImage->Program, ArtifactPath, Feather::Cli::ModuleFileKind::Native,
                                            std::move(Options));
        }
#endif
#if FEATHER_ENABLE_INTERPRETER
        auto Bytes = Feather::Cli::ReadFile(ArtifactPath);
        auto Program = Feather::DeserializeProgram(Bytes);
        return Feather::Cli::RunProgram(Program, ArtifactPath, Feather::Cli::ModuleFileKind::Bytecode,
                                        std::move(Options));
#else
        std::cerr << "feathervm: expected " << Feather::Cli::BinaryInputs << '\n';
        return 2;
#endif
    }
    catch (const std::exception& Failure)
    {
        std::cerr << "feathervm: " << Feather::Cli::PathText(ArtifactPath) << ": " << Failure.what() << '\n';
        return 1;
    }
}
