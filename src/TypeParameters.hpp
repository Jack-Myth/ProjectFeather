#pragma once
#include "FunctionType.hpp"
#include <Feather/Runtime.h>
#include <algorithm>

namespace Feather {
// A local contract can be bound before imports run and its identity is stable across calls.
inline bool IsLocalContract(const Module& Owner, TypeId Id) {
    const auto& E = Owner.Types.at(Id);
    if (E.Kind == TypeKind::TypeParam) return false;
    if (E.Kind == TypeKind::DeclRef) {
        auto C = std::ranges::find(Owner.Classes, E.Name, &ClassLayout::Name);
        auto Enum = std::ranges::find(Owner.Enums, E.Name, &EnumLayout::Name);
        return (C == Owner.Classes.end() || (C->ImportAlias.empty() && !C->NativeModule)) &&
            (Enum == Owner.Enums.end() || Enum->ImportAlias.empty());
    }
    return std::ranges::all_of(E.Children, [&](TypeId I) { return IsLocalContract(Owner, I); });
}
// Callback signatures are checked structurally at entry, even when erasure
// spells the parameter "Function". Open signatures need the callee's environment.
inline std::optional<TypeId> SignatureParameter(const Module& Owner, const FunctionPrototype& Body, unsigned I) {
    if (!Body.DeclaredType || I >= Body.ParameterTypes.size()) return {};
    const auto& Name = Body.ParameterTypes[I];
    if (Name != "Function" && !Name.starts_with("(")) return {};
    auto Id = Owner.Types.at(*Body.DeclaredType).Children.at(I);
    if (Owner.Types.at(Id).Kind != TypeKind::FunctionSignature) return {};
    return Id;
}

// Other applied types check the erased declaration at entry and the full
// application inside the callee.
inline std::optional<TypeId> ParameterContract(const Module& Owner, const FunctionPrototype& Body, unsigned I) {
    if (!Body.DeclaredType) return {};
    if (auto Signature = SignatureParameter(Owner, Body, I)) return Signature;
    auto Id = Owner.Types[*Body.DeclaredType].Children[I];
    if (Owner.TypeName(Id) != Body.ParameterTypes[I]) {
        if (Owner.Types[Id].Kind != TypeKind::Apply) return {};
        Id = Owner.Types[Id].Children.front();
        if (Owner.TypeName(Id) != Body.ParameterTypes[I]) return {};
    }
    auto Kind = Owner.Types[Id].Kind;
    if (!Owner.IsClosedType(Id) || (Kind != TypeKind::DeclRef &&
        Kind != TypeKind::Primitive && Kind != TypeKind::Dynamic)) return {};
    return Id;
}
// Module-local signature IDs can authorize an indirect call only if every
// declared input agrees with what the executable actually checks.
inline std::optional<TypeId> EntrySignature(const Module& Owner, const FunctionPrototype& Body) {
    if (!Body.DeclaredType || !Body.RestType.empty() || !IsLocalContract(Owner, *Body.DeclaredType)) return {};
    const auto& Parts = Owner.Types[*Body.DeclaredType].Children;
    for (unsigned I = 0; I < Body.ParameterCount; ++I)
        if (ParameterContract(Owner, Body, I) != Parts[I]) return {};
    return Body.DeclaredType;
}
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
    auto Representation = MapTypeNames(Bare, [&](const auto& T) {
        return std::ranges::find(Params, T) != Params.end() ? std::string("dynamic") : T;
    });
    // A function application has no sound textual partial erasure. Its
    // structural descriptor is checked in the callee's type environment.
    return Name.starts_with("(") && Name != Representation ? "Function" : Representation;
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

// Concrete members carry their calling convention on their executable body.
// Interface members expose the same shape to verification without a function constant.
inline const FunctionPrototype& MethodPrototype(const Module& Owner, const ClassLayout& C,
        const std::string& Name, FunctionPrototype& Declaration) {
    if (!C.Interface) {
        auto It = C.Methods.find(Name);
        if (It == C.Methods.end()) throw std::invalid_argument("missing method signature " + C.Name + "." + Name);
        return *Owner.Constants.at(It->second).Function;
    }
    if (!C.Signature || !C.Signature->Methods.contains(Name))
        throw std::invalid_argument("missing interface signature " + C.Name + "." + Name);
    const auto& Sig = C.Signature->Methods.at(Name);
    Declaration.ParameterTypes.push_back(C.Name);
    for (const auto& P : Sig.Parameters) Declaration.ParameterTypes.push_back(EraseType(P, C.Signature->Parameters));
    Declaration.ParameterCount = static_cast<unsigned>(Declaration.ParameterTypes.size());
    Declaration.ReturnType = EraseType(Sig.Result, C.Signature->Parameters);
    Declaration.RestType = EraseType(Sig.Rest, C.Signature->Parameters);
    Declaration.Defaults.emplace_back();
    Declaration.Defaults.insert(Declaration.Defaults.end(), Sig.Defaults.begin(), Sig.Defaults.end());
    return Declaration;
}
}
