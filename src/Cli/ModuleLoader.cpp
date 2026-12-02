#include "ModuleLoader.hpp"
#include "../FileModulePath.hpp"

#include <Feather/Import.hpp>

#include <algorithm>
#include <stdexcept>
#include <string>

namespace Feather::Cli {
namespace {
const char* ExtensionFor(ModuleFileKind Kind) {
#if FEATHER_ENABLE_AOT
    if (Kind == ModuleFileKind::Native) return ".fnc";
    if (Kind == ModuleFileKind::Bundled) return ".fe";
#endif
    return Kind == ModuleFileKind::Source ? ".fe" : ".fbc";
}

std::filesystem::path ModulePath(const std::filesystem::path& Path, [[maybe_unused]] ModuleFileKind Kind) {
#if FEATHER_ENABLE_AOT
    if (Kind == ModuleFileKind::Bundled) return Path.lexically_normal();
#endif
    return std::filesystem::canonical(Path);
}

bool BareName(std::string_view Name) {
    if (Name.empty()) return false;
    for (std::size_t I = 0; I < Name.size(); ++I) {
        char C = Name[I];
        bool Letter = (C >= 'a' && C <= 'z') || (C >= 'A' && C <= 'Z');
        bool Digit = C >= '0' && C <= '9';
        if (!Letter && C != '_' && !(I != 0 && Digit)) return false;
    }
    return true;
}
}

ModuleLoader::ModuleLoader(Vm& Machine, const std::filesystem::path& EntryPath,
                           ModuleFileKind Kind, NativeModules& Native,
                           const CompiledProgram* EntryProgram, std::size_t ObjectLimit)
    : Machine(Machine), RootPath(ModulePath(EntryPath, Kind)),
      RootDirectory(RootPath.parent_path()), Kind(Kind), Native(Native),
      EntryProgram(EntryProgram), ObjectLimit(ObjectLimit), WorkerJitMode(Machine.GetJitMode()) {
    Machine.SetModulePaths({PathText(DefaultModulePath())});
}

#if FEATHER_ENABLE_AOT
void ModuleLoader::SetBundle(std::shared_ptr<const Aot::Bundle> Input) {
    Bundle = std::move(Input);
    if (Bundle) Bundle->Entry().Bind(Machine);
}
#endif

void ModuleLoader::RunWorker(std::vector<std::string> Paths, NativeModuleGuid Owner,
                             void* State, const WorkerMain& Main) const {
    if (!EntryProgram) throw std::logic_error("host has no entry program for a worker VM");
    auto WorkerNative = Native.Fork();
    Vm WorkerVm(EntryProgram->Program, ObjectLimit);
    WorkerVm.SetJitMode(WorkerJitMode);
    auto Loader = std::make_shared<ModuleLoader>(WorkerVm, RootPath, Kind, WorkerNative,
                                                 EntryProgram, ObjectLimit);
#if FEATHER_ENABLE_AOT
    Loader->SetBundle(Bundle);
#endif
    NativeExecutionGuard Guard{*Loader, WorkerNative};
    Loader->WorkerOwner = Owner;
    Loader->WorkerState = State;
    Loader->EntryInitialized = false;
    WorkerVm.SetModulePaths(std::move(Paths));
    Loader->InstallImport();
    Main(*Loader);
    Loader->FinishNativeModules();
}

void* ModuleLoader::GetWorkerState(NativeModuleGuid Owner) const noexcept {
    return Owner == WorkerOwner ? WorkerState : nullptr;
}

void ModuleLoader::RegisterShutdown(std::function<void()> Finish, std::function<void()> Stop) {
    Shutdown.emplace_back(std::move(Finish), std::move(Stop));
}

void ModuleLoader::FinishNativeModules() {
    for (std::size_t I = 0; I < Shutdown.size(); ++I) {
        auto Finish = Shutdown[I].first;
        Finish();
    }
}

void ModuleLoader::StopNativeModules() noexcept {
    for (auto I = Shutdown.rbegin(); I != Shutdown.rend(); ++I) I->second();
    Shutdown.clear();
}

Value ModuleLoader::DispatchScript(const ScriptFunctionAddress& Address,
                                   std::span<const std::uint8_t> Arguments) {
    if (!Address.ModuleId.empty()) {
        auto Result = LoadFunctionModule(Address);
        if (Result.IsError()) return Result;
    } else if (!EntryInitialized) {
        if (EntryFailure) std::rethrow_exception(EntryFailure);
        if (EntryError.IsError()) return EntryError;
        try { EntryError = EntryProgram->Initialize(Machine); }
        catch (...) { EntryFailure = std::current_exception(); throw; }
        if (EntryError.IsError()) return EntryError;
        EntryError = {};
        EntryInitialized = true;
    }
    auto Values = Machine.DeserializeArguments(Arguments);
    return Address.ModuleId.empty() ? Machine.Run(Address.Constant, Values)
                                    : Machine.RunModule(Address.ModuleId, Address.Constant, Values);
}

Value ModuleLoader::LoadFunctionModule(const ScriptFunctionAddress& Address) {
    const auto& Id = Address.ModuleId;
    if (!Address.ModuleIdentity)
        throw std::invalid_argument("message module has no program identity");
    if (!Cache.contains(Id)) {
        auto Path = FileModulePath::Resolve(RootDirectory, Id);
        if (!Path)
            throw std::invalid_argument("message module has no file location: " + Id);
        LoadFile(*Path, false);
    }
    if (!Machine.IsModuleBuiltFrom(Id, nullptr, *Address.ModuleIdentity))
        throw std::runtime_error("message module differs from the sender's program: " + Id);
    return Machine.InitializeModule(Id, Cache.at(Id).Initializer);
}

std::vector<std::string> ModuleLoader::LoadedFiles() const {
    std::vector<std::string> Result;
    Result.reserve(Cache.size());
    for (const auto& [Id, _] : Cache) Result.push_back(Id);
    std::sort(Result.begin(), Result.end());
    return Result;
}

void ModuleLoader::InstallImport() {
    auto Self = shared_from_this();
    RegisterModuleImport(Machine,
        [Self](std::string_view Caller, std::string_view Specifier) {
            return Self->Resolve(Caller, Specifier);
        });
}

Value ModuleLoader::Resolve(std::string_view Caller, std::string_view Specifier) {
    if (Specifier == "type") return Machine.GetTypeModule();
    if (Specifier == "vm") return Machine.GetVmModule();
    auto CallerKind = Kind;
#if FEATHER_ENABLE_AOT
    // Mixed projects resolve extensionless imports relative to the calling image.
    if (!Caller.empty() || Kind == ModuleFileKind::Bundled) {
        auto Name = Caller.empty() ? std::string_view(Bundle->EntryPath) : Caller;
        CallerKind = Name.ends_with(".fnc") ? ModuleFileKind::Native :
                     Name.ends_with(".fbc") ? ModuleFileKind::Bytecode : ModuleFileKind::Source;
    }
#endif
    if (!Specifier.starts_with("./") && !Specifier.starts_with("../")) {
        if (!BareName(Specifier)) return Value::Error("invalid module name: " + std::string(Specifier));
        std::vector<std::filesystem::path> Paths;
        for (const auto& Directory : Machine.GetModulePaths()) Paths.push_back(FileModulePath::FromUtf8(Directory));
        if (auto Result = Native.Resolve(Machine, Specifier, Paths, this)) return *Result;
        auto Extension = ExtensionFor(CallerKind);
#if FEATHER_ENABLE_AOT
        if (Kind == ModuleFileKind::Bundled) {
            auto Found = Bundle->NamedModules.find(std::string(Specifier));
            if (Found != Bundle->NamedModules.end()) return LoadFile(FileModulePath::FromUtf8(Found->second));
            return Value::Error("module not found: " + std::string(Specifier));
        }
#endif
        for (const auto& Directory : Paths) {
            auto Candidate = Directory / (std::string(Specifier) + Extension);
            if (std::filesystem::is_regular_file(Candidate)) return LoadFile(Candidate);
#if FEATHER_ENABLE_AOT
            Candidate.replace_extension(CallerKind == ModuleFileKind::Native ? ".fbc" : ".fnc");
            if (std::filesystem::is_regular_file(Candidate)) return LoadFile(Candidate);
#endif
        }
        return Value::Error("module not found: " + std::string(Specifier));
    }

    auto Relative = FileModulePath::FromUtf8(Specifier);
    if (Relative.is_absolute()) throw std::invalid_argument("file import must be relative");
    auto Extension = ExtensionFor(CallerKind);
    if (Relative.extension().empty()) Relative += Extension;
    else if (CallerKind == ModuleFileKind::Bytecode && Relative.extension() == ".fe")
        Relative.replace_extension(".fbc");
#if FEATHER_ENABLE_AOT
    else if (CallerKind == ModuleFileKind::Native && (Relative.extension() == ".fe" || Relative.extension() == ".fbc"))
        Relative.replace_extension(".fnc");
#endif
    else if (Relative.extension() != Extension
#if FEATHER_ENABLE_AOT
             && Relative.extension() != ".fnc" && !(Kind == ModuleFileKind::Bundled && Relative.extension() == ".fbc")
#endif
    )
        throw std::invalid_argument("file import has the wrong extension for this runner");

    auto CallerPath = RootPath;
    if (!Caller.empty()) {
        auto Found = PathsById.find(std::string(Caller));
        if (Found == PathsById.end())
            throw std::logic_error("caller module has no file location");
        CallerPath = Found->second;
    }
    auto Candidate = CallerPath.parent_path() / Relative;
#if FEATHER_ENABLE_AOT
    if (Kind != ModuleFileKind::Bundled && !std::filesystem::is_regular_file(Candidate)) {
        auto Alternative = Candidate;
        Alternative.replace_extension(CallerKind == ModuleFileKind::Native ? ".fbc" : ".fnc");
        if (std::filesystem::is_regular_file(Alternative)) Candidate = Alternative;
    }
#endif
    return LoadFile(Candidate);
}

Value ModuleLoader::LoadFile(const std::filesystem::path& Candidate, bool Initialize) {
    auto Path = ModulePath(Candidate, Kind);
    auto Id = FileModulePath::Id(RootDirectory, Path);
#if FEATHER_ENABLE_AOT
    const Aot::NativeImage* Image = nullptr;
    std::shared_ptr<Aot::Bundle> NativeFile;
    if (Kind == ModuleFileKind::Bundled) {
        if (!Bundle->Images.contains(Id)) {
            Path.replace_extension(Path.extension() == ".fe" ? ".fbc" : ".fe");
            Id = FileModulePath::Id(RootDirectory, Path);
        }
        if (!Bundle->Images.contains(Id)) {
            Path.replace_extension(".fnc");
            Id = FileModulePath::Id(RootDirectory, Path);
        }
        auto Found = Bundle->Images.find(Id);
        if (Found == Bundle->Images.end()) throw std::runtime_error("script missing from executable: " + Id);
        Image = &Found->second;
    }
#endif
    if (Path == RootPath)
        throw std::invalid_argument("entry file cannot import itself as a module");
    if (auto Found = Cache.find(Id); Found != Cache.end()) {
        if (!Initialize) return Machine.GetModuleNamespace(Id);
        auto Result = Machine.InitializeModule(Id, Found->second.Initializer);
        return Result.IsError() ? Result : Machine.GetModuleNamespace(Id);
    }

    CompiledProgram Program;
    try {
#if FEATHER_ENABLE_AOT
        if (!Image && Path.extension() == ".fnc") {
            NativeFile = Aot::Bundle::Load(Path);
            Image = &NativeFile->Entry();
        }
        if (Image) Program = Image->Program;
        else
#endif
#ifdef FEATHER_CLI_SOURCE_LOADER
        Program = Path.extension() == ".fe" ? LoadSourceProgram(Path) :
            DeserializeProgram(ReadFile(Path));
#else
        Program = DeserializeProgram(ReadFile(Path));
#endif
    } catch (const std::exception& Failure) {
        throw std::runtime_error("module " + Id + ": " + Failure.what());
    }
    if (Program.UsesQuickOperators)
        throw std::runtime_error("module " + Id +
                                 ": quick operators require host-provided __quick_operator_ functions");
    Program.LoadInto(Machine, Id);
#if FEATHER_ENABLE_AOT
    if (Image) Image->Bind(Machine, Id);
#endif
    auto [Found, Inserted] = Cache.emplace(Id, std::move(Program));
    (void)Inserted;
    PathsById.emplace(Id, Path);
    if (!Initialize) return Machine.GetModuleNamespace(Id);
    auto Result = Machine.InitializeModule(Id, Found->second.Initializer);
    return Result.IsError() ? Result : Machine.GetModuleNamespace(Id);
}

} // namespace Feather::Cli
