#pragma once

#include <Feather/Compiler.hpp>

#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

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
enum class ModuleFileKind { Source, Bytecode };
inline JitMode ParseJitMode(const std::filesystem::path& Option) {
    if (Option == "--jit=off") return JitMode::Off;
    if (Option == "--jit=auto") return JitMode::Auto;
    if (Option == "--jit=eager") return JitMode::Eager;
    throw std::invalid_argument("expected --jit=off, --jit=auto or --jit=eager");
}
int RunProgram(const CompiledProgram& Program, const std::filesystem::path& EntryPath,
               ModuleFileKind Kind,
               std::shared_ptr<VmDebugController> DebugController = {}, std::optional<JitMode> Mode = {});

} // namespace Feather::Cli
