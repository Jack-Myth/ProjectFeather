#pragma once
#include <string_view>

namespace Feather {
// Lexical spelling only. The parser handles reserved words.
constexpr bool IsDecimalDigit(char C) { return C >= '0' && C <= '9'; }
constexpr bool IsIdentifierStart(char C) {
    return (C >= 'a' && C <= 'z') || (C >= 'A' && C <= 'Z') || C == '_';
}
constexpr bool IsIdentifierPart(char C) { return IsIdentifierStart(C) || IsDecimalDigit(C); }
constexpr bool IsIdentifier(std::string_view Name) {
    if (Name.empty() || !IsIdentifierStart(Name.front())) return false;
    for (char C : Name.substr(1)) if (!IsIdentifierPart(C)) return false;
    return true;
}
} // namespace Feather
