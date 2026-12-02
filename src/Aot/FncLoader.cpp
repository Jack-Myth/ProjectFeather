#include "FncLoader.hpp"
#include "../Vm/Internal.hpp"
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace Feather::Aot {
std::shared_ptr<Bundle> Bundle::Load(const std::filesystem::path& Path) {
    const auto Absolute = std::filesystem::absolute(Path);
#ifdef _WIN32
    auto Handle = LoadLibraryW(Absolute.c_str());
    if (!Handle) throw std::runtime_error("cannot load .fnc (Windows error " + std::to_string(GetLastError()) + ")");
    std::shared_ptr<void> Owner(Handle, [](void* P){ FreeLibrary(static_cast<HMODULE>(P)); });
    auto Symbol = GetProcAddress(Handle, "FeatherAotQueryModule");
#else
    auto Handle = dlopen(Absolute.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!Handle) throw std::runtime_error(dlerror());
    std::shared_ptr<void> Owner(Handle, dlclose);
    auto Symbol = dlsym(Handle, "FeatherAotQueryModule");
#endif
    if (!Symbol) throw std::runtime_error("missing FeatherAotQueryModule");
    using Query = const FeatherAotBundle* (*)();
    return Open(reinterpret_cast<Query>(Symbol)(), std::move(Owner));
}

std::shared_ptr<Bundle> Bundle::Open(const FeatherAotBundle* Info, std::shared_ptr<void> Owner) {
    const auto& Abi = *FeatherGetRuntimeAbi();
#if defined(_WIN32) && defined(_M_X64)
    constexpr auto Target = WindowsX64;
#else
    constexpr uint32_t Target = 0;
#endif
    if (!Info || Info->Magic != Magic || Info->Version != FormatVersion || Info->Target != Target ||
        Info->AbiVersion != Abi.Version || Info->AbiSize > Abi.StructSize || !Info->ModuleCount ||
        Info->ModuleCount > 65536 || !Info->Modules)
        throw std::runtime_error("incompatible .fnc format, target or runtime ABI");
    auto Result = std::make_shared<Bundle>();
    for (uint32_t I = 0; I < Info->ModuleCount; ++I) {
        const auto& M = Info->Modules[I];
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
        if (!I) Result->EntryPath = M.Path;
        if (M.ImportName && *M.ImportName && !Result->NamedModules.emplace(M.ImportName, M.Path).second)
            throw std::runtime_error("duplicate bundled import name");
        if (!Result->Images.emplace(M.Path, NativeImage{std::move(Program), &M, Owner}).second)
            throw std::runtime_error("duplicate bundled script path");
    }
    return Result;
}

void NativeImage::Bind(Vm& Machine, const std::string& Id) const {
    if (!(Id.empty() ? Machine.IsBuiltFrom(Program.Program) : Machine.LoadedModules.at(Id)->Source == Program.Program))
        throw std::logic_error("AOT binding belongs to another image");
    // The embedding API exposes mutable source modules. Match the VM's frozen
    // snapshot before installing any entry that assumes a particular window or PC.
    auto Frozen = Program;
    Frozen.Program = Id.empty() ? Machine.Program : Machine.LoadedModules.at(Id)->Program;
    auto Bytes = SerializeProgram(Frozen);
    if (Bytes.size() != Descriptor->ImageSize || !std::equal(Bytes.begin(), Bytes.end(), Descriptor->Image))
        throw std::logic_error("bytecode changed before AOT binding");
    auto& Values = Id.empty() ? Machine.ConstantValues : Machine.LoadedModules.at(Id)->ConstantValues;
    for (uint32_t I = 0; I < Descriptor->FunctionCount; ++I) {
        const auto& F = Descriptor->Functions[I];
        auto& Runtime = *Values.at(F.Constant).NativeBox()->Script;
        Runtime.AotLibrary = Library;
#ifdef FEATHER_TYPE_CONTRACTS
        if (!Runtime.Body->ParameterTypes.empty()) continue;
#endif
        static_assert(sizeof(FunctionRuntime::ShapeSite) == sizeof(FeatherFieldSite));
        static_assert(offsetof(FunctionRuntime::ShapeSite, Index) == offsetof(FeatherFieldSite, Slot));
        static_assert(offsetof(FunctionRuntime::ShapeSite, AcceptedTypes) == offsetof(FeatherFieldSite, Types));
        static_assert(sizeof(FunctionRuntime::Method) == 4 * sizeof(FeatherMethodEntry));
        static_assert(offsetof(FunctionRuntime::MethodEntry, Target) == offsetof(FeatherMethodEntry, Target));
        for (const auto& Instruction : Runtime.Body->Code) {
            switch (Instruction.Code) {
            case Op::GetGlobal: case Op::SetGlobal: case Op::CallGlobal:
                if (Runtime.GlobalCache.empty()) Runtime.GlobalCache.resize(F.Instructions);
                break;
            case Op::GetField: case Op::SetField: case Op::CheckType:
                if (Runtime.ShapeCache.empty()) Runtime.ShapeCache.resize(F.Instructions);
                break;
            case Op::ResolveMethod:
                if (Runtime.MethodCache.empty()) Runtime.MethodCache.resize(F.Instructions);
                break;
            default: break;
            }
        }
        Runtime.AotSites = {reinterpret_cast<const void*>(F.Entry), Runtime.GlobalCache.data(),
                            Runtime.ShapeCache.data(), Runtime.MethodCache.data(), &FunctionRuntime::Method::ArrayReceiver};
        Runtime.AotEntry = F.Entry;
    }
    Machine.ActivateAot();
}
}
