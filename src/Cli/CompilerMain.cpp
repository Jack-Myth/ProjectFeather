#include "Support.hpp"
#if (defined(_WIN64) && (defined(_M_X64) || defined(__x86_64__))) || (defined(__linux__) && defined(__x86_64__))
#define FEATHER_CLI_AOT_LOADER 1
#include "../Aot/Compiler.hpp"
#endif

#include <filesystem>
#include <iostream>
#include <string_view>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#elif defined(FEATHER_CLI_AOT_LOADER)
#include <dlfcn.h>
#endif

namespace {
#if defined(FEATHER_CLI_AOT_LOADER)
// Loaded only for AOT or usage discovery. The CLI keeps the module until process exit.
auto LoadAotCompiler(std::string* Diagnostic = nullptr) {
#ifdef _WIN32
    const auto Path = Feather::Cli::ExecutablePath().parent_path() / L"feather-aot.dll";
    const auto Backend = LoadLibraryExW(Path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!Backend) {
        if (Diagnostic) *Diagnostic = "Windows error " + std::to_string(GetLastError());
        return static_cast<FeatherAotCompile*>(nullptr);
    }
    return reinterpret_cast<FeatherAotCompile*>(GetProcAddress(Backend, "FeatherAotCompileV1"));
#else
    const auto Path = Feather::Cli::ExecutablePath().parent_path() / "feather-aot.so";
    const auto Backend = dlopen(Path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!Backend) {
        if (Diagnostic) *Diagnostic = dlerror();
        return static_cast<FeatherAotCompile*>(nullptr);
    }
    return reinterpret_cast<FeatherAotCompile*>(dlsym(Backend, "FeatherAotCompileV1"));
#endif
}
#endif
bool SameFile(const std::filesystem::path& A, const std::filesystem::path& B) {
    const bool ExistsA = std::filesystem::exists(A);
    const bool ExistsB = std::filesystem::exists(B);
    if (ExistsA || ExistsB) return ExistsA && ExistsB && std::filesystem::equivalent(A, B);
    const auto Left = std::filesystem::absolute(A);
    const auto Right = std::filesystem::absolute(B);
    if (!std::filesystem::equivalent(Left.parent_path(), Right.parent_path())) return false;
#ifdef _WIN32
    return CompareStringOrdinal(Left.filename().c_str(), -1, Right.filename().c_str(), -1, TRUE) == CSTR_EQUAL;
#else
    return Left.filename() == Right.filename();
#endif
}
}

#ifdef _WIN32
int wmain(int ArgCount, wchar_t** Arguments) {
    const bool HasOutput = ArgCount >= 3 && std::wstring_view(Arguments[2]) == L"-o";
    const bool HasSymbols = ArgCount == 6 && std::wstring_view(Arguments[4]) == L"--symbols";
#else
int main(int ArgCount, char** Arguments) {
    const bool HasOutput = ArgCount >= 3 && std::string_view(Arguments[2]) == "-o";
    const bool HasSymbols = ArgCount == 6 && std::string_view(Arguments[4]) == "--symbols";
#endif
#if defined(FEATHER_CLI_AOT_LOADER)
    if (ArgCount > 1 && std::filesystem::path(Arguments[1]) == "--aot") {
        std::string Error;
        if (auto Compile = LoadAotCompiler(&Error)) return Compile(ArgCount - 2, Arguments + 2);
        std::cerr << "featherc: AOT unavailable: cannot load a compatible feather-aot module beside featherc ("
                  << Error << ")\n";
        return 1;
    }
#endif
    if ((ArgCount != 4 && !HasSymbols) || !HasOutput) {
        std::cerr << "usage: featherc <source.fe> -o <program.fbc> [--symbols <program.fbs>]\n";
#if defined(FEATHER_CLI_AOT_LOADER)
        if (LoadAotCompiler())
            std::cerr << "       featherc --aot [--exe|--standalone] <entry.fe|entry.fbc> [scripts...] [-o output]\n";
#endif
        return 2;
    }
    auto SourcePath = std::filesystem::path(Arguments[1]);
    auto OutputPath = std::filesystem::path(Arguments[3]);
    auto SymbolPath = HasSymbols ? std::filesystem::path(Arguments[5]) : std::filesystem::path{};
    try {
        if (SameFile(SourcePath, OutputPath) ||
            (HasSymbols && (SameFile(SourcePath, SymbolPath) || SameFile(OutputPath, SymbolPath)))) {
            std::cerr << "featherc: source, bytecode and symbols need distinct paths\n";
            return 2;
        }
    } catch (const std::filesystem::filesystem_error& Failure) {
        std::cerr << "featherc: " << Failure.what() << '\n';
        return 2;
    }
    std::vector<std::uint8_t> Bytes;
    std::vector<std::uint8_t> Symbols;
    try {
        auto Source = Feather::Cli::ReadSource(SourcePath);
        auto Program = Feather::Cli::CompileSourceFile(SourcePath, Source);
        Bytes = Feather::SerializeProgram(Program, Feather::Cli::MaxFileBytes, Source.size());
        if (HasSymbols) Symbols = Feather::SerializeSymbols(Program);
    } catch (const std::exception& Failure) {
        std::cerr << "featherc: " << Feather::Cli::PathText(SourcePath) << ": "
                  << Failure.what() << '\n';
        return 1;
    }
    try {
        Feather::Cli::WriteFile(OutputPath, Bytes);
    } catch (const std::exception& Failure) {
        std::cerr << "featherc: " << Feather::Cli::PathText(OutputPath) << ": "
                  << Failure.what() << '\n';
        return 1;
    }
    if (HasSymbols) try {
        Feather::Cli::WriteFile(SymbolPath, Symbols);
    } catch (const std::exception& Failure) {
        std::cerr << "featherc: " << Feather::Cli::PathText(SymbolPath) << ": "
                  << Failure.what() << '\n';
        return 1;
    }
    return 0;
}
