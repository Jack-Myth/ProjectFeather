#include "Support.hpp"
#include "NativeModules.hpp"

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#include <fstream>
#include <map>
#include <set>
#include "../FileModulePath.hpp"
#include <stdexcept>

namespace Feather::Cli {

namespace {
std::filesystem::path ExecutablePath() {
#ifdef _WIN32
    std::wstring Buffer(260, L'\0');
    while (true) {
        auto Count = GetModuleFileNameW(nullptr, Buffer.data(), static_cast<DWORD>(Buffer.size()));
        if (!Count) throw std::runtime_error("cannot find executable path");
        if (Count < Buffer.size()) {
            Buffer.resize(Count);
            return std::filesystem::path(Buffer);
        }
        Buffer.resize(Buffer.size() * 2);
    }
#elif defined(__APPLE__)
    std::uint32_t Length = 0;
    _NSGetExecutablePath(nullptr, &Length);
    std::string Buffer(Length, '\0');
    if (_NSGetExecutablePath(Buffer.data(), &Length) != 0)
        throw std::runtime_error("cannot find executable path");
    return std::filesystem::canonical(Buffer.c_str());
#else
    return std::filesystem::read_symlink("/proc/self/exe");
#endif
}

}
std::filesystem::path DefaultModulePath() { return ExecutablePath().parent_path() / "modules"; }

std::string PathText(const std::filesystem::path& Path) {
    auto Utf8 = Path.u8string();
    std::string Result;
    Result.reserve(Utf8.size());
    for (char8_t Byte : Utf8) Result.push_back(static_cast<char>(Byte));
    return Result;
}

std::vector<std::uint8_t> ReadFile(const std::filesystem::path& Path) {
    std::ifstream Input(Path, std::ios::binary | std::ios::ate);
    if (!Input) throw std::runtime_error("cannot open input file");
    auto End = Input.tellg();
    if (End < 0 || static_cast<std::uintmax_t>(End) > MaxFileBytes)
        throw std::runtime_error("input file exceeds 64 MiB limit");
    std::vector<std::uint8_t> Bytes(static_cast<std::size_t>(End));
    Input.seekg(0);
    if (!Bytes.empty()) Input.read(reinterpret_cast<char*>(Bytes.data()), Bytes.size());
    if (!Input) throw std::runtime_error("cannot read input file");
    return Bytes;
}

std::string ReadSource(const std::filesystem::path& Path) {
    auto Bytes = ReadFile(Path);
    return {Bytes.begin(), Bytes.end()};
}

void WriteFile(const std::filesystem::path& Path, std::span<const std::uint8_t> Bytes) {
    std::ofstream Output(Path, std::ios::binary | std::ios::trunc);
    if (!Output) throw std::runtime_error("cannot open output file");
    Output.write(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
    Output.close();
    if (!Output) throw std::runtime_error("cannot write output file");
}

#ifdef FEATHER_CLI_SOURCE_LOADER
CompiledProgram CompileSourceFile(const std::filesystem::path& SourcePath, std::optional<std::string_view> Source
#if FEATHER_ENABLE_AOT
                                  , const NamedScriptPaths* Extras
#endif
                                  ) {
    std::map<std::filesystem::path, CompiledProgram> Cache;
    std::set<std::filesystem::path> Active;
    auto Load = [&](auto&& Self, const std::filesystem::path& Path) -> CompiledProgram {
        auto Canonical = std::filesystem::canonical(Path);
        if (auto It = Cache.find(Canonical); It != Cache.end()) return It->second;
        if (Active.size() >= 256) throw std::runtime_error("module declaration nesting limit exceeded");
        Active.insert(Canonical);
        std::string Bytes;
        std::string_view Text;
        if (Active.size() == 1 && Source) Text = *Source;
        else { Bytes = ReadSource(Canonical); Text = Bytes; }
        auto P = Compile(Text, [&](std::string_view Spec) -> std::optional<CompiledProgram> {
            if (!Spec.starts_with("./") && !Spec.starts_with("../")) {
                if (Spec.empty() || Spec.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789") != Spec.npos) return {};
#if FEATHER_ENABLE_AOT
                if (Extras) {
                    auto Found = Extras->find(std::string(Spec));
                    if (Found != Extras->end() && !Found->second.empty() && !Active.contains(Found->second)) {
                        if (Found->second.extension() == ".fbc") return DeserializeProgram(ReadFile(Found->second));
                        if (Found->second.extension() == ".fnc") return Aot::Bundle::Load(Found->second)->Entry().Program;
                        return Self(Self, Found->second);
                    }
                }
#endif
                auto Decl = DefaultModulePath() / (std::string(Spec) + ".fdecl");
                if (std::filesystem::is_regular_file(Decl)) return CompileNativeDeclarations(ReadSource(Decl));
                const auto Library = NativeModules::LibraryPath(DefaultModulePath(), Spec);
                if (std::filesystem::is_regular_file(Library)) {
                    auto Text = NativeModules::Export(Spec, Library);
                    if (Text) return CompileNativeDeclarations(*Text);
                }
                return {};
            }
            auto Candidate = Canonical.parent_path() / FileModulePath::FromUtf8(Spec);
            if (Candidate.extension().empty()) Candidate += ".fe";
#if FEATHER_ENABLE_AOT
            if (Candidate.extension() == ".fnc" && std::filesystem::is_regular_file(Candidate))
                return Aot::Bundle::Load(Candidate)->Entry().Program;
#endif
            if (Candidate.extension() == ".fbc" && std::filesystem::is_regular_file(Candidate))
                return DeserializeProgram(ReadFile(Candidate));
            if (Candidate.extension() != ".fe") return {};
            if (!std::filesystem::is_regular_file(Candidate)) {
                Candidate.replace_extension(".fbc");
                if (std::filesystem::is_regular_file(Candidate)) return DeserializeProgram(ReadFile(Candidate));
#if FEATHER_ENABLE_AOT
                Candidate.replace_extension(".fnc");
                if (std::filesystem::is_regular_file(Candidate)) return Aot::Bundle::Load(Candidate)->Entry().Program;
#endif
                return {};
            }
            if (Active.contains(std::filesystem::canonical(Candidate))) return {};
            return Self(Self, Candidate);
        });
        Active.erase(Canonical);
        Cache.emplace(Canonical, P);
        return P;
    };
    return Load(Load, SourcePath);
}

CompiledProgram LoadSourceProgram(const std::filesystem::path& SourcePath) {
    auto BytecodePath = SourcePath;
    BytecodePath.replace_extension(".fbc");
    std::error_code Error;
    const bool HasBytecode = std::filesystem::is_regular_file(BytecodePath, Error);
    Error.clear();
    const auto SourceTime = std::filesystem::last_write_time(SourcePath, Error);
    if (!Error && HasBytecode) {
        Error.clear();
        const auto BytecodeTime = std::filesystem::last_write_time(BytecodePath, Error);
        if (!Error && BytecodeTime >= SourceTime) {
            try {
                const auto Size = std::filesystem::file_size(SourcePath);
                auto Cached = DeserializeProgram(ReadFile(BytecodePath), MaxFileBytes, Size);
                if (std::none_of(Cached.Program->Classes.begin(), Cached.Program->Classes.end(),
                    [](const auto& T){ return !T.ImportAlias.empty(); })) return Cached;
            } catch (const std::exception&) {
                // A cache is only an optimization. Compile the authoritative source below.
            }
        }
    }
    return CompileSourceFile(SourcePath);
}
#endif

} // namespace Feather::Cli
