// 词法层面的 ASCII 标识符与十进制数字字符判定工具。
#pragma once
#include <string_view>

namespace Feather
{
// 仅校验词法拼写规则，保留字由语法分析器处理。
constexpr bool IsDecimalDigit(char C)
{
    return C >= '0' && C <= '9';
}

constexpr bool IsIdentifierStart(char C)
{
    return (C >= 'a' && C <= 'z') || (C >= 'A' && C <= 'Z') || C == '_';
}

constexpr bool IsIdentifierPart(char C)
{
    return IsIdentifierStart(C) || IsDecimalDigit(C);
}

constexpr bool IsIdentifier(std::string_view Name)
{
    if (Name.empty() || !IsIdentifierStart(Name.front()))
        return false;
    for (char C : Name.substr(1))
        if (!IsIdentifierPart(C))
            return false;
    return true;
}

// 允许 ASCII 标识符或来自自定义语法（unicode_ident）的 UTF-8 非 ASCII 标识符（用于程序函数表与导出表校验）。
constexpr bool IsProgramIdentifier(std::string_view Name)
{
    if (Name.empty())
        return false;
    auto First = static_cast<unsigned char>(Name.front());
    if (!IsIdentifierStart(Name.front()) && First < 0x80)
        return false;
    for (char C : Name.substr(1))
    {
        auto U = static_cast<unsigned char>(C);
        if (!IsIdentifierPart(C) && U < 0x80)
            return false;
    }
    return true;
}
} // namespace Feather
