// 定义内置方法可调用基类 TypedNativeCallable，以及用于函数类型签名生成与匹配的通用模板。
#pragma once
#include "../FunctionType.hpp"
#include <Feather/Runtime.h>

namespace Feather
{
// 仅由 VM 拥有的可调用对象实现此接口；签名检查不会执行目标函数或触发宿主自定义类型查询。
class TypedNativeCallable : public NativeObject
{
public:
    using NativeObject::NativeObject;

    ObjectType GetObjectType() const final
    {
        return ObjectType::Host;
    }

    bool IsCallable() const final
    {
        return true;
    }

    virtual Vm* SignatureVm() const
    {
        return &GetNativeObjectType()->GetVm();
    }

    virtual bool Matches(const TypeDescriptor& Signature) const = 0;
};

template <class Method, class Resolve> std::string BuiltinSignature(const Method& M, Resolve Type)
{
    FunctionType Bound;
    for (unsigned I = 0; I < M.Count; ++I)
    {
        auto& P = Bound.Parameters.emplace_back(Type(M.Parameters[I]));
        if (I >= M.Required)
            P += '?';
    }
    Bound.Result = Type(M.Result);
    return Bound.Text();
}

// T 与 Array<T> 绑定到实际 receiver 的驻留 TypeDescriptor；尾部可选参数可由调用方省略或显式要求。
template <class Method>
bool MatchesBuiltin(const Method& M, const TypeDescriptor& Signature, const TypeDescriptor* Array = nullptr)
{
    const auto& Types = Signature.Children;
    if (Types.size() <= M.Required || Types.size() > M.Count + 1u)
        return false;
    auto Fits = [&](std::string_view Name, const TypeDescriptor* T)
    {
        // 裸 Array 暴露 dynamic 元素并返回裸切片，但 receiver 在写入时仍会校验实际元素类型。
        if (Name == "T")
            return Array && (T == Array->Children[1] || T->Kind == TypeKind::Dynamic);
        if (Name == "Array<T>")
            return Array && (T == Array || T == Array->Children.front());
        return !T->Owner && !T->Native && T->Children.empty() && T->Name == Name;
    };
    for (unsigned I = 0; I + 1 < Types.size(); ++I)
    {
        auto* P = Types[I];
        if (P->Kind == TypeKind::Qualified && P->Name == "?")
        {
            if (I < M.Required)
                return false;
            P = P->Children.front();
        }
        if (!Fits(M.Parameters[I], P))
            return false;
    }
    return Fits(M.Result, Types.back());
}
} // namespace Feather
