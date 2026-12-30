// Feather CLI 运行期模块加载器实现：解析内置/原生/文件模块导入、按需加载与初始化模块，并托管独立 Worker VM。
#include "ModuleLoader.h"
#ifdef FEATHER_CLI_SOURCE_LOADER
#include "ExternalLoader.h"
#endif
#include "../Identifier.hpp"
#include <Feather/FileModulePath.hpp>

#include <Feather/Import.h>

#include <algorithm>
#include <stdexcept>
#include <string>

namespace Feather::Cli
{
namespace
{
const char* ExtensionFor(ModuleFileKind Kind)
{
#if FEATHER_ENABLE_AOT
    if (Kind == ModuleFileKind::Native)
        return ".fnc";
#endif
    return Kind == ModuleFileKind::Source ? ".fe" : ".fbc";
}

} // namespace

ModuleLoader::ModuleLoader(Vm& Machine, const std::filesystem::path& EntryPath, ModuleFileKind Kind,
                           NativeModules& Native, const CompiledProgram* EntryProgram, std::size_t ObjectLimit)
    : Machine(Machine), RootPath(std::filesystem::canonical(EntryPath)), RootDirectory(RootPath.parent_path()),
      Kind(Kind), Native(Native), EntryProgram(EntryProgram), ObjectLimit(ObjectLimit),
      WorkerJitMode(Machine.GetJitMode())
{
    Machine.SetModulePaths({PathText(DefaultModulePath())});
}

#if FEATHER_ENABLE_AOT
void ModuleLoader::SetEntryImage(std::shared_ptr<const Aot::NativeImage> Input)
{
    EntryImage = std::move(Input);
    if (EntryImage)
        EntryImage->Bind(Machine);
}

void ModuleLoader::SetStaticModules(std::shared_ptr<const StaticModuleMap> Input)
{
    StaticModules = std::move(Input);
}

static std::string ResolveLogicalModuleId(std::string_view Caller, const std::filesystem::path& Relative)
{
    auto Base = Caller.empty() ? std::filesystem::path(".") : FileModulePath::FromUtf8(Caller).parent_path();
    auto Combined = (Base / Relative).lexically_normal();
    auto Text = FileModulePath::ToUtf8(Combined);
#ifdef _WIN32
    std::replace(Text.begin(), Text.end(), '\\', '/');
#endif
    if (!Text.starts_with("./") && !Text.starts_with("../"))
        Text.insert(0, "./");
    return Text;
}
#endif

// 启动隔离的 Worker VM：派生原生模块环境、复用入口程序与 AOT 镜像，并在完成后执行原生模块收尾
void ModuleLoader::RunWorker(std::vector<std::string> Paths, NativeModuleGuid Owner, void* State,
                             const WorkerMain& Main) const
{
    if (!EntryProgram)
        throw std::logic_error("host has no entry program for a worker VM");
    auto WorkerNative = Native.Fork();
    Vm WorkerVm(EntryProgram->Program, ObjectLimit);
    WorkerVm.SetScriptArgs(Machine.GetScriptArgs());
    WorkerVm.SetJitMode(WorkerJitMode);
    auto Loader = std::make_shared<ModuleLoader>(WorkerVm, RootPath, Kind, WorkerNative, EntryProgram, ObjectLimit);
#if FEATHER_ENABLE_AOT
    Loader->SetEntryImage(EntryImage);
    Loader->SetStaticModules(StaticModules);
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

void* ModuleLoader::GetWorkerState(NativeModuleGuid Owner) const noexcept
{
    return Owner == WorkerOwner ? WorkerState : nullptr;
}

void ModuleLoader::RegisterShutdown(std::function<void()> Finish, std::function<void()> Stop)
{
    Shutdown.emplace_back(std::move(Finish), std::move(Stop));
}

void ModuleLoader::FinishNativeModules()
{
    for (std::size_t I = 0; I < Shutdown.size(); ++I)
    {
        auto Finish = Shutdown[I].first;
        Finish();
    }
}

// 逆序执行已注册的原生模块强制停止回调，用于宿主销毁前清理资源
void ModuleLoader::StopNativeModules() noexcept
{
    for (auto I = Shutdown.rbegin(); I != Shutdown.rend(); ++I)
        I->second();
    Shutdown.clear();
}

// 跨 VM/异步回调分发脚本函数：按需懒加载目标模块或入口程序初始化器，再反序列化参数并调用
Value ModuleLoader::DispatchScript(const ScriptFunctionAddress& Address, std::span<const std::uint8_t> Arguments)
{
    if (!Address.ModuleId.empty())
    {
        auto Result = LoadFunctionModule(Address);
        if (Result.IsError())
            return Result;
    }
    else if (!EntryInitialized)
    {
        if (EntryFailure)
            std::rethrow_exception(EntryFailure);
        if (EntryError.IsError())
            return EntryError;
        try
        {
            EntryError = EntryProgram->Initialize(Machine);
        }
        catch (...)
        {
            EntryFailure = std::current_exception();
            throw;
        }
        if (EntryError.IsError())
            return EntryError;
        EntryError = {};
        EntryInitialized = true;
    }
    auto Values = Machine.DeserializeArguments(Arguments);
    return Address.ModuleId.empty() ? Machine.Run(Address.Constant, Values)
                                    : Machine.RunModule(Address.ModuleId, Address.Constant, Values);
}

// 加载消息中携带的脚本函数所属模块，并校验其程序标识与发送方一致
Value ModuleLoader::LoadFunctionModule(const ScriptFunctionAddress& Address)
{
    const auto& Id = Address.ModuleId;
    if (!Address.ModuleIdentity)
        throw std::invalid_argument("message module has no program identity");
    if (!Cache.contains(Id))
    {
#if FEATHER_ENABLE_AOT
        if (StaticModules && StaticModules->contains(Id))
        {
            LoadStatic(Id, false);
        }
        else
#endif
        {
            auto Path = FileModulePath::Resolve(RootDirectory, Id);
            if (!Path)
                throw std::invalid_argument("message module has no file location: " + Id);
            LoadFile(*Path, false);
        }
    }
    if (!Machine.IsModuleBuiltFrom(Id, nullptr, *Address.ModuleIdentity))
        throw std::runtime_error("message module differs from the sender's program: " + Id);
    return Machine.InitializeModule(Id, Cache.at(Id).Initializer);
}

std::vector<std::string> ModuleLoader::LoadedFiles() const
{
    std::vector<std::string> Result;
    Result.reserve(Cache.size());
    for (const auto& [Id, _] : Cache)
        Result.push_back(Id);
    std::sort(Result.begin(), Result.end());
    return Result;
}

void ModuleLoader::InstallImport()
{
    auto Self = shared_from_this();
    RegisterModuleImport(Machine, [Self](std::string_view Caller, std::string_view Specifier)
                         { return Self->Resolve(Caller, Specifier); });
}

// 解析 import 声明：依次处理内置模块(type/vm)、搜索路径中的原生与脚本模块，以及相对路径文件模块
Value ModuleLoader::Resolve(std::string_view Caller, std::string_view Specifier)
{
    if (Specifier == "type")
        return Machine.GetTypeModule();
    if (Specifier == "vm")
        return Machine.GetVmModule();
    auto CallerKind = Kind;
#if FEATHER_ENABLE_AOT
    // 混合项目（.fe/.fbc/.fnc 并存）中，无扩展名导入按调用方自身的文件类型决定默认扩展名。
    if (!Caller.empty())
    {
        CallerKind = Caller.ends_with(".fnc")   ? ModuleFileKind::Native
                     : Caller.ends_with(".fbc") ? ModuleFileKind::Bytecode
                                                : ModuleFileKind::Source;
    }
#endif
    if (!Specifier.starts_with("./") && !Specifier.starts_with("../"))
    {
        if (!IsIdentifier(Specifier))
            return Value::Error("invalid module name: " + std::string(Specifier));
#if FEATHER_ENABLE_AOT
        if (StaticModules && StaticModules->contains(std::string(Specifier)))
            return LoadStatic(std::string(Specifier));
#endif
        std::vector<std::filesystem::path> Paths;
        for (const auto& Directory : Machine.GetModulePaths())
            Paths.push_back(FileModulePath::FromUtf8(Directory));
        if (auto Result = Native.Resolve(Machine, Specifier, Paths, this))
            return *Result;
        auto Extension = ExtensionFor(CallerKind);
        for (const auto& Directory : Paths)
        {
            auto Candidate = Directory / (std::string(Specifier) + Extension);
            if (std::filesystem::is_regular_file(Candidate))
                return LoadFile(Candidate);
#if FEATHER_ENABLE_AOT && FEATHER_ENABLE_INTERPRETER
            Candidate.replace_extension(CallerKind == ModuleFileKind::Native ? ".fbc" : ".fnc");
            if (std::filesystem::is_regular_file(Candidate))
                return LoadFile(Candidate);
#endif
        }
        return Value::Error("module not found: " + std::string(Specifier));
    }

    auto CallerPath = RootPath;
    if (!Caller.empty())
    {
        auto Found = PathsById.find(std::string(Caller));
        if (Found == PathsById.end())
            throw std::logic_error("caller module has no file location");
        CallerPath = Found->second;
    }

    auto Relative = FileModulePath::FromUtf8(Specifier);
    if (Relative.is_absolute())
        throw std::invalid_argument("file import must be relative");
    auto Extension = ExtensionFor(CallerKind);
    bool IsExternalImport = false;
    if (Relative.extension().empty())
        Relative += Extension;
    else if (CallerKind == ModuleFileKind::Bytecode && Relative.extension() == ".fe")
        Relative.replace_extension(".fbc");
#if FEATHER_ENABLE_AOT
    else if (CallerKind == ModuleFileKind::Native && (Relative.extension() == ".fe" || Relative.extension() == ".fbc"))
        Relative.replace_extension(".fnc");
#endif
    else if (Relative.extension() != Extension
#if FEATHER_ENABLE_AOT
             && Relative.extension() != ".fnc"
#endif
    )
    {
#ifdef FEATHER_CLI_SOURCE_LOADER
        if (HasExternalLoader(CallerPath.parent_path() / Relative))
            IsExternalImport = true;
        else
#endif
            throw std::invalid_argument("file import has the wrong extension for this runner");
    }

    auto Candidate = CallerPath.parent_path() / Relative;
#if FEATHER_ENABLE_AOT
    if (StaticModules)
    {
        auto LogicalId = ResolveLogicalModuleId(Caller, Relative);
        if (StaticModules->contains(LogicalId))
            return LoadStatic(LogicalId);
    }
#endif
#if FEATHER_ENABLE_AOT && FEATHER_ENABLE_INTERPRETER
    if (!IsExternalImport && !std::filesystem::is_regular_file(Candidate))
    {
        auto Alternative = Candidate;
        Alternative.replace_extension(CallerKind == ModuleFileKind::Native ? ".fbc" : ".fnc");
        if (std::filesystem::is_regular_file(Alternative))
            Candidate = Alternative;
    }
#endif
    (void)IsExternalImport;
    return LoadFile(Candidate);
}

// 按规范路径加载单个模块文件（.fnc/.fbc/.fe），校验并注册到 VM 后按需运行初始化器并返回命名空间对象
Value ModuleLoader::LoadFile(const std::filesystem::path& Candidate, bool Initialize)
{
    auto Path = std::filesystem::canonical(Candidate);
    auto Id = FileModulePath::Id(RootDirectory, Path);
#if FEATHER_ENABLE_AOT
    std::shared_ptr<const Aot::NativeImage> Image;
#endif
    if (Path == RootPath)
        throw std::invalid_argument("entry file cannot import itself as a module");
    auto Namespace = [&](const CompiledProgram& Module)
    {
        if (Initialize)
        {
            auto Result = Machine.InitializeModule(Id, Module.Initializer);
            if (Result.IsError())
                return Result;
        }
        return Machine.GetModuleNamespace(Id);
    };
    if (auto Found = Cache.find(Id); Found != Cache.end())
        return Namespace(Found->second);

    CompiledProgram Program;
    try
    {
#if FEATHER_ENABLE_AOT
        if (Path.extension() == ".fnc")
        {
            Image = Aot::NativeImage::Load(Path);
            Program = Image->Program;
        }
        else
#endif
#if !FEATHER_ENABLE_INTERPRETER
            throw std::runtime_error("interpreter is disabled; load a bytecode-free .fnc module");
#elif defined(FEATHER_CLI_SOURCE_LOADER)
        if (Path.extension() == ".fe")
            Program = LoadSourceProgram(Path);
        else if (auto Ext = TryLoadExternalSource(Path, "run", Id))
            Program = CompileSourceFile(Path, Ext->Code);
        else
            Program = DeserializeProgram(ReadFile(Path));
#else
        Program = DeserializeProgram(ReadFile(Path));
#endif
    }
    catch (const std::exception& Failure)
    {
        throw std::runtime_error("module " + Id + ": " + Failure.what());
    }
    if (Program.UsesQuickOperators)
        throw std::runtime_error("module " + Id +
                                 ": quick operators require host-provided __quick_operator_ functions");
    Program.LoadInto(Machine, Id);
#if FEATHER_ENABLE_AOT
    if (Image)
        Image->Bind(Machine, Id);
#endif
    auto [Found, Inserted] = Cache.emplace(Id, std::move(Program));
    (void)Inserted;
    PathsById.emplace(Id, Path);
    return Namespace(Found->second);
}

#if FEATHER_ENABLE_AOT
Value ModuleLoader::LoadStatic(const std::string& Id, bool Initialize)
{
    auto Namespace = [&](const CompiledProgram& Module)
    {
        if (Initialize)
        {
            auto Result = Machine.InitializeModule(Id, Module.Initializer);
            if (Result.IsError())
                return Result;
        }
        return Machine.GetModuleNamespace(Id);
    };
    if (auto Found = Cache.find(Id); Found != Cache.end())
        return Namespace(Found->second);
    const auto& Image = StaticModules->at(Id);
    CompiledProgram Program = Image->Program;
    if (Program.UsesQuickOperators)
        throw std::runtime_error("module " + Id +
                                 ": quick operators require host-provided __quick_operator_ functions");
    Program.LoadInto(Machine, Id);
    Image->Bind(Machine, Id);
    auto [Found, Inserted] = Cache.emplace(Id, std::move(Program));
    (void)Inserted;
    if (auto VirtualPath = FileModulePath::Resolve(RootDirectory, Id))
        PathsById.emplace(Id, *VirtualPath);
    return Namespace(Found->second);
}
#endif

} // namespace Feather::Cli
