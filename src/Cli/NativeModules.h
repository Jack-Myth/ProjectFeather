// Feather CLI 原生动态库模块管理器头文件：负责定位、加载 .felib 动态库并管理其生命周期与导出声明。
#pragma once

#include <Feather/NativeModule.h>

#include <filesystem>
#include <iosfwd>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Feather::Cli
{

// 由 CLI 宿主持有；必须在 Vm 之前构造、在 Vm 之后析构，以确保动态库代码与宿主对象生命周期安全。
class NativeModules final
{
public:
    NativeModules(std::istream& Input, std::ostream& Output);
    std::optional<Value> Resolve(Vm& Machine, std::string_view Name, const std::vector<std::filesystem::path>& Paths,
                                 NativeModuleHost* Host = nullptr);
    static std::optional<std::string> Export(std::string_view Name, const std::filesystem::path& Library);
    static std::filesystem::path LibraryPath(const std::filesystem::path& Directory, std::string_view Name);

    // 为 Worker VM 派生共享标准流但独立管理句柄与模块表的实例
    NativeModules Fork() const
    {
        return NativeModules(Input, Output);
    }

    void ReleaseRoots() noexcept;

private:
    struct Loaded
    {
        NativeModuleGuid Id;
        std::string Name;
        Value Root;
    };

    std::istream& Input;
    std::ostream& Output;
    std::unordered_map<std::filesystem::path, std::shared_ptr<void>> Handles;
    std::vector<Loaded> Libraries;
    std::unordered_map<std::string, Value> ByName;
};

} // namespace Feather::Cli
