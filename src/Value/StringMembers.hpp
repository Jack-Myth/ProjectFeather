#pragma once
#include <Feather/Runtime.hpp>
#include <array>

namespace Feather::StringMembers {
enum class Op { Equals, Contains, StartsWith, EndsWith, IndexOf, LastIndexOf, Substring, Split,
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

const Method* Find(std::string_view Name);
Value Get(Vm& Machine, std::weak_ptr<void> Lifetime, Value Receiver, std::string_view Name);
}
