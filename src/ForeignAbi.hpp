#pragma once
#include "FunctionType.hpp"
#include <stdexcept>

namespace Feather::Foreign {
enum class Kind { Void, I8, U8, I16, U16, I32, U32, F32, F64, Word, Ptr, Utf8, Utf16, Buffer };
struct AbiType { std::string_view Name, Script; Kind Base; };
inline constexpr AbiType Types[] = {
    {"void", "void", Kind::Void}, {"int8", "number", Kind::I8}, {"uint8", "number", Kind::U8},
    {"int16", "number", Kind::I16}, {"uint16", "number", Kind::U16}, {"int32", "number", Kind::I32},
    {"uint32", "number", Kind::U32}, {"float32", "number", Kind::F32}, {"float64", "number", Kind::F64},
    {"intptr", "number", Kind::Word}, {"pointer", "pointer", Kind::Ptr}, {"utf8z", "string", Kind::Utf8}, {"utf16z", "string", Kind::Utf16}
};
inline const AbiType* Lookup(std::string_view Name) {
    for (const auto& Type : Types) if (Name == Type.Name) return &Type;
    return nullptr;
}
inline bool IsCallback(std::string_view Name) { return Name.starts_with("callback("); }
inline FunctionType CallbackAbi(std::string_view Name) {
    if (!IsCallback(Name)) throw std::invalid_argument("expected callback signature");
    auto F = FunctionType::Parse(Name.substr(8));
    auto Check = [](std::string_view P, bool Result) {
        if (!Result && P.starts_with("byref ")) P.remove_prefix(6);
        auto* A = Lookup(P);
        if (!A || A->Script == "string" || (!Result && A->Base == Kind::Void))
            throw std::invalid_argument("invalid callback ABI type");
    };
    Check(F.Result, true);
    for (auto& P : F.Parameters) Check(P, false);
    if (F.Text() != Name.substr(8)) throw std::invalid_argument("invalid callback signature");
    return F;
}
inline std::string CallbackScript(std::string_view Name) {
    return MapTypeNames(CallbackAbi(Name).Text(), [](const std::string& P) { return std::string(Lookup(P)->Script); });
}
}
