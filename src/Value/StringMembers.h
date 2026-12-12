#pragma once
#include "BuiltinMethod.h"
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
    unsigned Required, Count;
    constexpr Method(Op Action, std::string_view Name, const char* Result,
                     std::array<const char*, 2> Params = {}, bool OptionalLast = false)
        : Action(Action), Name(Name), Result(Result), Parameters(Params),
          Required(unsigned(Params[0] != nullptr) + unsigned(Params[1] != nullptr) - OptionalLast),
          Count(Required + OptionalLast) {}
    bool AcceptsCount(size_t N) const { return N >= Required && N <= Count; }
};

std::variant<uint8_t, const char*> ByteAt(std::string_view Text, std::optional<double> Index);
std::variant<std::string_view, const char*> Substring(std::string_view Text, std::span<const std::optional<double>> Args);
Value Invoke(Vm& Machine, const Value& Receiver, const Method& M, std::span<const Value> Args);
const Method* Find(std::string_view Name);
Value Get(Vm& Machine, std::weak_ptr<void> Lifetime, Value Receiver, std::string_view Name);
}
