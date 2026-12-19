// .fgrammar 配置文件加载器：实现极简 TOML 子集解析、PEG pattern 编译器与 emit 表达式编译器。
#include "SyntaxConfig.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <stdexcept>

namespace Feather::CompilerDetail
{

std::string FoldAscii(std::string_view Text)
{
    std::string Out;
    Out.reserve(Text.size());
    for (unsigned char C : Text)
        Out.push_back(static_cast<char>(C >= 'A' && C <= 'Z' ? (C - 'A' + 'a') : C));
    return Out;
}

namespace
{

bool IsIdentStartChar(unsigned char C, bool AllowUnicode = false)
{
    return (C >= 'A' && C <= 'Z') || (C >= 'a' && C <= 'z') || C == '_' || (AllowUnicode && C >= 0x80);
}

bool IsIdentChar(unsigned char C, bool AllowUnicode = false)
{
    return IsIdentStartChar(C, AllowUnicode) || (C >= '0' && C <= '9');
}

bool IsWordLiteral(std::string_view S, bool AllowUnicode = false)
{
    if (S.empty() || !IsIdentStartChar(static_cast<unsigned char>(S[0]), AllowUnicode))
        return false;
    for (unsigned char C : S)
        if (!IsIdentChar(C, AllowUnicode))
            return false;
    return true;
}

// ============================================================================
// 1. 极简 TOML 子集解析器（零外部依赖）
// ============================================================================

struct TomlValue
{
    enum class Kind
    {
        Null,
        Bool,
        Int,
        String,
        Array,
        Table
    } Type = Kind::Null;

    bool BoolVal = false;
    std::int64_t IntVal = 0;
    std::string StrVal;
    std::vector<TomlValue> ArrVal;
    // 保持插入顺序，确保 [operators.postfix] 等有序表按定义顺序匹配
    std::vector<std::pair<std::string, TomlValue>> TableVal;

    const TomlValue* Find(std::string_view Key) const
    {
        if (Type != Kind::Table)
            return nullptr;
        for (const auto& [K, V] : TableVal)
            if (K == Key)
                return &V;
        return nullptr;
    }

    TomlValue& GetOrCreate(std::string_view Key)
    {
        if (Type != Kind::Table)
        {
            Type = Kind::Table;
            TableVal.clear();
        }
        for (auto& [K, V] : TableVal)
            if (K == Key)
                return V;
        TableVal.emplace_back(std::string(Key), TomlValue{});
        return TableVal.back().second;
    }
};

class TomlParser
{
public:
    explicit TomlParser(std::string_view Input) : Input(Input) {}

    TomlValue Parse()
    {
        TomlValue Root;
        Root.Type = TomlValue::Kind::Table;
        TomlValue* Current = &Root;

        while (true)
        {
            SkipWsAndComments(true);
            if (Pos >= Input.size())
                break;

            if (Input[Pos] == '[')
            {
                ++Pos;
                auto Path = ParseKeyPath();
                SkipInlineWs();
                Expect(']', "expected ']' to close table header");
                Current = &Root;
                for (const auto& Seg : Path)
                {
                    Current = &Current->GetOrCreate(Seg);
                    if (Current->Type == TomlValue::Kind::Null)
                        Current->Type = TomlValue::Kind::Table;
                    else if (Current->Type != TomlValue::Kind::Table)
                        Fail("table header conflicts with non-table value: " + Seg);
                }
                ExpectLineEnd();
                continue;
            }

            auto Path = ParseKeyPath();
            SkipInlineWs();
            Expect('=', "expected '=' after key");
            SkipInlineWs();
            auto Val = ParseValue();

            TomlValue* Target = Current;
            for (std::size_t I = 0; I + 1 < Path.size(); ++I)
            {
                Target = &Target->GetOrCreate(Path[I]);
                if (Target->Type == TomlValue::Kind::Null)
                    Target->Type = TomlValue::Kind::Table;
                else if (Target->Type != TomlValue::Kind::Table)
                    Fail("key path conflicts with non-table value: " + Path[I]);
            }
            Target->GetOrCreate(Path.back()) = std::move(Val);
            ExpectLineEnd();
        }
        return Root;
    }

private:
    std::string_view Input;
    std::size_t Pos = 0;
    std::size_t Line = 1;

    [[noreturn]] void Fail(const std::string& Msg) const
    {
        throw std::runtime_error("fgrammar line " + std::to_string(Line) + ": " + Msg);
    }

    void SkipInlineWs()
    {
        while (Pos < Input.size() && (Input[Pos] == ' ' || Input[Pos] == '\t' || Input[Pos] == '\r'))
            ++Pos;
    }

    void SkipWsAndComments(bool AllowNewlines)
    {
        while (Pos < Input.size())
        {
            char C = Input[Pos];
            if (C == ' ' || C == '\t' || C == '\r')
            {
                ++Pos;
            }
            else if (C == '\n' && AllowNewlines)
            {
                ++Pos;
                ++Line;
            }
            else if (C == '#')
            {
                while (Pos < Input.size() && Input[Pos] != '\n')
                    ++Pos;
            }
            else
            {
                break;
            }
        }
    }

    void Expect(char Ch, const char* Msg)
    {
        if (Pos >= Input.size() || Input[Pos] != Ch)
            Fail(Msg);
        ++Pos;
    }

