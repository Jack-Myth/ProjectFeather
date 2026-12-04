#pragma once
#include <Feather/FileModulePath.hpp>
#include <stdexcept>

namespace Feather::SystemStrings {
inline const std::string& Checked(const std::string& Text) {
    if (Text.find('\0') != std::string::npos) throw std::invalid_argument("embedded NUL");
    return Text;
}

inline const std::string& EnvName(const std::string& Name) {
    if (Name.empty() || Name.find('=') != std::string::npos)
        throw std::invalid_argument("invalid environment variable name");
    return Checked(Name);
}

#ifdef _WIN32
inline std::wstring Wide(const std::string& Text) {
    return FileModulePath::FromUtf8(Checked(Text)).native();
}
inline std::string Utf8(const std::wstring& Text) {
    return FileModulePath::ToUtf8(std::filesystem::path(Text));
}
#endif
}
