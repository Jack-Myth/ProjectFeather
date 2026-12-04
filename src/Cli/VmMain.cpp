#include "Support.h"
#include <filesystem>
#include <iostream>

#ifdef _WIN32
int wmain(int ArgCount, wchar_t** Arguments) {
#else
int main(int ArgCount, char** Arguments) {
#endif
    if (ArgCount < 2) {
        std::cerr << "usage: feathervm [--jit=off|auto|eager] <" << Feather::Cli::BinaryInputs << "> [--] [args...]\n";
        return 2;
    }
    auto ArtifactPath = std::filesystem::path(Arguments[ArgCount - 1]);
    try {
        Feather::Cli::RunOptions Options;
        ArtifactPath = Feather::Cli::ParseRunArguments(ArgCount, Arguments, 1, Options);
        if (ArtifactPath.extension() != ".fbc"
#if FEATHER_ENABLE_AOT
            && ArtifactPath.extension() != ".fnc"
#endif
        ) {
            std::cerr << "feathervm: expected " << Feather::Cli::BinaryInputs << '\n';
            return 2;
        }

#if FEATHER_ENABLE_AOT
        if (ArtifactPath.extension() == ".fnc") {
            auto EntryImage = Feather::Aot::NativeImage::Load(ArtifactPath);
            Options.EntryImage = EntryImage;
            return Feather::Cli::RunProgram(EntryImage->Program, ArtifactPath, Feather::Cli::ModuleFileKind::Native, std::move(Options));
        }
#endif
        auto Bytes = Feather::Cli::ReadFile(ArtifactPath);
        auto Program = Feather::DeserializeProgram(Bytes);
        return Feather::Cli::RunProgram(Program, ArtifactPath,
                                        Feather::Cli::ModuleFileKind::Bytecode, std::move(Options));
    } catch (const std::exception& Failure) {
        std::cerr << "feathervm: " << Feather::Cli::PathText(ArtifactPath) << ": "
                  << Failure.what() << '\n';
        return 1;
    }
}
