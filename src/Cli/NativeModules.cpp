// Feather CLI 原生动态库模块加载实现：封装 Windows/macOS/Linux 动态库加载、符号查找、声明导出与宿主注册流程。
#include <Feather/Config.h>
#include "NativeModules.h"
#include "Support.h"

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

namespace Feather::Cli
{
namespace
{

// 返回当前平台的原生模块动态库后缀（.felib.dll / .felib.dylib / .felib.so）
std::string NativeSuffix()
{
#ifdef _WIN32
    return ".felib.dll";
#elif defined(__APPLE__)
    return ".felib.dylib";
#else
    return ".felib.so";
#endif
}

// 加载原生动态库并用 shared_ptr 自定义删除器管理卸载（Windows 限制搜索路径，Unix 使用 RTLD_NOW | RTLD_LOCAL）
std::shared_ptr<void> OpenLibrary(const std::filesystem::path& Path)
{
#ifdef _WIN32
    auto* Handle =
        LoadLibraryExW(Path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!Handle)
        throw std::runtime_error("cannot load Native module " + PathText(Path) + " (Windows error " +
                                 std::to_string(GetLastError()) + ")");
    return {Handle, [](void* Input) { FreeLibrary(static_cast<HMODULE>(Input)); }};
#else
    auto* Handle = dlopen(Path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!Handle)
        throw std::runtime_error("cannot load Native module " + PathText(Path) + ": " + dlerror());
    return {Handle, [](void* Input) { dlclose(Input); }};
#endif
}

template <class Entry> Entry FindEntry(void* Handle, const char* Name)
{
#ifdef _WIN32
    auto* Symbol = GetProcAddress(static_cast<HMODULE>(Handle), Name);
#else
    auto* Symbol = dlsym(Handle, Name);
#endif
    return reinterpret_cast<Entry>(Symbol);
}

// 查询并校验原生模块描述符入口，确保 GUID 有效且模块名与请求一致
const NativeModuleDescriptor& DescriptorFor(void* Handle, std::string_view Name)
{
    auto Entry = FindEntry<NativeModuleEntry>(Handle, NativeModuleEntryName);
    auto* Descriptor = Entry ? Entry() : nullptr;
    if (!Descriptor || Descriptor->Id == NativeModuleGuid{} || !Descriptor->Name || Name != Descriptor->Name)
        throw std::runtime_error("invalid native module descriptor: " + std::string(Name));
    return *Descriptor;
}

} // namespace

NativeModules::NativeModules(std::istream& Input, std::ostream& Output) : Input(Input), Output(Output)
{
}

void NativeModules::ReleaseRoots() noexcept
{
    ByName.clear();
    for (auto& Library : Libraries)
        Library.Root = {};
}

std::filesystem::path NativeModules::LibraryPath(const std::filesystem::path& Directory, std::string_view Name)
{
    return Directory / (std::string(Name) + NativeSuffix());
}

// 临时加载动态库并执行其导出注册入口，生成对应的 .fdecl 类型声明文本
std::optional<std::string> NativeModules::Export(std::string_view Name, const std::filesystem::path& Library)
{
    auto Handle = OpenLibrary(std::filesystem::canonical(Library));
    try
    {
        auto Register = FindEntry<NativeExportEntry>(Handle.get(), NativeExportEntryName);
        if (!Register)
            return {};
        const auto& Descriptor = DescriptorFor(Handle.get(), Name);
        NativeRegistry Registry(Descriptor.Id, Descriptor.Name);
        Register(Registry);
        return Registry.Declaration().Describe();
    }
    catch (const std::exception& Error)
    {
        // 在卸载动态库前将异常信息拷贝为宿主 std::runtime_error，避免悬空异常类型。
        throw std::runtime_error("cannot export " + std::string(Name) + ": " + Error.what());
    }
    catch (...)
    {
        throw std::runtime_error("cannot export " + std::string(Name));
    }
}

// 按模块名在搜索路径中查找并加载原生动态库，校验 GUID 唯一性、安装导出类型并执行初始化器
std::optional<Value> NativeModules::Resolve(Vm& Machine, std::string_view Name,
                                            const std::vector<std::filesystem::path>& Paths, NativeModuleHost* Host)
{
    if (auto Found = ByName.find(std::string(Name)); Found != ByName.end())
        return Found->second;
    for (const auto& Directory : Paths)
    {
        auto Candidate = LibraryPath(Directory, Name);
        if (!std::filesystem::is_regular_file(Candidate))
            continue;
        auto Path = std::filesystem::canonical(Candidate);
        auto LoadedHandle = Handles.find(Path);
        auto Handle = LoadedHandle == Handles.end() ? OpenLibrary(Path) : LoadedHandle->second;
        const auto& Descriptor = DescriptorFor(Handle.get(), Name);
        for (const auto& Library : Libraries)
            if (Library.Id == Descriptor.Id)
                throw std::runtime_error("duplicate Native module GUID: " + PathText(Path));
        // Create 可能在失败前已经向 VM 注册了类型或退出回调，因此必须先保留动态库句柄。
        Handles.try_emplace(Path, Handle);
        auto Register = FindEntry<NativeExportEntry>(Handle.get(), NativeExportEntryName);
        NativeModuleContext Context{Machine, &Input, &Output, Host};
        Value Root;
        if (Register)
        {
            NativeRegistry Registry(Descriptor.Id, Descriptor.Name);
            Register(Registry);
            Root = Registry.Install(Machine);
            if (Descriptor.Create)
            {
                auto Status = Descriptor.Create(Context);
                if (Status.IsError())
                    return Status;
                if (Status.GetType() != ValueType::Null)
                    throw std::runtime_error("registered module initializer must return null: " + PathText(Path));
            }
        }
        else
        {
            if (!Descriptor.Create)
                throw std::runtime_error("module has no exports or initializer: " + PathText(Path));
            Root = Descriptor.Create(Context);
        }
        if (Root.IsError())
            return Root;
        if (Root.GetType() != ValueType::Object || Root.IsScriptObject() || Root.GetObjectType() != ObjectType::Host)
            throw std::runtime_error("Native module must return a Host object: " + PathText(Path));
        Libraries.push_back(Loaded{Descriptor.Id, std::string(Name), Root});
        ByName.emplace(std::string(Name), Root);
        return Root;
    }
    return std::nullopt;
}

} // namespace Feather::Cli
