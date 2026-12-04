#pragma once

#include <Feather/Program.h>

#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

#if FEATHER_ENABLE_AOT
#include <Feather/Aot.h>
#endif

namespace Feather::Cli {

constexpr std::size_t MaxFileBytes = 64 * 1024 * 1024;

std::filesystem::path DefaultModulePath();
std::string PathText(const std::filesystem::path& Path);
std::vector<std::uint8_t> ReadFile(const std::filesystem::path& Path);
std::string ReadSource(const std::filesystem::path& Path);
void WriteFile(const std::filesystem::path& Path, std::span<const std::uint8_t> Bytes);
#ifdef FEATHER_CLI_SOURCE_LOADER
// Prefer a validated, sibling .fbc that matches the source byte count and is at least as new as SourcePath.
// Missing, stale, unreadable, or invalid cache files fall back to source compilation.
CompiledProgram CompileSourceFile(const std::filesystem::path& SourcePath, std::optional<std::string_view> Source = {});
CompiledProgram LoadSourceProgram(const std::filesystem::path& SourcePath);
#endif
enum class ModuleFileKind { Source, Bytecode
#if FEATHER_ENABLE_AOT
    , Native
#endif
};
#if FEATHER_ENABLE_AOT
inline constexpr auto SourceInputs = "program.fe|program.fbc|program.fnc";
inline constexpr auto BinaryInputs = "program.fbc|program.fnc";
#else
inline constexpr auto SourceInputs = "program.fe|program.fbc";
inline constexpr auto BinaryInputs = "program.fbc";
#endif
inline JitMode ParseJitMode(const std::filesystem::path& Option) {
    if (Option == "--jit=off") return JitMode::Off;
    if (Option == "--jit=auto") return JitMode::Auto;
    if (Option == "--jit=eager") return JitMode::Eager;
    throw std::invalid_argument("expected --jit=off, --jit=auto or --jit=eager");
}
struct RunOptions {
    std::optional<JitMode> Mode;
    std::vector<std::string> Arguments;
#if FEATHER_ENABLE_DEBUGGER
    std::shared_ptr<VmDebugController> Debugger;
#endif
#if FEATHER_ENABLE_AOT
    std::shared_ptr<const Aot::NativeImage> EntryImage;
#endif
};
template<class Char>
std::filesystem::path ParseRunArguments(int Count, Char** Args, int Index, RunOptions& Options) {
    if (Index < Count && PathText(Args[Index]).starts_with("--jit="))
        Options.Mode = ParseJitMode(Args[Index++]);
    if (Index == Count) throw std::invalid_argument("missing program path");
    std::filesystem::path Program(Args[Index++]);
    bool Separated = Index < Count && std::filesystem::path(Args[Index]) == "--";
    if (Separated) ++Index;
    for (; Index < Count; ++Index) {
        auto Arg = PathText(Args[Index]);
        if (!Separated && Arg.starts_with("--"))
            throw std::invalid_argument("use -- before script options");
        Options.Arguments.push_back(std::move(Arg));
    }
    return Program;
}
int RunProgram(const CompiledProgram& Program, const std::filesystem::path& EntryPath,
               ModuleFileKind Kind, RunOptions Options = {});

} // namespace Feather::Cli
