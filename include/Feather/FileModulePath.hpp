#pragma once
// 提供文件系统路径与 Feather 逻辑模块 ID 之间的跨平台 UTF-8 互转与解析辅助函数。

#include <Feather/Config.h>
#include <algorithm>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace Feather::FileModulePath
{

// 判断路径扩展名是否为支持的 Feather 脚本/字节码/AOT 产物（.fe、.fbc 及启用 AOT 时的 .fnc）。
inline bool IsScriptFile(const std::filesystem::path& Path)
{
    const auto Extension = Path.extension();
#if FEATHER_ENABLE_AOT
    if (Extension == ".fnc")
        return true;
#endif
    return Extension == ".fe" || Extension == ".fbc";
}

inline std::filesystem::path FromUtf8(std::string_view Text)
{
    return std::filesystem::path(std::u8string(Text.begin(), Text.end()));
}

inline std::string ToUtf8(const std::filesystem::path& Path)
{
    auto Bytes = Path.u8string();
    return {Bytes.begin(), Bytes.end()};
}

// 将文件路径转换为相对于基准目录的规范化逻辑模块 ID（统一使用 '/' 分隔符）。
inline std::string Id(const std::filesystem::path& Directory, const std::filesystem::path& File)
{
    auto Relative = File.lexically_relative(Directory);
#ifdef _WIN32
    // Windows UNC 路径的 root_name 仅标识服务器，不同共享目录拥有各自的根，不可跨共享计算相对路径。
    if (!Relative.empty() && File.has_relative_path() && Directory.has_relative_path() &&
        File.root_name().native().size() > 2 && *File.relative_path().begin() != *Directory.relative_path().begin())
        Relative.clear();
#endif
    auto Text = ToUtf8(Relative.empty() ? File : Relative);
#ifdef _WIN32
    std::replace(Text.begin(), Text.end(), '\\', '/');
#endif
    if (!Relative.empty() && *Relative.begin() != "..")
        Text.insert(0, "./");
    return Text;
}

// 将相对模块 ID（以 "./" 或 "../" 开头）或绝对路径解析为文件系统路径；非文件路径 ID 返回空。
inline std::optional<std::filesystem::path> Resolve(const std::filesystem::path& Directory, std::string_view Id)
{
    auto Path = FromUtf8(Id);
    if (Id.starts_with("./") || Id.starts_with("../"))
        return (Directory / Path).lexically_normal();
    if (Path.is_absolute())
        return Path;
    return std::nullopt;
}

} // namespace Feather::FileModulePath