    void ExpectLineEnd()
    {
        SkipInlineWs();
        if (Pos < Input.size() && Input[Pos] == '#')
            while (Pos < Input.size() && Input[Pos] != '\n')
                ++Pos;
        if (Pos < Input.size())
        {
            if (Input[Pos] != '\n')
                Fail(std::string("unexpected trailing character '") + Input[Pos] + "'");
            ++Pos;
            ++Line;
        }
    }

    std::string ParseString()
    {
        char Quote = Input[Pos++];
        std::string Out;
        while (Pos < Input.size())
        {
            char C = Input[Pos++];
            if (C == Quote)
                return Out;
            if (C == '\n')
                Fail("unterminated string literal");
            if (Quote == '"' && C == '\\')
            {
                if (Pos >= Input.size())
                    Fail("unterminated escape sequence");
                char Esc = Input[Pos++];
                switch (Esc)
                {
                case '\\': Out.push_back('\\'); break;
                case '"':  Out.push_back('"'); break;
                case 'n':  Out.push_back('\n'); break;
                case 'r':  Out.push_back('\r'); break;
                case 't':  Out.push_back('\t'); break;
                default: Fail(std::string("unsupported escape \\") + Esc);
                }
            }
            else
            {
                Out.push_back(C);
            }
        }
        Fail("unterminated string literal");
    }

    std::string ParseKeySegment()
    {
        SkipInlineWs();
        if (Pos >= Input.size())
            Fail("expected key");
        if (Input[Pos] == '"' || Input[Pos] == '\'')
            return ParseString();
        std::size_t Start = Pos;
        while (Pos < Input.size())
        {
            unsigned char C = static_cast<unsigned char>(Input[Pos]);
            if (IsIdentChar(C) || C == '-')
                ++Pos;
            else
                break;
        }
        if (Pos == Start)
            Fail("expected key identifier");
        return std::string(Input.substr(Start, Pos - Start));
    }

    std::vector<std::string> ParseKeyPath()
    {
        std::vector<std::string> Path;
        Path.push_back(ParseKeySegment());
        while (true)
        {
            SkipInlineWs();
            if (Pos < Input.size() && Input[Pos] == '.')
            {
                ++Pos;
                Path.push_back(ParseKeySegment());
            }
            else
                break;
        }
        return Path;
    }

    TomlValue ParseValue()
    {
        SkipInlineWs();
        if (Pos >= Input.size())
            Fail("expected value");
        char C = Input[Pos];
        if (C == '"' || C == '\'')
        {
            TomlValue V;
            V.Type = TomlValue::Kind::String;
            V.StrVal = ParseString();
            return V;
        }
        if (C == '[')
            return ParseArray();
        if (C == '{')
            return ParseInlineTable();
        if (Input.substr(Pos).starts_with("true") &&
            (Pos + 4 >= Input.size() || !IsIdentChar(static_cast<unsigned char>(Input[Pos + 4]))))
        {
            Pos += 4;
            TomlValue V;
            V.Type = TomlValue::Kind::Bool;
            V.BoolVal = true;
            return V;
        }
        if (Input.substr(Pos).starts_with("false") &&
            (Pos + 5 >= Input.size() || !IsIdentChar(static_cast<unsigned char>(Input[Pos + 5]))))
        {
            Pos += 5;
            TomlValue V;
            V.Type = TomlValue::Kind::Bool;
            V.BoolVal = false;
            return V;
        }
        if (C == '-' || (C >= '0' && C <= '9'))
        {
            std::size_t Start = Pos;
            if (Input[Pos] == '-')
                ++Pos;
            while (Pos < Input.size() && Input[Pos] >= '0' && Input[Pos] <= '9')
                ++Pos;
            std::int64_t Num = 0;
            auto Res = std::from_chars(Input.data() + Start, Input.data() + Pos, Num);
            if (Res.ec != std::errc{} || Res.ptr != Input.data() + Pos)
                Fail("invalid integer literal");
            TomlValue V;
            V.Type = TomlValue::Kind::Int;
            V.IntVal = Num;
            return V;
        }
        Fail(std::string("unexpected token in value: '") + C + "'");
    }

    TomlValue ParseArray()
    {
        Expect('[', "expected '['");
        TomlValue Arr;
        Arr.Type = TomlValue::Kind::Array;
        while (true)
        {
            SkipWsAndComments(true);
            if (Pos >= Input.size())
                Fail("unterminated array");
            if (Input[Pos] == ']')
            {
                ++Pos;
                return Arr;
            }
            Arr.ArrVal.push_back(ParseValue());
            SkipWsAndComments(true);
            if (Pos < Input.size() && Input[Pos] == ',')
                ++Pos;
            else if (Pos < Input.size() && Input[Pos] == ']')
            {
                ++Pos;
                return Arr;
            }
            else
                Fail("expected ',' or ']' in array");
        }
    }

