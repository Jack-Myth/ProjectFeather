#include "FncLoader.h"
#include "Cpu.h"
#include "../Codegen/ObjectLayout.h"
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace Feather::Aot {
std::shared_ptr<const NativeImage> NativeImage::Load(const std::filesystem::path& Path) {
    const auto Absolute = std::filesystem::absolute(Path);
#ifdef _WIN32
    // Return malformed-image errors to the host without Windows displaying a modal dialog.
    const auto PreviousMode = GetThreadErrorMode();
    if (!SetThreadErrorMode(PreviousMode | SEM_FAILCRITICALERRORS, nullptr))
        throw std::system_error(GetLastError(), std::system_category(), "cannot set loader error mode");
    auto Handle = LoadLibraryW(Absolute.c_str());
    const auto Error = GetLastError();
    SetThreadErrorMode(PreviousMode, nullptr);
    if (!Handle) throw std::system_error(Error, std::system_category(), "cannot load .fnc");
    std::shared_ptr<void> Owner(Handle, [](void* P){ FreeLibrary(static_cast<HMODULE>(P)); });
    auto Symbol = GetProcAddress(Handle, "FeatherAotQueryModule");
#else
    auto Handle = dlopen(Absolute.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!Handle) throw std::runtime_error(dlerror());
    std::shared_ptr<void> Owner(Handle, dlclose);
    auto Symbol = dlsym(Handle, "FeatherAotQueryModule");
#endif
    if (!Symbol) throw std::runtime_error("missing FeatherAotQueryModule");
    using Query = const FeatherAotHeader* (*)();
    return ImageLoader::Open(reinterpret_cast<Query>(Symbol)(), std::move(Owner));
}

std::shared_ptr<const NativeImage> ImageLoader::Open(const FeatherAotHeader* Info, std::shared_ptr<void> Owner) {
    constexpr auto Target = CurrentTarget();
    if (!Info || !Target || Info->Magic != Magic || Info->Version != FormatVersion || Info->Target != Target ||
        Info->AbiVersion != FeatherRuntimeAbiVersion || Info->AbiSize != sizeof(FeatherRuntimeAbi) ||
        Info->Layout != NativeObjectLayout::Fingerprint() || Info->ModuleCount != 1 || !Info->Modules)
        throw std::runtime_error("incompatible .fnc format, target or runtime ABI");
    if (Info->IsaLevel != 1 && (Info->IsaLevel < 2 || Info->IsaLevel > HostIsaLevel()))
        throw std::runtime_error("unsupported .fnc x86-64 ISA level");
    const auto& M = *Info->Modules;
    if (!M.Path || !*M.Path || !M.Image || !M.ImageSize || M.ImageSize > (64u << 20) ||
        M.SymbolSize > (64u << 20) || (M.SymbolSize && !M.Symbols) || !M.Functions)
        throw std::runtime_error("invalid .fnc module");
    auto Program = DeserializeProgram({M.Image, M.ImageSize});
    if (M.SymbolSize) AttachSymbols(Program, {M.Symbols, M.SymbolSize});
    uint32_t Index = 0;
    for (uint32_t N = 0; N < Program.Program->Constants.size(); ++N) {
        const auto& C = Program.Program->Constants[N];
        if (C.Type != Constant::Kind::Function) continue;
        if (Index >= M.FunctionCount) throw std::runtime_error("missing .fnc function");
        const auto& F = M.Functions[Index++];
        if (!F.Entry || F.Constant != N || F.Instructions != C.Function->Code.size())
            throw std::runtime_error("invalid .fnc function binding");
    }
    if (Index != M.FunctionCount) throw std::runtime_error("excess .fnc functions");
    return std::shared_ptr<const NativeImage>(new NativeImage(std::move(Program),
        std::shared_ptr<const FeatherAotModule>(std::move(Owner), &M)));
}

void NativeImage::Bind(Vm& Machine, const std::string& Id) const {
    if (!(Id.empty() ? Machine.IsBuiltFrom(Program.Program) : Machine.LoadedModules.at(Id)->Source == Program.Program))
        throw std::logic_error("AOT binding belongs to another image");
    // The embedding API exposes mutable source modules. Match the VM's frozen
    // snapshot before installing any entry that assumes a particular window or PC.
    auto Frozen = Program;
    Frozen.Program = std::make_shared<Module>(*(Id.empty() ? Machine.Program : Machine.LoadedModules.at(Id)->Program));
    auto Bytes = SerializeProgram(Frozen);
    if (Bytes.size() != Descriptor->ImageSize || !std::equal(Bytes.begin(), Bytes.end(), Descriptor->Image))
        throw std::logic_error("bytecode changed before AOT binding");
    auto& Values = Id.empty() ? Machine.ConstantValues : Machine.LoadedModules.at(Id)->ConstantValues;
    struct BoundImage {
        std::shared_ptr<const void> Library;
        std::vector<const Codegen::SiteView*> Functions;
    };
    auto Bound = std::make_shared<BoundImage>();
    Bound->Library = Descriptor;
    Bound->Functions.resize(Values.size());
    for (uint32_t I = 0; I < Descriptor->FunctionCount; ++I) {
        const auto Index = Descriptor->Functions[I].Constant;
        auto& Runtime = *Values.at(Index).NativeBox()->Script;
        Runtime.BindSsaSites();
        Bound->Functions[Index] = &Runtime.Sites;
    }
    for (uint32_t I = 0; I < Descriptor->FunctionCount; ++I) {
        const auto& F = Descriptor->Functions[I];
        auto& Runtime = *Values.at(F.Constant).NativeBox()->Script;
        Runtime.Sites.Functions = Bound->Functions.data();
        Runtime.Sites.CallableEntry = F.CallableEntry;
        Runtime.Sites.ParameterCount = Runtime.Body->ParameterCount;
        Runtime.Sites.MayCollect = F.MayCollect != 0;
        Runtime.AotEntry = F.Entry;
        Runtime.CallbackContext.Functions = reinterpret_cast<const void* const*>(Bound->Functions.data());
        Runtime.CallbackEntry = F.CallbackEntry;
        Runtime.AotBinding = Bound;
    }
    Machine.ActivateAot();
}
}
