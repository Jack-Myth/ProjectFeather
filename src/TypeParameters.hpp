#pragma once
#include <Feather/Runtime.h>
#include <algorithm>

namespace Feather {
struct BuiltinGeneric {
    std::vector<std::string> Parameters;
    Op Allocation;
};
inline const BuiltinGeneric* FindBuiltinGeneric(std::string_view Name) {
    static const std::map<std::string_view, BuiltinGeneric> Builtins{{"Array", {{"T"}, Op::NewArray}}};
    auto It = Builtins.find(Name);
    return It == Builtins.end() ? nullptr : &It->second;
}
inline std::span<const std::string> TypeParametersOf(const Module& Owner, std::string_view Name) {
    auto C = std::ranges::find(Owner.Classes, Name, &ClassLayout::Name);
    if (C != Owner.Classes.end() && C->Signature) return C->Signature->Parameters;
    auto* Core = FindBuiltinGeneric(Name);
    return Core ? std::span<const std::string>(Core->Parameters) : std::span<const std::string>{};
}
}
