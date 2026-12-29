// Feather CLI 外部源码加载器：基于 feather.loaders.json（或 FEATHER_LOADER_URL）通过本地 HTTP/1.1 + JSON 协议
// 将自定义文件格式（如 .fgraph）实时转译为 Feather 源码，统一服务于 feather / featherc / featherc --lsp。
#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace Feather::Cli
{

// 外部加载器配置（命中的端点 URL 及配置文件所在根目录）
struct ExternalLoaderConfig
{
    std::string Url;
    std::filesystem::path RootDirectory;
};

// 外部加载器返回的转译结果（生成的 Feather 源码及可选 SourceMap）
struct ExternalLoadResult
{
    std::string Code;
    std::map<std::string, std::string> SourceMap;
};

// 按目标文件扩展名查找外部加载器（优先检查 FEATHER_LOADER_URL，其次向上查找 feather.loaders.json）
std::optional<ExternalLoaderConfig> FindExternalLoader(const std::filesystem::path& Path);

// 判断目标文件是否命中了任意外部加载器
bool HasExternalLoader(const std::filesystem::path& Path);

// 向外部加载器发起 HTTP/1.1 POST 请求并解析 JSON 响应，失败时抛出 std::runtime_error
ExternalLoadResult LoadExternalSource(const ExternalLoaderConfig& Config, const std::filesystem::path& FilePath,
                                      std::string_view Mode, std::string_view Specifier = {},
                                      std::optional<std::string_view> Content = {});

// 便捷封装：若目标文件配置了外部加载器则请求转译并返回结果，否则返回 nullopt
std::optional<ExternalLoadResult> TryLoadExternalSource(const std::filesystem::path& FilePath, std::string_view Mode,
                                                        std::string_view Specifier = {},
                                                        std::optional<std::string_view> Content = {});

} // namespace Feather::Cli
