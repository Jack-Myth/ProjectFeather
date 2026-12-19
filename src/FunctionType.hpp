// 规范化函数类型签名 `(P1,P2)->R` 的结构化表示、解析与类型名映射工具。
#pragma once
#include <string>
#include <string_view>
#include <vector>

namespace Feather
{
struct FunctionType
{
    std::vector<std::string> Parameters;
    std::string Result;

    std::string Text() const
    {
        std::string S = "(";
        for (const auto& P : Parameters)
        {
            if (S.size() > 1)
                S += ",";
            S += P;
        }
        return S + ")->" + Result;
    }

    // 字节码类型注解中均存储规范化形式的函数签名，按括号/尖括号深度切分参数与返回类型。
    static FunctionType Parse(std::string_view Text)
    {
        FunctionType F;
        if (!Text.starts_with("("))
            return F;
        std::size_t Start = 1, Depth = 0;
        for (std::size_t I = 1; I < Text.size(); ++I)
        {
            if (Text[I] == '(' || Text[I] == '<')
                ++Depth;
            else if ((Text[I] == ')' || (Text[I] == '>' && Text[I - 1] != '-')) && Depth)
                --Depth;
            else if (!Depth && (Text[I] == ',' || Text[I] == ')'))
            {
                if (I > Start)
                    F.Parameters.emplace_back(Text.substr(Start, I - Start));
                if (Text[I] == ')')
                {
                    if (Text.substr(I).starts_with(")->"))
                        F.Result = Text.substr(I + 3);
                    return F;
                }
                Start = I + 1;
            }
        }
        return F;
    }
};

// 规范化签名由类型名与分隔符交替组成，每次切分出一个 token。
inline std::string_view TakeTypeToken(std::string_view& Type)
{
    auto Size = Type.find_first_of("()<, ->");
    if (Size == 0)
        Size = 1;
    auto Token = Type.substr(0, Size);
    Type.remove_prefix(Token.size());
    return Token;
}

// 遍历规范化类型字符串，仅对其中的类型名称执行变换，保留修饰符与标点。
template <class Transform> std::string MapTypeNames(std::string_view Type, Transform Map)
{
    std::string Result;
    while (!Type.empty())
    {
        auto Token = TakeTypeToken(Type);
        if (Token == "byref" || Token == "ffi" || Token.find_first_of("()<, ->") == 0)
            Result += Token;
        else
            Result += Map(std::string(Token));
    }
    return Result;
}
} // namespace Feather
