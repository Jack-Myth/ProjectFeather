// 泛型类型参数擦除、模块局部类型契约判定及方法/接口签名提取工具。
#pragma once
#include "FunctionType.hpp"
#include <Feather/Runtime.h>
#include <algorithm>

namespace Feather
{
// 局部类型契约不依赖类型参数或导入/原生外部类型，可在导入执行前绑定且跨调用身份稳定。
inline bool IsLocalContract(const Module& Owner, TypeId Id)
{
    const auto& E = Owner.Types.at(Id);
    if (E.Kind == TypeKind::TypeParam)
        return false;
    if (E.Kind == TypeKind::DeclRef)
    {
        auto C = std::ranges::find(Owner.Classes, E.Name, &ClassLayout::Name);
        auto Enum = std::ranges::find(Owner.Enums, E.Name, &EnumLayout::Name);
        return (C == Owner.Classes.end() || (C->ImportAlias.empty() && !C->NativeModule)) &&
               (Enum == Owner.Enums.end() || Enum->ImportAlias.empty());
    }
    return std::ranges::all_of(E.Children, [&](TypeId I) { return IsLocalContract(Owner, I); });
}

// 回调签名在函数入口处按结构检查（即使擦除后参数类型为 Function）；开放类型签名需结合被调方类型环境。
inline std::optional<TypeId> SignatureParameter(const Module& Owner, const FunctionPrototype& Body, unsigned I)
{
    if (!Body.DeclaredType || I >= Body.ParameterTypes.size())
        return {};
    const auto& Name = Body.ParameterTypes[I];
    if (Name != "Function" && !Name.starts_with("("))
        return {};
    auto Id = Owner.Types.at(*Body.DeclaredType).Children.at(I);
    if (Owner.Types.at(Id).Kind != TypeKind::FunctionSignature)
        return {};
    return Id;
}

// 提取参数在函数入口处可检查的闭合类型契约；泛型应用类型在入口检查擦除声明，内部再校验完整实参。
inline std::optional<TypeId> ParameterContract(const Module& Owner, const FunctionPrototype& Body, unsigned I)
{
    if (!Body.DeclaredType)
        return {};
    if (auto Signature = SignatureParameter(Owner, Body, I))
        return Signature;
    auto Id = Owner.Types[*Body.DeclaredType].Children[I];
    if (Owner.TypeName(Id) != Body.ParameterTypes[I])
    {
        if (Owner.Types[Id].Kind != TypeKind::Apply)
            return {};
        Id = Owner.Types[Id].Children.front();
        if (Owner.TypeName(Id) != Body.ParameterTypes[I])
            return {};
    }
    auto Kind = Owner.Types[Id].Kind;
    if (!Owner.IsClosedType(Id) ||
        (Kind != TypeKind::DeclRef && Kind != TypeKind::Primitive && Kind != TypeKind::Dynamic))
        return {};
    return Id;
}

// 仅当函数声明的所有入参均与可执行体入口实际校验一致时，模块局部签名 ID 才可用于授权间接调用。
inline std::optional<TypeId> EntrySignature(const Module& Owner, const FunctionPrototype& Body)
{
    if (!Body.DeclaredType || !Body.RestType.empty() || !IsLocalContract(Owner, *Body.DeclaredType))
        return {};
    const auto& Parts = Owner.Types[*Body.DeclaredType].Children;
    for (unsigned I = 0; I < Body.ParameterCount; ++I)
        if (ParameterContract(Owner, Body, I) != Parts[I])
            return {};
    return Body.DeclaredType;
}

// 剥离泛型实参列表并将作用域内的类型参数擦除为 dynamic。
inline std::string EraseType(const std::string& Name, std::span<const std::string> Params)
{
    if (Name.find('<') == Name.npos && Params.empty())
        return Name;
    std::string Bare;
    unsigned Depth = 0;
    char Prev = 0;
    for (auto C : Name)
    {
        if (C == '<')
            ++Depth;
        else if (C == '>' && Prev != '-' && Depth)
            --Depth;
        else if (!Depth)
            Bare += C;
        Prev = C;
    }
    auto Representation = MapTypeNames(
        Bare, [&](const auto& T) { return std::ranges::find(Params, T) != Params.end() ? std::string("dynamic") : T; });
    // 含泛型的函数类型无法做安全的文本部分擦除，退化为 Function，由被调方环境校验结构描述符。
    return Name.starts_with("(") && Name != Representation ? "Function" : Representation;
}

struct BuiltinGeneric
{
    std::vector<std::string> Parameters;
    Op Allocation;
};

inline const BuiltinGeneric* FindBuiltinGeneric(std::string_view Name)
{
    static const std::map<std::string_view, BuiltinGeneric> Builtins{{"Array", {{"T"}, Op::NewArray}}};
    auto It = Builtins.find(Name);
    return It == Builtins.end() ? nullptr : &It->second;
}

inline std::span<const std::string> TypeParametersOf(const Module& Owner, std::string_view Name)
{
    auto C = std::ranges::find(Owner.Classes, Name, &ClassLayout::Name);
    if (C != Owner.Classes.end() && C->Signature)
        return C->Signature->Parameters;
    auto* Core = FindBuiltinGeneric(Name);
    return Core ? std::span<const std::string>(Core->Parameters) : std::span<const std::string>{};
}

// 具体类成员直接从函数常量获取调用约定；接口成员无函数体，按签名构造临时原型供验证器使用。
inline const FunctionPrototype& MethodPrototype(const Module& Owner, const ClassLayout& C, const std::string& Name,
                                                FunctionPrototype& Declaration)
{
    if (!C.Interface)
    {
        auto It = C.Methods.find(Name);
        if (It == C.Methods.end())
            throw std::invalid_argument("missing method signature " + C.Name + "." + Name);
        return *Owner.Constants.at(It->second).Function;
    }
    if (!C.Signature || !C.Signature->Methods.contains(Name))
        throw std::invalid_argument("missing interface signature " + C.Name + "." + Name);
    const auto& Sig = C.Signature->Methods.at(Name);
    Declaration.ParameterTypes.push_back(C.Name);
    for (const auto& P : Sig.Parameters)
        Declaration.ParameterTypes.push_back(EraseType(P, C.Signature->Parameters));
    Declaration.ParameterCount = static_cast<unsigned>(Declaration.ParameterTypes.size());
    Declaration.ReturnType = EraseType(Sig.Result, C.Signature->Parameters);
    Declaration.RestType = EraseType(Sig.Rest, C.Signature->Parameters);
    Declaration.Defaults.emplace_back();
    Declaration.Defaults.insert(Declaration.Defaults.end(), Sig.Defaults.begin(), Sig.Defaults.end());
    return Declaration;
}
} // namespace Feather
