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
} // namespace Feather
