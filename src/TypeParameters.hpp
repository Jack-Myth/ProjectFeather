#pragma once
#include "FunctionType.hpp"
#include <Feather/Runtime.h>
#include <algorithm>

namespace Feather {
inline std::string EraseType(const std::string& Name, std::span<const std::string> Params) {
    if (Name.find('<') == Name.npos && Params.empty()) return Name;
    std::string Bare;
    unsigned Depth = 0;
    char Prev = 0;
    for (auto C : Name) {
        if (C == '<') ++Depth;
        else if (C == '>' && Prev != '-' && Depth) --Depth;
        else if (!Depth) Bare += C;
        Prev = C;
    }
    return MapTypeNames(Bare, [&](const auto& T) {
        return std::ranges::find(Params, T) != Params.end() ? std::string("dynamic") : T;
    });
}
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