    TomlValue ParseInlineTable()
    {
        Expect('{', "expected '{'");
        TomlValue Tbl;
        Tbl.Type = TomlValue::Kind::Table;
        while (true)
        {
            SkipWsAndComments(true);
            if (Pos >= Input.size())
                Fail("unterminated inline table");
            if (Input[Pos] == '}')
            {
                ++Pos;
                return Tbl;
            }
            auto K = ParseKeySegment();
            SkipWsAndComments(true);
            Expect('=', "expected '=' in inline table");
            SkipWsAndComments(true);
            Tbl.GetOrCreate(K) = ParseValue();
            SkipWsAndComments(true);
            if (Pos < Input.size() && Input[Pos] == ',')
                ++Pos;
            else if (Pos < Input.size() && Input[Pos] == '}')
            {
                ++Pos;
                return Tbl;
            }
            else
                Fail("expected ',' or '}' in inline table");
        }
    }
};

// ============================================================================
// 2. PEG Pattern 解析器
// ============================================================================

class PatternParser
{
public:
    explicit PatternParser(std::string_view Src) : Src(Src) {}

    std::unique_ptr<PatternNode> Parse()
    {
        auto Node = ParseChoice();
        SkipWs();
        if (Pos < Src.size())
            Fail("unexpected trailing text in pattern: " + std::string(Src.substr(Pos)));
        return Node;
    }

private:
    std::string_view Src;
    std::size_t Pos = 0;

    [[noreturn]] void Fail(const std::string& Msg) const
    {
        throw std::runtime_error("fgrammar pattern error (" + std::string(Src) + "): " + Msg);
    }

    void SkipWs()
    {
        while (Pos < Src.size() && std::isspace(static_cast<unsigned char>(Src[Pos])))
            ++Pos;
    }

    std::string ParseQuoted()
    {
        char Q = Src[Pos++];
        std::string Out;
        while (Pos < Src.size())
        {
            char C = Src[Pos++];
            if (C == Q)
                return Out;
            if (C == '\\' && Pos < Src.size())
                Out.push_back(Src[Pos++]);
            else
                Out.push_back(C);
        }
        Fail("unterminated literal in pattern");
    }

    std::string ParseWord()
    {
        std::size_t Start = Pos;
        while (Pos < Src.size() && IsIdentChar(static_cast<unsigned char>(Src[Pos])))
            ++Pos;
        if (Pos == Start)
            Fail("expected identifier in pattern");
        return std::string(Src.substr(Start, Pos - Start));
    }

    std::unique_ptr<PatternNode> ParseChoice()
    {
        auto First = ParseSequence();
        std::vector<std::unique_ptr<PatternNode>> Alts;
        Alts.push_back(std::move(First));
        while (true)
        {
            SkipWs();
            if (Pos < Src.size() && Src[Pos] == '|')
            {
                ++Pos;
                Alts.push_back(ParseSequence());
            }
            else
                break;
        }
        if (Alts.size() == 1)
            return std::move(Alts[0]);
        auto Choice = std::make_unique<PatternNode>();
        Choice->Kind = PatKind::Choice;
        Choice->Children = std::move(Alts);
        return Choice;
    }

    std::unique_ptr<PatternNode> ParseSequence()
    {
        auto Seq = std::make_unique<PatternNode>();
        Seq->Kind = PatKind::Sequence;
        while (true)
        {
            SkipWs();
            if (Pos >= Src.size() || Src[Pos] == ')' || Src[Pos] == '|' || Src[Pos] == ',')
                break;
            Seq->Children.push_back(ParsePrefix());
        }
        if (Seq->Children.size() == 1)
            return std::move(Seq->Children[0]);
        return Seq;
    }

    std::unique_ptr<PatternNode> ParsePrefix()
    {
        SkipWs();
        if (Pos < Src.size() && (Src[Pos] == '&' || Src[Pos] == '!'))
        {
            bool Positive = Src[Pos++] == '&';
            auto Inner = ParsePostfix();
            auto Node = std::make_unique<PatternNode>();
            Node->Kind = Positive ? PatKind::LookAhead : PatKind::NotAhead;
            Node->Children.push_back(std::move(Inner));
            return Node;
        }
        if (Pos < Src.size() && Src[Pos] == '$')
        {
            ++Pos;
            auto VarName = ParseWord();
            SkipWs();
            if (Pos >= Src.size() || Src[Pos] != ':')
                Fail("expected ':' after $" + VarName);
            ++Pos;
            auto Inner = ParsePostfix();
            auto Bind = std::make_unique<PatternNode>();
            Bind->Kind = PatKind::Bind;
            Bind->Text = std::move(VarName);
            Bind->Children.push_back(std::move(Inner));
            return Bind;
        }
        return ParsePostfix();
    }

    std::unique_ptr<PatternNode> ParsePostfix()
    {
        auto Atom = ParseAtom();
        while (true)
        {
            if (Pos < Src.size() && (Src[Pos] == '?' || Src[Pos] == '*' || Src[Pos] == '+'))
            {
                char Q = Src[Pos++];
                auto Wrap = std::make_unique<PatternNode>();
                Wrap->Kind = Q == '?' ? PatKind::Optional : (Q == '*' ? PatKind::ZeroOrMore : PatKind::OneOrMore);
                Wrap->Children.push_back(std::move(Atom));
                Atom = std::move(Wrap);
            }
            else
                break;
        }
        return Atom;
    }

