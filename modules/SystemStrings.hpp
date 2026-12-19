// 提供系统调用字符串的公共校验工具（禁止内嵌 NUL、环境变量名检查及 Win32 UTF-8/UTF-16 转换）。
#pragma once
#include <Feather/FileModulePath.hpp>
#include <stdexcept>

namespace Feather::SystemStrings
{
// 拒绝包含内嵌 NUL 字节的字符串，防止传递给 C/OS API 时发生静默截断。
inline const std::string& Checked(const std::string& Text)
{
    if (Text.find('\0') != std::string::npos)
        throw std::invalid_argument("embedded NUL");
    return Text;
}

// 校验环境变量名（不可为空且不可包含 '=' 或 NUL）。
inline const std::string& EnvName(const std::string& Name)
{
    if (Name.empty() || Name.find('=') != std::string::npos)
        throw std::invalid_argument("invalid environment variable name");
    return Checked(Name);
}

#ifdef _WIN32
// 将 UTF-8 字符串校验并转换为 Win32 宽字符串。
inline std::wstring Wide(const std::string& Text)
{
    return FileModulePath::FromUtf8(Checked(Text)).native();
}

// 将 Win32 宽字符串转换为 UTF-8 字符串。
inline std::string Utf8(const std::wstring& Text)
{
    return FileModulePath::ToUtf8(std::filesystem::path(Text));
}
#endif
} // namespace Feather::SystemStrings
