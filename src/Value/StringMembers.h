#pragma once
#include <Feather/Runtime.h>
#include <array>
#include <variant>

namespace Feather::StringMembers {
enum class Op { Equals, Contains, StartsWith, EndsWith, IndexOf, LastIndexOf, ByteAt, Substring, Split,
                Trim, TrimStart, TrimEnd, ToLower, ToUpper, Replace };

struct Method {
    Op Action;
    std::string_view Name;
    const char* Result;
    std::array<const char*, 2> Parameters{};
    bool OptionalLast = false;
    bool AcceptsCount(size_t Count) const {
        const unsigned Max = (Parameters[0] != nullptr) + (Parameters[1] != nullptr);
        return Count <= Max && Count >= Max - OptionalLast;
    }
};

std::variant<uint8_t, const char*> ByteAt(std::string_view Text, std::optional<double> Index);
std::variant<std::string_view, const char*> Substring(std::string_view Text, std::span<const std::optional<double>> Args);
Value Invoke(Vm& Machine, const Value& Receiver, const Method& M, std::span<const Value> Args);
const Method* Find(std::string_view Name);
Value Get(Vm& Machine, std::weak_ptr<void> Lifetime, Value Receiver, std::string_view Name);
}