    std::unique_ptr<PatternNode> ParseAtom()
    {
        SkipWs();
        if (Pos >= Src.size())
            Fail("unexpected end of pattern");
        char C = Src[Pos];
        if (C == '\'' || C == '"')
        {
            auto Node = std::make_unique<PatternNode>();
            Node->Kind = PatKind::Literal;
            Node->Text = ParseQuoted();
            return Node;
        }
        if (C == '(')
        {
            ++Pos;
            auto Inner = ParseChoice();
            SkipWs();
            if (Pos >= Src.size() || Src[Pos] != ')')
                Fail("expected ')' in pattern");
            ++Pos;
            return Inner;
        }
        if (IsIdentStartChar(static_cast<unsigned char>(C)))
        {
            auto Name = ParseWord();
            if (Name == "sep" || Name == "sep_trail")
            {
                SkipWs();
                if (Pos >= Src.size() || Src[Pos] != '(')
                    Fail("expected '(' after " + Name);
                ++Pos;
                auto Elem = ParseChoice();
                SkipWs();
                if (Pos >= Src.size() || Src[Pos] != ',')
                    Fail("expected ',' in " + Name);
                ++Pos;
                SkipWs();
                if (Pos >= Src.size() || (Src[Pos] != '\'' && Src[Pos] != '"'))
                    Fail("expected quoted separator in " + Name);
                auto Sep = ParseQuoted();
                SkipWs();
                if (Pos >= Src.size() || Src[Pos] != ')')
                    Fail("expected ')' in " + Name);
                ++Pos;
                auto Node = std::make_unique<PatternNode>();
                Node->Kind = PatKind::SepList;
                Node->SepText = std::move(Sep);
                Node->AllowTrailing = (Name == "sep_trail");
                Node->Children.push_back(std::move(Elem));
                return Node;
            }
            auto Node = std::make_unique<PatternNode>();
            if (Name == "Ident" || Name == "Number" || Name == "String" || Name == "NL" || Name == "INDENT" ||
                Name == "DEDENT" || Name == "expr")
            {
                Node->Kind = PatKind::Builtin;
            }
            else
            {
                Node->Kind = PatKind::RuleRef;
            }
            Node->Text = std::move(Name);
            return Node;
        }
        Fail(std::string("unexpected character in pattern: '") + C + "'");
    }
};

// ============================================================================
// 3. Emit 表达式解析器
// ============================================================================

class EmitParser
{
public:
    explicit EmitParser(std::string_view Src) : Src(Src) {}

    std::unique_ptr<EmitNode> Parse()
    {
        auto Node = ParseCoalesce();
        SkipWs();
        if (Pos < Src.size())
            Fail("unexpected trailing text in emit: " + std::string(Src.substr(Pos)));
        return Node;
    }

private:
    std::string_view Src;
    std::size_t Pos = 0;

    [[noreturn]] void Fail(const std::string& Msg) const
    {
        throw std::runtime_error("fgrammar emit error (" + std::string(Src) + "): " + Msg);
    }

    void SkipWs()
    {
        while (Pos < Src.size() && std::isspace(static_cast<unsigned char>(Src[Pos])))
            ++Pos;
    }

    std::string ParseWord()
    {
        std::size_t Start = Pos;
        while (Pos < Src.size() && IsIdentChar(static_cast<unsigned char>(Src[Pos])))
            ++Pos;
        if (Pos == Start)
            Fail("expected identifier in emit");
        return std::string(Src.substr(Start, Pos - Start));
    }

    std::string ParseQuoted()
    {
        char Q = Src[Pos++];
        std::string Out;
        while (Pos < Src.size())
        {
            char C = Src[Pos++];
            if (C == Q)
                return Out;
            if (C == '\\' && Pos < Src.size())
                Out.push_back(Src[Pos++]);
            else
                Out.push_back(C);
        }
        Fail("unterminated string in emit");
    }

    std::unique_ptr<EmitNode> ParseCoalesce()
    {
        auto Left = ParseCompare();
        while (true)
        {
            SkipWs();
            if (Src.substr(Pos).starts_with("??"))
            {
                Pos += 2;
                auto Right = ParseCompare();
                auto Node = std::make_unique<EmitNode>();
                Node->Kind = EmitKind::Coalesce;
                Node->Items.push_back(std::move(Left));
                Node->Items.push_back(std::move(Right));
                Left = std::move(Node);
            }
            else
                break;
        }
        return Left;
    }

    std::unique_ptr<EmitNode> ParseCompare()
    {
        auto Left = ParsePostfix();
        SkipWs();
        if (Src.substr(Pos).starts_with("!="))
        {
            Pos += 2;
            SkipWs();
            if (!Src.substr(Pos).starts_with("null"))
                Fail("only '!= null' is supported in emit expressions");
            Pos += 4;
            auto Node = std::make_unique<EmitNode>();
            Node->Kind = EmitKind::NotNull;
            Node->Items.push_back(std::move(Left));
            return Node;
        }
        return Left;
    }

