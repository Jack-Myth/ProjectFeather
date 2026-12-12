#pragma once
#include "../FunctionType.hpp"
#include <Feather/Runtime.h>

namespace Feather {
// Only VM-owned callables implement this interface. Checking a signature
// must not execute the callable or invoke a host-defined type query.
class TypedNativeCallable : public NativeObject {
public:
    using NativeObject::NativeObject;
    ObjectType GetObjectType() const final { return ObjectType::Host; }
    bool IsCallable() const final { return true; }
    virtual Vm* SignatureVm() const { return &GetNativeObjectType()->GetVm(); }
    virtual bool Matches(const TypeDescriptor& Signature) const = 0;
};

template<class Method, class Resolve>
std::string BuiltinSignature(const Method& M, Resolve Type) {
    FunctionType Bound;
    for (unsigned I = 0; I < M.Count; ++I) {
        auto& P = Bound.Parameters.emplace_back(Type(M.Parameters[I]));
        if (I >= M.Required) P += '?';
    }
    Bound.Result = Type(M.Result);
    return Bound.Text();
}

// T and Array<T> refer to the actual receiver's interned descriptors.
// Optional trailing parameters may be omitted or required by the caller.
template<class Method>
bool MatchesBuiltin(const Method& M, const TypeDescriptor& Signature, const TypeDescriptor* Array = nullptr) {
    const auto& Types = Signature.Children;
    if (Types.size() <= M.Required || Types.size() > M.Count + 1u) return false;
    auto Fits = [&](std::string_view Name, const TypeDescriptor* T) {
        // A raw Array exposes dynamic elements and returns raw slices.
        // The receiver still enforces its actual element type on mutation.
        if (Name == "T") return Array && (T == Array->Children[1] || T->Kind == TypeKind::Dynamic);
        if (Name == "Array<T>") return Array && (T == Array || T == Array->Children.front());
        return !T->Owner && !T->Native && T->Children.empty() && T->Name == Name;
    };
    for (unsigned I = 0; I + 1 < Types.size(); ++I) {
        auto* P = Types[I];
        if (P->Kind == TypeKind::Qualified && P->Name == "?") {
            if (I < M.Required) return false;
            P = P->Children.front();
        }
        if (!Fits(M.Parameters[I], P)) return false;
    }
    return Fits(M.Result, Types.back());
}
}
