#pragma once
#include <string>
#include <string_view>
#include <vector>

namespace Feather {
struct FunctionType {
    std::vector<std::string> Parameters;
    std::string Result;

    std::string Text() const {
        std::string S = "(";
        for (const auto& P : Parameters) {
            if (S.size() > 1) S += ",";
            S += P;
        }
        return S + ")->" + Result;
    }

    // Types are stored in canonical form in the existing bytecode type annotations.
    static FunctionType Parse(std::string_view Text) {
        FunctionType F;
        if (!Text.starts_with("(")) return F;
        std::size_t Start = 1, Depth = 0;
        for (std::size_t I = 1; I < Text.size(); ++I) {
            if (Text[I] == '(' || Text[I] == '<') ++Depth;
            else if ((Text[I] == ')' || (Text[I] == '>' && Text[I-1] != '-')) && Depth) --Depth;
            else if (!Depth && (Text[I] == ',' || Text[I] == ')')) {
                if (I > Start) F.Parameters.emplace_back(Text.substr(Start, I - Start));
                if (Text[I] == ')') {
                    if (Text.substr(I).starts_with(")->")) F.Result = Text.substr(I + 3);
                    return F;
                }
                Start = I + 1;
            }
        }
        return F;
    }
};

// Canonical signatures alternate between names and punctuation.
inline std::string_view TakeTypeToken(std::string_view& Type) {
    auto Size = Type.find_first_of("()<, ->");
    if (Size == 0) Size = 1;
    auto Token = Type.substr(0, Size);
    Type.remove_prefix(Token.size());
    return Token;
}

template<class Transform>
std::string MapTypeNames(std::string_view Type, Transform Map) {
    std::string Result;
    while (!Type.empty()) {
        auto Token = TakeTypeToken(Type);
        if (Token == "byref" || Token == "ffi" || Token.find_first_of("()<, ->") == 0) Result += Token;
        else Result += Map(std::string(Token));
    }
    return Result;
}
}