    std::unique_ptr<EmitNode> ParsePostfix()
    {
        auto Base = ParseAtom();
        while (true)
        {
            SkipWs();
            if (Pos < Src.size() && Src[Pos] == '[')
            {
                ++Pos;
                SkipWs();
                std::size_t Start = Pos;
                while (Pos < Src.size() && Src[Pos] >= '0' && Src[Pos] <= '9')
                    ++Pos;
                std::size_t Idx = 0;
                auto Res = std::from_chars(Src.data() + Start, Src.data() + Pos, Idx);
                if (Res.ec != std::errc{} || Res.ptr != Src.data() + Pos)
                    Fail("expected non-negative index in emit");
                SkipWs();
                bool IsSlice = false;
                if (Src.substr(Pos).starts_with(".."))
                {
                    Pos += 2;
                    IsSlice = true;
                }
                SkipWs();
                if (Pos >= Src.size() || Src[Pos] != ']')
                    Fail("expected ']' in emit index");
                ++Pos;
                auto Node = std::make_unique<EmitNode>();
                Node->Kind = IsSlice ? EmitKind::SliceFrom : EmitKind::Index;
                Node->IndexValue = Idx;
                Node->Items.push_back(std::move(Base));
                Base = std::move(Node);
            }
            else
                break;
        }
        return Base;
    }

