#ifdef FEATHER_ENABLE_FFI
#include "../ForeignRuntime.hpp"
#endif
#include "NativeModules.hpp"
#include "Support.hpp"
#ifdef FEATHER_STANDALONE_HOST
#include "../../modules/stdio/StdIo.hpp"
#endif

#include <stdexcept>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <dlfcn.h>
#else
#include <dlfcn.h>
#endif

namespace Feather::Cli {
namespace {

std::string NativeSuffix() {
#ifdef _WIN32
    return ".felib.dll";
#elif defined(__APPLE__)
    return ".felib.dylib";
#else
    return ".felib.so";
#endif
}

std::shared_ptr<void> OpenLibrary(const std::filesystem::path& Path) {
#ifdef _WIN32
    auto* Handle = LoadLibraryExW(Path.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!Handle) throw std::runtime_error("cannot load Native module " + PathText(Path) +
                                           " (Windows error " + std::to_string(GetLastError()) + ")");
    return {Handle, [](void* Input) { FreeLibrary(static_cast<HMODULE>(Input)); }};
#else
    auto* Handle = dlopen(Path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!Handle) throw std::runtime_error("cannot load Native module " + PathText(Path) +
                                           ": " + dlerror());
    return {Handle, [](void* Input) { dlclose(Input); }};
#endif
}

template<class Entry> Entry FindEntry(void* Handle, const char* Name) {
#ifdef _WIN32
    auto* Symbol = GetProcAddress(static_cast<HMODULE>(Handle), Name);
#else
    auto* Symbol = dlsym(Handle, Name);
#endif
    return reinterpret_cast<Entry>(Symbol);
}

const NativeModuleDescriptor& DescriptorFor(void* Handle, std::string_view Name) {
    auto Entry = FindEntry<NativeModuleEntry>(Handle, NativeModuleEntryName);
    auto* Descriptor = Entry ? Entry() : nullptr;
    if (!Descriptor || Descriptor->Id == NativeModuleGuid{} || !Descriptor->Name ||
        Name != Descriptor->Name)
        throw std::runtime_error("invalid native module descriptor: " + std::string(Name));
    return *Descriptor;
}

} // namespace

NativeModules::NativeModules(std::istream& Input, std::ostream& Output)
    : Input(Input), Output(Output) {}

void NativeModules::ReleaseRoots() noexcept {
    ByName.clear();
    for (auto& Library : Libraries) Library.Root = {};
}

std::filesystem::path NativeModules::LibraryPath(const std::filesystem::path& Directory, std::string_view Name) {
    return Directory / (std::string(Name) + NativeSuffix());
}

std::optional<std::string> NativeModules::Export(std::string_view Name, const std::filesystem::path& Library) {
    if (Name == "ffi") return {};
    auto Handle = OpenLibrary(std::filesystem::canonical(Library));
    try {
        auto Register = FindEntry<NativeExportEntry>(Handle.get(), NativeExportEntryName);
        if (!Register) return {};
        const auto& Descriptor = DescriptorFor(Handle.get(), Name);
        NativeRegistry Registry(Descriptor.Id, Descriptor.Name);
        Register(Registry);
        return Registry.Declaration().Describe();
    } catch (const std::exception& Error) {
        // Copy the failure into a host exception before unloading the library.
        throw std::runtime_error("cannot export " + std::string(Name) + ": " + Error.what());
    } catch (...) {
        throw std::runtime_error("cannot export " + std::string(Name));
    }
}

std::optional<Value> NativeModules::Resolve(
    Vm& Machine, std::string_view Name, const std::vector<std::filesystem::path>& Paths,
    NativeModuleHost* Host) {
    if (auto Found = ByName.find(std::string(Name)); Found != ByName.end()) return Found->second;
#ifdef FEATHER_STANDALONE_HOST
    if (Name == "stdio")
        return ByName.emplace("stdio", StdIoLibrary(Machine, Input, Output).GetModule()).first->second;
#endif
    if (Name == "ffi") {
#ifdef FEATHER_ENABLE_FFI
        return ByName.emplace("ffi", Foreign::Utilities(Machine)).first->second;
#else
        return Value::Error("FFI is disabled in this build");
#endif
    }
    for (const auto& Directory : Paths) {
        auto Candidate = LibraryPath(Directory, Name);
        if (!std::filesystem::is_regular_file(Candidate)) continue;
        auto Path = std::filesystem::canonical(Candidate);
        auto LoadedHandle = Handles.find(Path);
        auto Handle = LoadedHandle == Handles.end() ? OpenLibrary(Path) : LoadedHandle->second;
        const auto& Descriptor = DescriptorFor(Handle.get(), Name);
        for (const auto& Library : Libraries)
            if (Library.Id == Descriptor.Id)
                throw std::runtime_error("duplicate Native module GUID: " + PathText(Path));
        // Create can install VM types and shutdown callbacks even if it fails.
        Handles.try_emplace(Path, Handle);
        auto Register = FindEntry<NativeExportEntry>(Handle.get(), NativeExportEntryName);
        NativeModuleContext Context{Machine, &Input, &Output, Host};
        Value Root;
        if (Register) {
            NativeRegistry Registry(Descriptor.Id, Descriptor.Name);
            Register(Registry);
            Root = Registry.Install(Machine);
            if (Descriptor.Create) {
                auto Status = Descriptor.Create(Context);
                if (Status.IsError()) return Status;
                if (Status.GetType() != ValueType::Null)
                    throw std::runtime_error("registered module initializer must return null: " + PathText(Path));
            }
        } else {
            if (!Descriptor.Create) throw std::runtime_error("module has no exports or initializer: " + PathText(Path));
            Root = Descriptor.Create(Context);
        }
        if (Root.IsError()) return Root;
        if (Root.GetType() != ValueType::Object || Root.IsScriptObject() ||
            Root.GetObjectType() != ObjectType::Host)
            throw std::runtime_error("Native module must return a Host object: " + PathText(Path));
        Libraries.push_back(Loaded{Descriptor.Id, std::string(Name), Root});
        ByName.emplace(std::string(Name), Root);
        return Root;
    }
    return std::nullopt;
}

} // namespace Feather::Cli
