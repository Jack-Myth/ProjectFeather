// 实现 .fnc 原生动态库的加载（LoadLibraryW / dlopen）、ABI 与 ISA 兼容性校验，
// 以及将 AOT 入口表安全绑定到目标 VM 实例（NativeImage::Bind）。
#include "FncLoader.h"
#include "Cpu.h"
#include "../Codegen/ObjectLayout.h"
#include <unordered_set>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace Feather::Aot
{
std::shared_ptr<const NativeImage> NativeImage::Load(const std::filesystem::path& Path)
{
    const auto Absolute = std::filesystem::absolute(Path);
#ifdef _WIN32
    // 抑制损坏镜像触发的 Windows 模态错误弹窗，将加载失败直接作为错误码返回给宿主。
    const auto PreviousMode = GetThreadErrorMode();
    if (!SetThreadErrorMode(PreviousMode | SEM_FAILCRITICALERRORS, nullptr))
        throw std::system_error(GetLastError(), std::system_category(), "cannot set loader error mode");
    auto Handle = LoadLibraryW(Absolute.c_str());
    const auto Error = GetLastError();
    SetThreadErrorMode(PreviousMode, nullptr);
    if (!Handle)
        throw std::system_error(Error, std::system_category(), "cannot load .fnc");
    std::shared_ptr<void> Owner(Handle, [](void* P) { FreeLibrary(static_cast<HMODULE>(P)); });
    auto Symbol = GetProcAddress(Handle, "FeatherAotQueryModule");
#else
    auto Handle = dlopen(Absolute.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!Handle)
        throw std::runtime_error(dlerror());
    std::shared_ptr<void> Owner(Handle, dlclose);
    auto Symbol = dlsym(Handle, "FeatherAotQueryModule");
#endif
    if (!Symbol)
        throw std::runtime_error("missing FeatherAotQueryModule");
    using Query = const FeatherAotHeader* (*)();
    return ImageLoader::Open(reinterpret_cast<Query>(Symbol)(), std::move(Owner));
}

namespace
{
void ValidateHeader(const FeatherAotHeader* Info, bool AllowMultiple)
{
    // 校验文件魔数、格式版本、目标平台、Runtime ABI、对象内存布局指纹及宿主 CPU ISA 等级
    constexpr auto Target = CurrentTarget();
    const bool CountOk = Info && (AllowMultiple ? Info->ModuleCount >= 1 : Info->ModuleCount == 1);
    if (!Info || !Target || Info->Magic != Magic || Info->Version != FormatVersion || Info->Target != Target ||
        Info->AbiVersion != FeatherRuntimeAbiVersion || Info->AbiSize != sizeof(FeatherRuntimeAbi) ||
        Info->Layout != NativeObjectLayout::Fingerprint() || !CountOk || !Info->Modules)
        throw std::runtime_error("incompatible .fnc format, target or runtime ABI");
    if (Info->IsaLevel != 1 && (Info->IsaLevel < 2 || Info->IsaLevel > HostIsaLevel()))
        throw std::runtime_error("unsupported .fnc x86-64 ISA level");
}

std::shared_ptr<const FeatherAotModule> AliasDescriptor(std::shared_ptr<void> Owner, const FeatherAotModule* Module)
{
    if (Owner)
        return std::shared_ptr<const FeatherAotModule>(std::move(Owner), Module);
    return std::shared_ptr<const FeatherAotModule>(Module, [](const FeatherAotModule*) {});
}

std::pair<CompiledProgram, std::shared_ptr<const FeatherAotModule>> OpenModule(const FeatherAotModule& M,
                                                                               std::shared_ptr<void> Owner)
{
    if (!M.Path || !*M.Path || !M.Image || !M.ImageSize || M.ImageSize > (64u << 20) || M.SymbolSize > (64u << 20) ||
        (M.SymbolSize && !M.Symbols) || !M.Functions || (M.Flags & ~FncFlagHasBytecode))
        throw std::runtime_error("invalid .fnc module");
    const bool HasBytecode = (M.Flags & FncFlagHasBytecode) != 0;
    auto Program = DeserializeProgram({M.Image, M.ImageSize});
    if (Program.Program->BytecodeStripped == HasBytecode)
        throw std::runtime_error("invalid .fnc bytecode flag");
    if (M.SymbolSize)
        AttachSymbols(Program, {M.Symbols, M.SymbolSize});
    uint32_t Index = 0;
    for (uint32_t N = 0; N < Program.Program->Constants.size(); ++N)
    {
        const auto& C = Program.Program->Constants[N];
        if (C.Type != Constant::Kind::Function)
            continue;
        if (Index >= M.FunctionCount)
            throw std::runtime_error("missing .fnc function");
        const auto& F = M.Functions[Index++];
        if (!F.Entry || F.Constant != N || F.Instructions != C.Function->InstructionCount())
            throw std::runtime_error("invalid .fnc function binding");
    }
    if (Index != M.FunctionCount)
        throw std::runtime_error("excess .fnc functions");
    return {std::move(Program), AliasDescriptor(std::move(Owner), &M)};
}
} // namespace

std::shared_ptr<const NativeImage> ImageLoader::Open(const FeatherAotHeader* Info, std::shared_ptr<void> Owner)
{
    ValidateHeader(Info, false);
    auto [Program, Descriptor] = OpenModule(*Info->Modules, std::move(Owner));
    return std::shared_ptr<const NativeImage>(new NativeImage(std::move(Program), std::move(Descriptor)));
}

NativeBundle NativeBundle::OpenStatic(const FeatherAotHeader* Info)
{
    ValidateHeader(Info, true);
    NativeBundle Bundle;
    {
        auto [Program, Descriptor] = OpenModule(Info->Modules[0], {});
        Bundle.Entry = std::shared_ptr<const NativeImage>(new NativeImage(std::move(Program), std::move(Descriptor)));
    }
    std::unordered_set<std::string> Seen;
    for (uint32_t I = 1; I < Info->ModuleCount; ++I)
    {
        const auto& M = Info->Modules[I];
        if (!M.Path || !*M.Path)
            throw std::runtime_error("invalid .fnc module");
        std::string Id(M.Path);
        if (!Seen.insert(Id).second)
            throw std::runtime_error("duplicate static AOT module: " + Id);
        auto [Program, Descriptor] = OpenModule(M, {});
        auto Image = std::shared_ptr<const NativeImage>(new NativeImage(std::move(Program), std::move(Descriptor)));
        Bundle.Modules.emplace_back(std::move(Id), std::move(Image));
    }
    return Bundle;
}

void NativeImage::Bind(Vm& Machine, const std::string& Id) const
{
    if (!(Id.empty() ? Machine.IsBuiltFrom(Program.Program) : Machine.LoadedModules.at(Id)->Source == Program.Program))
        throw std::logic_error("AOT binding belongs to another image");
    // 嵌入 API 允许在加载后修改源模块；安装假设固定窗口与 PC 偏移的 AOT 入口前，必须与 VM 的冻结快照逐字节比对。
    auto Frozen = Program;
    Frozen.Program = std::make_shared<Module>(*(Id.empty() ? Machine.Program : Machine.LoadedModules.at(Id)->Program));
    auto Bytes = SerializeProgram(Frozen);
    if (Bytes.size() != Descriptor->ImageSize || !std::equal(Bytes.begin(), Bytes.end(), Descriptor->Image))
        throw std::logic_error("bytecode changed before AOT binding");
    auto& Values = Id.empty() ? Machine.ConstantValues : Machine.LoadedModules.at(Id)->ConstantValues;

    // 绑定所有权容器：在 VM 存活期间保持底层动态库句柄与模块内 SiteView 查找表有效
    struct BoundImage
    {
        std::shared_ptr<const void> Library;
        std::vector<const Codegen::SiteView*> Functions;
    };

    auto Bound = std::make_shared<BoundImage>();
    Bound->Library = Descriptor;
    Bound->Functions.resize(Values.size());
    for (uint32_t I = 0; I < Descriptor->FunctionCount; ++I)
    {
        const auto Index = Descriptor->Functions[I].Constant;
        auto& Runtime = *Values.at(Index).NativeBox()->Script;
        Runtime.BindSsaSites();
        Bound->Functions[Index] = &Runtime.Sites;
    }
    for (uint32_t I = 0; I < Descriptor->FunctionCount; ++I)
    {
        const auto& F = Descriptor->Functions[I];
        auto& Runtime = *Values.at(F.Constant).NativeBox()->Script;
        Runtime.Sites.Functions = Bound->Functions.data();
        Runtime.Sites.CallableEntry = F.CallableEntry;
        Runtime.Sites.MayCollect = F.MayCollect != 0;
        Runtime.AotEntry = F.Entry;
        Runtime.CallbackContext.Functions = reinterpret_cast<const void* const*>(Bound->Functions.data());
        Runtime.CallbackEntry = F.CallbackEntry;
        Runtime.AotBinding = Bound;
    }
    Machine.ActivateAot();
}
} // namespace Feather::Aot