    std::unique_ptr<EmitNode> ParseAtom()
    {
        SkipWs();
        if (Pos >= Src.size())
            Fail("unexpected end of emit");
        char C = Src[Pos];
        if (C == '$')
        {
            ++Pos;
            auto Node = std::make_unique<EmitNode>();
            Node->Kind = EmitKind::VarRef;
            Node->Text = ParseWord();
            return Node;
        }
        if (C == '\'' || C == '"')
        {
            auto Node = std::make_unique<EmitNode>();
            Node->Kind = EmitKind::String;
            Node->Text = ParseQuoted();
            return Node;
        }
        if (C == '[')
        {
            ++Pos;
            auto List = std::make_unique<EmitNode>();
            List->Kind = EmitKind::List;
            SkipWs();
            if (Pos < Src.size() && Src[Pos] != ']')
            {
                while (true)
                {
                    List->Items.push_back(ParseCoalesce());
                    SkipWs();
                    if (Pos < Src.size() && Src[Pos] == ',')
                    {
                        ++Pos;
                        SkipWs();
                        if (Pos < Src.size() && Src[Pos] == ']')
                            break;
                    }
                    else
                        break;
                }
            }
            if (Pos >= Src.size() || Src[Pos] != ']')
                Fail("expected ']' in emit list");
            ++Pos;
            return List;
        }
        if (C == '-' || (C >= '0' && C <= '9'))
        {
            std::size_t Start = Pos;
            if (Src[Pos] == '-')
                ++Pos;
            while (Pos < Src.size() && ((Src[Pos] >= '0' && Src[Pos] <= '9') || Src[Pos] == '.'))
                ++Pos;
            double Num = 0;
            auto Res = std::from_chars(Src.data() + Start, Src.data() + Pos, Num);
            if (Res.ec != std::errc{} || Res.ptr != Src.data() + Pos)
                Fail("invalid number in emit");
            auto Node = std::make_unique<EmitNode>();
            Node->Kind = EmitKind::Number;
            Node->NumberValue = Num;
            return Node;
        }
        if (IsIdentStartChar(static_cast<unsigned char>(C)))
        {
            auto Name = ParseWord();
            SkipWs();
            if (Pos < Src.size() && Src[Pos] == '(')
            {
                ++Pos;
                auto Call = std::make_unique<EmitNode>();
                Call->Kind = EmitKind::Call;
                Call->Text = std::move(Name);
                SkipWs();
                if (Pos < Src.size() && Src[Pos] != ')')
                {
                    while (true)
                    {
                        SkipWs();
                        std::string ArgName;
                        std::size_t Saved = Pos;
                        if (Pos < Src.size() && IsIdentStartChar(static_cast<unsigned char>(Src[Pos])))
                        {
                            auto MaybeName = ParseWord();
                            SkipWs();
                            if (Pos < Src.size() && Src[Pos] == '=' && (Pos + 1 >= Src.size() || Src[Pos + 1] != '='))
                            {
                                ++Pos;
                                ArgName = std::move(MaybeName);
                            }
                            else
                            {
                                Pos = Saved;
                            }
                        }
                        auto Val = ParseCoalesce();
                        Call->Args.emplace_back(std::move(ArgName), std::move(Val));
                        SkipWs();
                        if (Pos < Src.size() && Src[Pos] == ',')
                            ++Pos;
                        else
                            break;
                    }
                }
                if (Pos >= Src.size() || Src[Pos] != ')')
                    Fail("expected ')' in emit call " + Call->Text);
                ++Pos;
                return Call;
            }
            if (Name == "null")
            {
                auto Node = std::make_unique<EmitNode>();
                Node->Kind = EmitKind::Null;
                return Node;
            }
            if (Name == "true" || Name == "false")
            {
                auto Node = std::make_unique<EmitNode>();
                Node->Kind = EmitKind::Bool;
                Node->BoolValue = (Name == "true");
                return Node;
            }
            Fail("unexpected bare identifier in emit: " + Name);
        }
        Fail(std::string("unexpected character in emit: '") + C + "'");
    }
};

// ============================================================================
// 4. 运算符名映射与符号自动收集
// ============================================================================

std::vector<std::string> SplitSpaceParts(std::string_view S)
{
    std::vector<std::string> Parts;
    std::size_t I = 0;
    while (I < S.size())
    {
        while (I < S.size() && std::isspace(static_cast<unsigned char>(S[I])))
            ++I;
        std::size_t Start = I;
        while (I < S.size() && !std::isspace(static_cast<unsigned char>(S[I])))
            ++I;
        if (I > Start)
            Parts.emplace_back(S.substr(Start, I - Start));
    }
    return Parts;
}

void RegisterLiteral(SyntaxConfig& Cfg, const std::string& Lit)
{
    if (Lit.empty())
        return;
    if (IsWordLiteral(Lit, Cfg.Lexer.UnicodeIdent))
    {
        auto Key = Cfg.Lexer.KeywordCaseSensitive ? Lit : FoldAscii(Lit);
        if (Cfg.Keywords.insert(std::move(Key)).second)
            Cfg.DisplayKeywords.push_back(Lit);
    }
    else
    {
        if (std::ranges::find(Cfg.Symbols, Lit) == Cfg.Symbols.end())
            Cfg.Symbols.push_back(Lit);
    }
}

void CollectPatternLiterals(SyntaxConfig& Cfg, const PatternNode& P)
{
    if (P.Kind == PatKind::Literal)
        RegisterLiteral(Cfg, P.Text);
    if (P.Kind == PatKind::SepList && !P.SepText.empty())
        RegisterLiteral(Cfg, P.SepText);
    for (const auto& Child : P.Children)
        CollectPatternLiterals(Cfg, *Child);
}

std::vector<std::string> ReadStringArray(const TomlValue& V, const char* Field)
{
    if (V.Type != TomlValue::Kind::Array)
        throw std::runtime_error(std::string("fgrammar: expected array for ") + Field);
    std::vector<std::string> Out;
    for (const auto& Item : V.ArrVal)
    {
        if (Item.Type != TomlValue::Kind::String)
            throw std::runtime_error(std::string("fgrammar: expected string element in ") + Field);
        Out.push_back(Item.StrVal);
    }
    return Out;
}

} // namespace

std::pair<TokenKind, TokenKind> ParseOperatorKind(std::string_view Name)
{
    static const std::unordered_map<std::string_view, std::pair<TokenKind, TokenKind>> Table = {
        {"Plus", {TokenKind::Plus, TokenKind::End}},
        {"Minus", {TokenKind::Minus, TokenKind::End}},
        {"Star", {TokenKind::Star, TokenKind::End}},
        {"Slash", {TokenKind::Slash, TokenKind::End}},
        {"Mod", {TokenKind::Mod, TokenKind::End}},
        {"Equal", {TokenKind::Equal, TokenKind::End}},
        {"NotEqual", {TokenKind::NotEqual, TokenKind::End}},
        {"Less", {TokenKind::Less, TokenKind::End}},
        {"LessEqual", {TokenKind::LessEqual, TokenKind::End}},
        {"Greater", {TokenKind::Greater, TokenKind::End}},
        {"GreaterEqual", {TokenKind::GreaterEqual, TokenKind::End}},
        {"And", {TokenKind::And, TokenKind::End}},
        {"Or", {TokenKind::Or, TokenKind::End}},
        {"Not", {TokenKind::Not, TokenKind::End}},
        {"BitAnd", {TokenKind::BitAnd, TokenKind::End}},
        {"BitOr", {TokenKind::BitOr, TokenKind::End}},
        {"BitXor", {TokenKind::BitXor, TokenKind::End}},
        {"BitNot", {TokenKind::BitNot, TokenKind::End}},
        {"ShiftLeft", {TokenKind::ShiftLeft, TokenKind::End}},
        {"ShiftRight", {TokenKind::ShiftRight, TokenKind::End}},
        {"Assign", {TokenKind::Assign, TokenKind::End}},
        {"Is", {TokenKind::Is, TokenKind::End}},
        {"As", {TokenKind::As, TokenKind::End}},
        {"AddAssign", {TokenKind::Compound, TokenKind::Plus}},
        {"SubAssign", {TokenKind::Compound, TokenKind::Minus}},
        {"MulAssign", {TokenKind::Compound, TokenKind::Star}},
        {"DivAssign", {TokenKind::Compound, TokenKind::Slash}},
        {"ModAssign", {TokenKind::Compound, TokenKind::Mod}},
        {"BitAndAssign", {TokenKind::Compound, TokenKind::BitAnd}},
        {"BitOrAssign", {TokenKind::Compound, TokenKind::BitOr}},
        {"BitXorAssign", {TokenKind::Compound, TokenKind::BitXor}},
        {"ShiftLeftAssign", {TokenKind::Compound, TokenKind::ShiftLeft}},
        {"ShiftRightAssign", {TokenKind::Compound, TokenKind::ShiftRight}},
    };
    auto It = Table.find(Name);
    if (It == Table.end())
        throw std::runtime_error("fgrammar: unknown operator kind '" + std::string(Name) + "'");
    return It->second;
}

SyntaxConfig LoadSyntaxConfig(std::string_view ConfigText)
{
    TomlValue Root = TomlParser(ConfigText).Parse();
    SyntaxConfig Cfg;

    if (auto* Meta = Root.Find("meta"))
    {
        if (auto* V = Meta->Find("name"); V && V->Type == TomlValue::Kind::String)
            Cfg.Name = V->StrVal;
        if (auto* V = Meta->Find("version"); V && V->Type == TomlValue::Kind::Int)
            Cfg.Version = static_cast<int>(V->IntVal);
        if (auto* V = Meta->Find("extensions"))
            Cfg.Extensions = ReadStringArray(*V, "meta.extensions");
    }

    if (auto* Lex = Root.Find("lexer"))
    {
        if (auto* V = Lex->Find("case_sensitive"); V && V->Type == TomlValue::Kind::Bool)
            Cfg.Lexer.KeywordCaseSensitive = V->BoolVal;
        if (auto* V = Lex->Find("keyword_case_sensitive"); V && V->Type == TomlValue::Kind::Bool)
            Cfg.Lexer.KeywordCaseSensitive = V->BoolVal;
        if (auto* V = Lex->Find("identifier_case_sensitive"); V && V->Type == TomlValue::Kind::Bool)
            Cfg.Lexer.IdentifierCaseSensitive = V->BoolVal;
        if (auto* V = Lex->Find("unicode_ident"); V && V->Type == TomlValue::Kind::Bool)
            Cfg.Lexer.UnicodeIdent = V->BoolVal;
        if (auto* V = Lex->Find("statement_terminator"); V && V->Type == TomlValue::Kind::String)
            Cfg.Lexer.NewlineTerminates = (V->StrVal == "newline");
        if (auto* V = Lex->Find("indentation_blocks"); V && V->Type == TomlValue::Kind::Bool)
            Cfg.Lexer.IndentationBlocks = V->BoolVal;
        if (auto* V = Lex->Find("paren_ignores_newline"); V && V->Type == TomlValue::Kind::Bool)
            Cfg.Lexer.ParenIgnoresNewline = V->BoolVal;
        if (auto* V = Lex->Find("line_continuation"); V && V->Type == TomlValue::Kind::String)
            Cfg.Lexer.LineContinuation = V->StrVal;
        if (auto* V = Lex->Find("line_comments"))
            Cfg.Lexer.LineComments = ReadStringArray(*V, "lexer.line_comments");
        if (auto* V = Lex->Find("block_comments"); V && V->Type == TomlValue::Kind::Array)
        {
            for (const auto& Pair : V->ArrVal)
            {
                auto P = ReadStringArray(Pair, "lexer.block_comments[]");
                if (P.size() != 2)
                    throw std::runtime_error("fgrammar: block_comments entry requires [open, close]");
                Cfg.Lexer.BlockComments.emplace_back(std::move(P[0]), std::move(P[1]));
            }
        }
        if (auto* V = Lex->Find("string_quotes"))
            Cfg.Lexer.StringQuotes = ReadStringArray(*V, "lexer.string_quotes");
        if (auto* V = Lex->Find("string_escape"); V && V->Type == TomlValue::Kind::String)
            Cfg.Lexer.DoubledStringEscape = (V->StrVal == "doubled");
        if (auto* Lits = Lex->Find("literals"))
        {
            if (auto* V = Lits->Find("true"); V && V->Type == TomlValue::Kind::String)
                Cfg.Lexer.LiteralTrue = V->StrVal;
            if (auto* V = Lits->Find("false"); V && V->Type == TomlValue::Kind::String)
                Cfg.Lexer.LiteralFalse = V->StrVal;
            if (auto* V = Lits->Find("null"); V && V->Type == TomlValue::Kind::String)
                Cfg.Lexer.LiteralNull = V->StrVal;
        }
        if (auto* Q = Lex->Find("quick_lines"); Q && Q->Type == TomlValue::Kind::Table)
        {
            Cfg.Lexer.EnableQuickLines = true;
            if (auto* V = Q->Find("hash"); V && V->Type == TomlValue::Kind::String)
                Cfg.Lexer.QuickHash = V->StrVal;
            if (auto* V = Q->Find("dollar"); V && V->Type == TomlValue::Kind::String)
                Cfg.Lexer.QuickDollar = V->StrVal;
            if (auto* V = Q->Find("ampersand"); V && V->Type == TomlValue::Kind::String)
                Cfg.Lexer.QuickAmpersand = V->StrVal;
            if (auto* V = Q->Find("right_angle"); V && V->Type == TomlValue::Kind::String)
                Cfg.Lexer.QuickRightAngle = V->StrVal;
        }
    }

    if (auto* Types = Root.Find("types"); Types && Types->Type == TomlValue::Kind::Table)
    {
        for (const auto& [K, V] : Types->TableVal)
        {
            if (V.Type != TomlValue::Kind::String)
                throw std::runtime_error("fgrammar: [types] values must be strings");
            if (Cfg.TypeMap.emplace(Cfg.Lexer.KeywordCaseSensitive ? K : FoldAscii(K), V.StrVal).second)
                Cfg.DisplayTypes.push_back(K);
        }
    }

    if (auto* FfiTypes = Root.Find("ffi_types"); FfiTypes && FfiTypes->Type == TomlValue::Kind::Table)
    {
        for (const auto& [K, V] : FfiTypes->TableVal)
        {
            if (V.Type != TomlValue::Kind::String)
                throw std::runtime_error("fgrammar: [ffi_types] values must be strings");
            Cfg.FfiTypeMap.emplace(Cfg.Lexer.KeywordCaseSensitive ? K : FoldAscii(K), V.StrVal);
        }
    }

    if (auto* Ops = Root.Find("operators"); Ops && Ops->Type == TomlValue::Kind::Table)
    {
        auto ParseOpTable = [&](const TomlValue* Sub, std::vector<OperatorRule>& Dest, bool IsTypeInfix)
        {
            if (!Sub || Sub->Type != TomlValue::Kind::Table)
                return;
            for (const auto& [Sym, Spec] : Sub->TableVal)
            {
                if (Spec.Type != TomlValue::Kind::Table)
                    throw std::runtime_error("fgrammar: operator spec must be an inline table");
                auto* OpV = Spec.Find("op");
                auto* PrecV = Spec.Find("prec");
                if (!OpV || OpV->Type != TomlValue::Kind::String || !PrecV || PrecV->Type != TomlValue::Kind::Int)
                    throw std::runtime_error("fgrammar: operator spec requires op and prec");
                OperatorRule R;
                R.Symbol = Sym;
                R.Parts = SplitSpaceParts(Sym);
                if (R.Parts.empty())
                    throw std::runtime_error("fgrammar: empty operator symbol");
                auto [K, Comp] = ParseOperatorKind(OpV->StrVal);
                R.Op = K;
                R.CompoundOp = Comp;
                R.Precedence = static_cast<int>(PrecV->IntVal);
                R.IsTypeInfix = IsTypeInfix;
                if (auto* Assoc = Spec.Find("assoc"); Assoc && Assoc->Type == TomlValue::Kind::String)
                    R.RightAssoc = (Assoc->StrVal == "right");
                for (const auto& Part : R.Parts)
                    RegisterLiteral(Cfg, Part);
                Dest.push_back(std::move(R));
            }
        };

        ParseOpTable(Ops->Find("prefix"), Cfg.PrefixOps, false);
        ParseOpTable(Ops->Find("infix"), Cfg.InfixOps, false);
        ParseOpTable(Ops->Find("type_infix"), Cfg.InfixOps, true);

        // 按运算符词数降序排列，保证多词运算符优先于单词运算符匹配
        std::stable_sort(Cfg.PrefixOps.begin(), Cfg.PrefixOps.end(),
                         [](const auto& A, const auto& B) { return A.Parts.size() > B.Parts.size(); });
        std::stable_sort(Cfg.InfixOps.begin(), Cfg.InfixOps.end(),
                         [](const auto& A, const auto& B) { return A.Parts.size() > B.Parts.size(); });

        if (auto* Post = Ops->Find("postfix"); Post && Post->Type == TomlValue::Kind::Table)
        {
            for (const auto& [Name, Spec] : Post->TableVal)
            {
                auto* PatV = Spec.Find("pattern");
                auto* EmitV = Spec.Find("emit");
                if (!PatV || PatV->Type != TomlValue::Kind::String || !EmitV || EmitV->Type != TomlValue::Kind::String)
                    throw std::runtime_error("fgrammar: postfix rule '" + Name + "' requires pattern and emit");
                PostfixRule PR;
                PR.Name = Name;
                PR.Pattern = PatternParser(PatV->StrVal).Parse();
                PR.Emit = EmitParser(EmitV->StrVal).Parse();
                CollectPatternLiterals(Cfg, *PR.Pattern);
                Cfg.PostfixRules.push_back(std::move(PR));
            }
        }
    }

    if (auto* Gram = Root.Find("grammar"); Gram && Gram->Type == TomlValue::Kind::Table)
    {
        for (const auto& [RuleName, AltsV] : Gram->TableVal)
        {
            if (AltsV.Type != TomlValue::Kind::Array)
                throw std::runtime_error("fgrammar: grammar rule '" + RuleName + "' must be an array");
            std::vector<RuleAlternative> Alts;
            for (const auto& Entry : AltsV.ArrVal)
            {
                auto* PatV = Entry.Find("pattern");
                auto* EmitV = Entry.Find("emit");
                if (!PatV || PatV->Type != TomlValue::Kind::String || !EmitV || EmitV->Type != TomlValue::Kind::String)
                    throw std::runtime_error("fgrammar: grammar entry in '" + RuleName + "' requires pattern and emit");
                RuleAlternative Alt;
                Alt.Pattern = PatternParser(PatV->StrVal).Parse();
                Alt.Emit = EmitParser(EmitV->StrVal).Parse();
                CollectPatternLiterals(Cfg, *Alt.Pattern);
                Alts.push_back(std::move(Alt));
            }
            Cfg.Rules.emplace(RuleName, std::move(Alts));
        }
    }

    // 注册内置字面量关键字与常用括号符号
    RegisterLiteral(Cfg, Cfg.Lexer.LiteralTrue);
    RegisterLiteral(Cfg, Cfg.Lexer.LiteralFalse);
    RegisterLiteral(Cfg, Cfg.Lexer.LiteralNull);
    for (const char* BaseSym : {"(", ")", "[", "]", "{", "}", ",", "."})
        RegisterLiteral(Cfg, BaseSym);

    // 符号按长度降序排列，供 Lexer 最长前缀匹配
    std::sort(Cfg.Symbols.begin(), Cfg.Symbols.end(),
              [](const std::string& A, const std::string& B) { return A.size() > B.size(); });

    return Cfg;
}

} // namespace Feather::CompilerDetail
