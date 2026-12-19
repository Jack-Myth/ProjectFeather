// FFI 外部函数接口的 ABI 类型系统、回调签名解析与直接调用判定。
#pragma once
#include "FunctionType.hpp"
#include <stdexcept>

namespace Feather::Foreign
{
// 外部函数 ABI 支持的基础值类型。
enum class Kind
{
    Void,
    I8,
    U8,
    I16,
    U16,
    I32,
    U32,
    F32,
    F64,
    Word,
    Ptr,
    Utf8,
    Utf16
};

// ABI 类型名与脚本侧类型名的映射描述。
struct AbiType
{
    std::string_view Name, Script;
    Kind Base;
};

inline constexpr AbiType Types[] = {
    {"void", "void", Kind::Void},     {"int8", "number", Kind::I8},      {"uint8", "number", Kind::U8},
    {"int16", "number", Kind::I16},   {"uint16", "number", Kind::U16},   {"int32", "number", Kind::I32},
    {"uint32", "number", Kind::U32},  {"float32", "number", Kind::F32},  {"float64", "number", Kind::F64},
    {"intptr", "number", Kind::Word}, {"pointer", "pointer", Kind::Ptr}, {"utf8z", "string", Kind::Utf8},
    {"utf16z", "string", Kind::Utf16}};

inline const AbiType* Lookup(std::string_view Name)
{
    for (const auto& Type : Types)
        if (Name == Type.Name)
            return &Type;
    return nullptr;
}

inline bool IsCallback(std::string_view Name)
{
    return Name.starts_with("callback(");
}

// 解析并校验 callback(...) 形式的 FFI 回调签名（不允许字符串类型，参数不允许 void）。
inline FunctionType CallbackAbi(std::string_view Name)
{
    if (!IsCallback(Name))
        throw std::invalid_argument("expected callback signature");
    auto F = FunctionType::Parse(Name.substr(8));
    auto Check = [](std::string_view P, bool Result)
    {
        if (!Result && P.starts_with("byref "))
            P.remove_prefix(6);
        auto* A = Lookup(P);
        if (!A || A->Script == "string" || (!Result && A->Base == Kind::Void))
            throw std::invalid_argument("invalid callback ABI type");
    };
    Check(F.Result, true);
    for (auto& P : F.Parameters)
        Check(P, false);
    if (F.Text() != Name.substr(8))
        throw std::invalid_argument("invalid callback signature");
    return F;
}

inline std::string CallbackScript(std::string_view Name)
{
    return MapTypeNames(CallbackAbi(Name).Text(), [](const std::string& P) { return std::string(Lookup(P)->Script); });
}

struct Parameter
{
    Kind Base;
    bool ByRef = false;
    std::string CallbackType;
};

inline bool Integral(Kind K)
{
    return (K >= Kind::I8 && K <= Kind::U32) || K == Kind::Word;
}

inline bool Floating(Kind K)
{
    return K == Kind::F32 || K == Kind::F64;
}

inline bool Unsigned(Kind K)
{
    return K == Kind::U8 || K == Kind::U16 || K == Kind::U32;
}

inline unsigned Width(Kind K)
{
    switch (K)
    {
    case Kind::I8:
    case Kind::U8:
        return 8;
    case Kind::I16:
    case Kind::U16:
        return 16;
    case Kind::I32:
    case Kind::U32:
    case Kind::F32:
        return 32;
    default:
        return 64;
    }
}

// 返回整型 ABI 类型的合法数值范围（intptr 受限于脚本双精度安全整数范围）。
inline std::pair<int64_t, int64_t> IntegerBounds(Kind K)
{
    if (K == Kind::Word)
        return {-9007199254740991LL, 9007199254740991LL};
    auto Limit = int64_t{1} << (Width(K) - !Unsigned(K));
    return {Unsigned(K) ? 0 : -Limit, Limit - 1};
}

// 解析后的 FFI 外部函数完整签名。
struct Signature
{
    std::string Library, Symbol;
    Kind Result;
    std::vector<Parameter> Params;

    // 判断是否满足快速直接调用条件（参数不超过 8 个，且无 UTF-16、回调或非本地 cell 的 byref 参数）。
    bool Direct(bool LocalCells) const
    {
        if (Params.size() > 8)
            return false;
        for (const auto& P : Params)
            if (P.Base == Kind::Utf16 || !P.CallbackType.empty() || (P.ByRef && !LocalCells))
                return false;
        return true;
    }
};

// 解析以 NUL 分隔的 FFI 签名串（格式：Library\0Symbol\0ReturnType\0Param1...）。
inline Signature ParseSignature(std::string_view Text)
{
    auto Part = [&]()
    {
        auto End = Text.find('\0');
        if (End == Text.npos)
            throw std::invalid_argument("incomplete FFI signature");
        auto Name = Text.substr(0, End);
        Text.remove_prefix(End + 1);
        return std::string(Name);
    };
    Signature S;
    S.Library = Part();
    S.Symbol = Part();
    if (S.Library.empty() || S.Symbol.empty())
        throw std::invalid_argument("empty FFI library or symbol name");
    auto End = Text.find('\0');
    auto* Result = Lookup(Text.substr(0, End));
    if (!Result || Result->Script == "string")
        throw std::invalid_argument("unsupported FFI return type");
    S.Result = Result->Base;
    while (End != Text.npos)
    {
        Text.remove_prefix(End + 1);
        End = Text.find('\0');
        auto Name = Text.substr(0, End);
        if (IsCallback(Name))
        {
            CallbackAbi(Name);
            S.Params.push_back({Kind::Ptr, false, std::string(Name)});
        }
        else
        {
            bool Ref = Name.starts_with("byref ");
            if (Ref)
                Name.remove_prefix(6);
            auto* T = Lookup(Name);
            if (!T || T->Base == Kind::Void || (Ref && T->Script == "string"))
                throw std::invalid_argument("invalid foreign ABI type");
            S.Params.push_back({T->Base, Ref});
        }
    }
    return S;
}
} // namespace Feather::Foreign
