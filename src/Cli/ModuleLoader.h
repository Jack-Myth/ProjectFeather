// Feather CLI 运行期模块加载器头文件：实现脚本/字节码/AOT/原生模块解析、Worker VM 托管及宿主退出守卫。
#pragma once

#include "Support.h"
#include "NativeModules.h"

#include <memory>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Feather::Cli
{

// CLI 宿主模块加载器：负责响应 VM 的 import 请求、缓存已加载模块，并作为 NativeModuleHost 支持原生模块与 Worker VM
class ModuleLoader final : public NativeModuleHost, public std::enable_shared_from_this<ModuleLoader>
{
public:
    ModuleLoader(Vm& Machine, const std::filesystem::path& EntryPath, ModuleFileKind Kind, NativeModules& Native,
                 const CompiledProgram* EntryProgram = nullptr,
                 std::size_t ObjectLimit = std::numeric_limits<std::size_t>::max());
#if FEATHER_ENABLE_AOT
    void SetEntryImage(std::shared_ptr<const Aot::NativeImage> Input);
    void SetStaticModules(std::shared_ptr<const StaticModuleMap> Input);
#endif
    void InstallImport();
    void FinishNativeModules();
    void StopNativeModules() noexcept;
    std::vector<std::string> LoadedFiles() const;

private:
    Value Resolve(std::string_view Caller, std::string_view Specifier);
    Value LoadFile(const std::filesystem::path& Path, bool Initialize = true);
#if FEATHER_ENABLE_AOT
    Value LoadStatic(const std::string& Id, bool Initialize = true);
#endif
    Value LoadFunctionModule(const ScriptFunctionAddress& Address);
    void RunWorker(std::vector<std::string> Paths, NativeModuleGuid Owner, void* State,
                   const WorkerMain& Main) const override;
    void* GetWorkerState(NativeModuleGuid Owner) const noexcept override;
    Value DispatchScript(const ScriptFunctionAddress& Address, std::span<const std::uint8_t> Arguments) override;
    void RegisterShutdown(std::function<void()> Finish, std::function<void()> Stop) override;

#if FEATHER_ENABLE_AOT
    std::shared_ptr<const Aot::NativeImage> EntryImage;
    std::shared_ptr<const StaticModuleMap> StaticModules;
#endif
    Vm& Machine;
    std::filesystem::path RootPath;
    std::filesystem::path RootDirectory;
    ModuleFileKind Kind;
    NativeModules& Native;
    const CompiledProgram* EntryProgram;
    std::size_t ObjectLimit;
    const JitMode WorkerJitMode;
    std::unordered_map<std::string, CompiledProgram> Cache;
    std::unordered_map<std::string, std::filesystem::path> PathsById;
    NativeModuleGuid WorkerOwner{};
    void* WorkerState = nullptr;
    bool EntryInitialized = true;
    Value EntryError;
    std::exception_ptr EntryFailure;
    std::vector<std::pair<std::function<void()>, std::function<void()>>> Shutdown;
};

// RAII 守卫：在 VM 与动态库销毁前先停止原生模块回调并释放其持有的根对象引用
struct NativeExecutionGuard
{
    ModuleLoader& Loader;
    NativeModules& Native;

    ~NativeExecutionGuard()
    {
        Loader.StopNativeModules();
        Native.ReleaseRoots();
    }
};

} // namespace Feather::Cli
