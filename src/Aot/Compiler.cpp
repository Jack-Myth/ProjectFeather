#include "Compiler.hpp"
#include "Linker.hpp"
#include "LlvmEmitter.hpp"
#include <Feather/Export.hpp>
#include "../Cli/Support.hpp"
#include "../Cli/NativeModules.hpp"
#include "../FileModulePath.hpp"
#include <map>
#include <iostream>
#include <random>
#include <set>

namespace Feather::Aot {
namespace {
// The compiler lowers a static import to #("<literal>") in the initializer.
// Reading the verified instructions also works for bytecode-only projects.
std::vector<std::string> Imports(const CompiledProgram& Program) {
    const auto& Pool = Program.Program->Constants;
    const auto& Code = Pool.at(Program.Initializer).Function->Code;
    std::vector<std::string> Result;
    for (size_t N = 1; N < Code.size(); ++N) {
        const auto& Name = Code[N-1];
        const auto& Call = Code[N];
        if (Name.Code != Op::LoadConst || Pool[Name.Bx].Type != Constant::Kind::String) continue;
        if (Call.BC.C != 1) continue;
        if (Call.Code == Op::CallGlobal && Pool[Call.BC.B].Text == "#" && Name.A == Call.A)
            Result.push_back(Pool[Name.Bx].Text);
        if (N < 2 || Call.Code != Op::Call) continue;
        const auto& Global = Code[N-2];
        if (Global.Code == Op::GetGlobal && Pool[Global.Bx].Text == "#" &&
            Call.BC.B == Global.A && Name.A == Global.A + 1)
            Result.push_back(Pool[Name.Bx].Text);
    }
    return Result;
}
struct WorkDirectory {
    std::filesystem::path Path;
    explicit WorkDirectory(const std::filesystem::path& Parent) {
        std::random_device Random;
        do { Path = Parent / (".feather-aot-" + std::to_string(Random())); }
        while (!std::filesystem::create_directory(Path));
    }
    ~WorkDirectory() { std::error_code Error; std::filesystem::remove_all(Path, Error); }
};
}

static int CompileCommand(std::span<const std::filesystem::path> Arguments) {
    bool Standalone = false;
    std::filesystem::path Output, EntryArgument;
    std::vector<std::filesystem::path> Inputs;
    for (size_t I = 0; I < Arguments.size(); ++I) {
        const auto& A = Arguments[I];
        if (A == "--exe" || A == "--standalone") Standalone = true;
        else if (A == "-o") {
            if (++I == Arguments.size() || !Output.empty()) throw std::invalid_argument("expected one output path");
            Output = Arguments[I];
        } else if (A.native().starts_with('-')) throw std::invalid_argument("unknown AOT option");
        else {
            if (Inputs.empty()) EntryArgument = A;
            Inputs.push_back(std::filesystem::canonical(A));
        }
    }
    if (Inputs.empty() || (!Standalone && Inputs.size() != 1))
        throw std::invalid_argument("usage: featherc --aot [--exe] entry.fe [scripts...] [-o output]");
#ifdef _WIN32
    constexpr const char* ExecutableExtension = ".exe";
#else
    constexpr const char* ExecutableExtension = "";
#endif
    if (Output.empty()) Output = EntryArgument.replace_extension(Standalone ? ExecutableExtension : ".fnc");
    Output = std::filesystem::absolute(Output);
    const auto Root = Inputs.front().parent_path();
    std::vector<Script> Scripts;
    std::map<std::filesystem::path, std::string> ImportNames;
    Cli::NamedScriptPaths Extras;
    for (size_t I = 1; I < Inputs.size(); ++I) {
        auto Name = Cli::PathText(Inputs[I].stem());
        if (!Extras.emplace(Name, Inputs[I]).second && Extras.at(Name) != Inputs[I])
            Extras[Name].clear(); // Relative imports can still disambiguate these scripts.
    }
    std::set<std::filesystem::path> Seen;
    for (size_t N = 0; N < Inputs.size(); ++N) {
        const auto Path = Inputs[N];
        if (!Seen.insert(Path).second) continue;
        if (std::filesystem::exists(Output) && std::filesystem::equivalent(Output, Path))
            throw std::invalid_argument("input and output need distinct paths");
        CompiledProgram Program;
        if (Path.extension() == ".fe") Program = Cli::CompileSourceFile(Path, {}, &Extras);
        else if (Path.extension() == ".fbc") Program = DeserializeProgram(Cli::ReadFile(Path));
        else if (Standalone && N != 0 && Path.extension() == ".fnc") Program = Bundle::Load(Path)->Entry().Program;
        else throw std::invalid_argument("AOT input must be .fe or .fbc");
        if (Standalone) for (const auto& Spec : Imports(Program)) {
            const bool Relative = Spec.starts_with("./") || Spec.starts_with("../");
            if (!Relative && Spec.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789") != Spec.npos)
                continue;
            if (!Relative && (Spec == "vm" || Spec == "type" || Spec == "ffi" || Spec == "stdio" ||
                std::filesystem::is_regular_file(Cli::NativeModules::LibraryPath(Cli::DefaultModulePath(), Spec)))) continue;
            auto Next = (Relative ? Path.parent_path() : Cli::DefaultModulePath()) / FileModulePath::FromUtf8(Spec);
            if (!Relative && Extras.contains(Spec) && !Extras.at(Spec).empty()) Next = Extras.at(Spec);
            if (Next.extension().empty()) Next += Path.extension();
            if (Path.extension() == ".fbc" && Next.extension() == ".fe") Next.replace_extension(".fbc");
            if (!std::filesystem::is_regular_file(Next)) Next.replace_extension(".fbc");
            if (!std::filesystem::is_regular_file(Next)) Next.replace_extension(".fnc");
            if (std::filesystem::is_regular_file(Next)) {
                auto Canonical = std::filesystem::canonical(Next);
                Inputs.push_back(Canonical);
                if (!Relative) ImportNames.emplace(Canonical, Spec);
            }
            else if (Relative) throw std::runtime_error("missing static import: " + Spec);
        }
        auto Id = FileModulePath::Id(Root, Path);
        Scripts.push_back({std::move(Id), std::move(Program), {}});
    }
    for (auto& Script : Scripts) {
        auto Path = FileModulePath::Resolve(Root, Script.Path);
        if (!Path) continue;
        auto Name = ImportNames.find(*Path);
        if (Name != ImportNames.end()) Script.ImportName = Name->second;
    }
    WorkDirectory Work(Output.parent_path());
#ifdef _WIN32
    auto Object = Work.Path / "program.obj";
    auto Artifact = Work.Path / (Standalone ? "program.exe" : "program.fnc");
#else
    auto Object = Work.Path / "program.o";
    auto Artifact = Work.Path / (Standalone ? "program" : "program.fnc");
#endif
    EmitObject(Scripts, Object, Standalone);
    Link(Object, Artifact, Standalone);
    std::filesystem::rename(Artifact, Output);
    return 0;
}
}

extern "C" FEATHER_NATIVE_EXPORT FeatherAotCompile FeatherAotCompileV1;
extern "C" FEATHER_NATIVE_EXPORT int FeatherAotCompileV1(int Count,
    const std::filesystem::path::value_type* const* Arguments) noexcept {
    try {
        std::vector<std::filesystem::path> Paths(Arguments, Arguments + Count);
        return Feather::Aot::CompileCommand(Paths);
    } catch (const std::exception& Error) {
        std::cerr << "featherc: " << Error.what() << '\n';
    } catch (...) {
        std::cerr << "featherc: unexpected AOT compiler failure\n";
    }
    return 1;
}
