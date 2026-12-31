// Feather 源码编译器主实现：串联词法分析（Lexer）、递归下降语法分析（Parser）、
// 类与类型语义分析（ClassAnalysis.inc）、寄存器字节码生成（Emitter）以及验证/特化管线。
#include "Ast.hpp"
#if FEATHER_ENABLE_CUSTOM_SYNTAX
#include "CustomSyntax.h"
#endif
#include "../Bytecode/Verifier.h"
#include "../Identifier.hpp"
#include "../Bytecode/Instruction.h"
#include <Feather/Config.h>
#include "../FunctionType.hpp"
#include "../TypeParameters.hpp"
#include "../Value/StringMembers.h"
#include "../Value/ReflectionTypes.hpp"
#include "../Value/BufferMembers.h"
#include "../Value/ArrayMembers.h"
#include <cmath>
#ifdef FEATHER_ENABLE_FFI
#include "../ForeignAbi.hpp"
#endif
#include <Feather/Compiler.h>
#include <Feather/Utf8.hpp>
#include <Feather/FileModulePath.hpp>

#include <algorithm>
#include <bit>
#include <charconv>
#include <cctype>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_set>
#include <utility>

namespace Feather
{
namespace CompilerDetail
{

std::pair<std::vector<std::pair<std::string, std::string>>, std::size_t> ScanLeadingDirectives(std::string_view Source)
{
    std::vector<std::pair<std::string, std::string>> Directives;
    std::size_t Pos = 0;
    // 跳过可选 UTF-8 BOM
    if (Source.size() >= 3 && static_cast<unsigned char>(Source[0]) == 0xEF &&
        static_cast<unsigned char>(Source[1]) == 0xBB && static_cast<unsigned char>(Source[2]) == 0xBF)
    {
        Pos = 3;
    }

    auto IsHws = [](char C) { return C == ' ' || C == '\t'; };
    auto IsKeyStart = [](unsigned char C) { return (C >= 'A' && C <= 'Z') || (C >= 'a' && C <= 'z') || C == '_'; };
    auto IsKeyChar = [](unsigned char C)
    { return (C >= 'A' && C <= 'Z') || (C >= 'a' && C <= 'z') || (C >= '0' && C <= '9') || C == '_' || C == '-'; };

    std::size_t Consumed = Pos;
    while (Pos < Source.size())
    {
        std::size_t LineStart = Pos;
        std::size_t LineEnd = Source.find('\n', LineStart);
        std::size_t NextPos = (LineEnd == std::string_view::npos) ? Source.size() : (LineEnd + 1);
        std::string_view Line = Source.substr(LineStart, (LineEnd == std::string_view::npos ? Source.size() : LineEnd) - LineStart);
        if (!Line.empty() && Line.back() == '\r')
            Line.remove_suffix(1);

        std::size_t I = 0;
        while (I < Line.size() && IsHws(Line[I]))
            ++I;
        if (I + 2 > Line.size() || Line[I] != '/' || Line[I + 1] != '/')
            break;
        I += 2;
        while (I < Line.size() && IsHws(Line[I]))
            ++I;
        if (I + 2 > Line.size() || Line[I] != '<' || Line[I + 1] != '!')
            break;
        I += 2;

        // '!' 后必须紧跟属性名，不允许空白
        if (I >= Line.size() || !IsKeyStart(static_cast<unsigned char>(Line[I])))
            break;
        std::size_t KeyStart = I;
        while (I < Line.size() && IsKeyChar(static_cast<unsigned char>(Line[I])))
            ++I;
        std::string_view Key = Line.substr(KeyStart, I - KeyStart);

        // 属性名与属性值之间至少一个水平空白
        if (I >= Line.size() || !IsHws(Line[I]))
            break;
        while (I < Line.size() && IsHws(Line[I]))
            ++I;

        std::size_t Close = Line.find('>', I);
        if (Close == std::string_view::npos)
            break;

        // '>' 之后只允许水平空白，出现任何非空白文本则视为不合法行并立即停止扫描
        bool TrailingNonWs = false;
        for (std::size_t J = Close + 1; J < Line.size(); ++J)
        {
            if (!IsHws(Line[J]))
            {
                TrailingNonWs = true;
                break;
            }
        }
        if (TrailingNonWs)
            break;

        std::string_view Value = Line.substr(I, Close - I);
        while (!Value.empty() && IsHws(Value.back()))
            Value.remove_suffix(1);
        if (Value.empty())
            break;

        Directives.emplace_back(std::string(Key), std::string(Value));
        Pos = NextPos;
        Consumed = Pos;
    }

    return {std::move(Directives), Consumed};
}

std::string StripLeadingDirectives(std::string_view Source)
{
    auto [Directives, Consumed] = ScanLeadingDirectives(Source);
    if (Directives.empty())
        return std::string(Source);
    std::string Out(Source);
    for (std::size_t I = 0; I < Consumed && I < Out.size(); ++I)
    {
        if (Out[I] != '\r' && Out[I] != '\n')
            Out[I] = ' ';
    }
    return Out;
}

} // namespace CompilerDetail

std::vector<SourceDirective> ParseSourceDirectives(std::string_view Source)
{
    auto [Raw, Consumed] = CompilerDetail::ScanLeadingDirectives(Source);
    (void)Consumed;
    std::vector<SourceDirective> Out;
    Out.reserve(Raw.size());
    for (auto& [K, V] : Raw)
        Out.push_back(SourceDirective{std::move(K), std::move(V)});
    return Out;
}

namespace
{

using namespace CompilerDetail;

// 词法分析器：校验源文本 UTF-8 合法性，扫描关键字、字面量、运算符及行首快捷指令（#/$&/>）。
class Lexer
{
public:
    explicit Lexer(std::string_view Input) : Input(Input)
    {
    }

    std::vector<Token> Scan()
    {
        if (auto Invalid = InvalidUtf8(Input))
        {
            Token At{TokenKind::End, {}, *Invalid, 1, 1};
            while (Position < *Invalid)
                Advance();
            At.Line = Line;
            At.Column = Column;
            Fail(At, "invalid UTF-8 source");
        }
        std::vector<Token> Output;
        bool AtLineStart = true;
        while (Position < Input.size())
        {
            char C = Input[Position];
            if (C == ' ' || C == '\t' || C == '\r' || C == '\n')
            {
                if (C == '\n' || C == '\r')
                    AtLineStart = true;
                Advance();
                continue;
            }
            if (C == '/' && Position + 1 < Input.size() && Input[Position + 1] == '/')
            {
                while (Position < Input.size() && Input[Position] != '\n' && Input[Position] != '\r')
                    Advance();
                continue;
            }
            Token Start{TokenKind::End, {}, Position, Line, Column};
            if (Input.substr(Position, 2) == "/*")
            {
                Advance();
                Advance();
                while (Position < Input.size() && Input.substr(Position, 2) != "*/")
                    Advance();
                if (Position == Input.size())
                    Fail(Start, "unterminated block comment");
                Advance();
                Advance();
                AtLineStart = false;
                continue;
            }
            if (AtLineStart && (C == '#' || C == '$' || C == '&' || C == '>'))
            {
                Start.Kind = C == '#'   ? TokenKind::QuickHash
                             : C == '$' ? TokenKind::QuickDollar
                             : C == '&' ? TokenKind::QuickAmpersand
                                        : TokenKind::QuickRightAngle;
                Advance();
                while (Position < Input.size() && Input[Position] != '\n' && Input[Position] != '\r')
                {
                    if (Input[Position] == '\\' && Position + 2 < Input.size() && Input[Position + 1] == '/' &&
                        Input[Position + 2] == '/')
                    {
                        Start.Text += "//";
                        Advance();
                        Advance();
                        Advance();
                    }
                    else if (Input[Position] == '/' && Position + 1 < Input.size() && Input[Position + 1] == '/')
                        break;
                    else
                    {
                        Start.Text += Input[Position];
                        Advance();
                    }
                }
                while (!Start.Text.empty() && (Start.Text.back() == ' ' || Start.Text.back() == '\t'))
                    Start.Text.pop_back();
                Output.push_back(std::move(Start));
                AtLineStart = false;
                continue;
            }
            if (IsIdentifierStart(C))
            {
                std::size_t Begin = Position;
                do
                {
                    Advance();
                } while (Position < Input.size() && IsIdentifierPart(Input[Position]));
                Start.Text = std::string(Input.substr(Begin, Position - Begin));
                static const std::unordered_map<std::string, TokenKind> Keywords{{"class", TokenKind::Class},
                                                                                 {"interface", TokenKind::Interface},
                                                                                 {"this", TokenKind::This},
                                                                                 {"dynamic", TokenKind::Dynamic},
                                                                                 {"extend", TokenKind::Extend},
                                                                                 {"implement", TokenKind::Implement},
                                                                                 {"super", TokenKind::Super},
                                                                                 {"public", TokenKind::Public},
                                                                                 {"protected", TokenKind::Protected},
                                                                                 {"private", TokenKind::Private},
                                                                                 {"static", TokenKind::Static},
                                                                                 {"override", TokenKind::Override},
                                                                                 {"as", TokenKind::As},
                                                                                 {"typedef", TokenKind::TypeAlias},
                                                                                 {"enum", TokenKind::Enum},
                                                                                 {"is", TokenKind::Is},
                                                                                 {"declare", TokenKind::Declare},
                                                                                 {"byref", TokenKind::ByRef},
                                                                                 {"def", TokenKind::Def},
                                                                                 {"var", TokenKind::Var},
                                                                                 {"import", TokenKind::Import},
                                                                                 {"export", TokenKind::Export},
                                                                                 {"return", TokenKind::Return},
                                                                                 {"try", TokenKind::Try},
                                                                                 {"catch", TokenKind::Catch},
                                                                                 {"finally", TokenKind::Finally},
                                                                                 {"throw", TokenKind::Throw},
                                                                                 {"if", TokenKind::If},
                                                                                 {"else", TokenKind::Else},
                                                                                 {"while", TokenKind::While},
                                                                                 {"for", TokenKind::For},
                                                                                 {"select", TokenKind::Select},
                                                                                 {"out", TokenKind::Out},
                                                                                 {"case", TokenKind::Case},
                                                                                 {"default", TokenKind::Default},
                                                                                 {"break", TokenKind::Break},
                                                                                 {"continue", TokenKind::Continue},
                                                                                 {"null", TokenKind::Null},
                                                                                 {"true", TokenKind::True},
                                                                                 {"false", TokenKind::False},
                                                                                 {"object", TokenKind::Object},
                                                                                 {"byte", TokenKind::Byte}};
                auto Found = Keywords.find(Start.Text);
                Start.Kind = Found == Keywords.end() ? TokenKind::Name : Found->second;
            }
            else if (IsDecimalDigit(C))
            {
                std::size_t Begin = Position;
                do
                {
                    Advance();
                } while (Position < Input.size() && IsDecimalDigit(Input[Position]));
                if (Position < Input.size() && Input[Position] == '.')
                {
                    if (Position + 1 < Input.size() && IsDecimalDigit(Input[Position + 1]))
                    {
                        Advance();
                        do
                        {
                            Advance();
                        } while (Position < Input.size() && IsDecimalDigit(Input[Position]));
                    }
                }
                if (Position < Input.size() && (Input[Position] == 'e' || Input[Position] == 'E'))
                {
                    Advance();
                    if (Position < Input.size() && (Input[Position] == '+' || Input[Position] == '-'))
                        Advance();
                    if (Position == Input.size() || !IsDecimalDigit(Input[Position]))
                        Fail(Start, "invalid number exponent");
                    do
                    {
                        Advance();
                    } while (Position < Input.size() && IsDecimalDigit(Input[Position]));
                }
                Start.Kind = TokenKind::Number;
                Start.Text = std::string(Input.substr(Begin, Position - Begin));
            }
            else if (C == '"')
            {
                Advance();
                Start.Kind = TokenKind::String;
                bool Closed = false;
                while (Position < Input.size())
                {
                    C = Input[Position];
                    if (C == '"')
                    {
                        Advance();
                        Closed = true;
                        break;
                    }
                    if (C == '\n' || C == '\r')
                        Fail(Start, "newline in string");
                    if (C == '\\')
                    {
                        Advance();
                        if (Position == Input.size())
                            Fail(Start, "unterminated escape");
                        switch (Input[Position])
                        {
                        case '\\':
                            Start.Text += '\\';
                            break;
                        case '"':
                            Start.Text += '"';
                            break;
                        case 'n':
                            Start.Text += '\n';
                            break;
                        case 'r':
                            Start.Text += '\r';
                            break;
                        case 't':
                            Start.Text += '\t';
                            break;
                        default:
                            Fail(Start, "invalid string escape");
                        }
                    }
                    else
                        Start.Text += C;
                    Advance();
                }
                if (!Closed)
                    Fail(Start, "unterminated string");
                try
                {
                    ValidateUtf8(Start.Text);
                }
                catch (const std::exception&)
                {
                    Fail(Start, "invalid UTF-8 string");
                }
            }
            else
            {
                Advance();
                switch (C)
                {
                case '&':
                    Start.Kind = Take('&') ? TokenKind::And : TokenKind::BitAnd;
                    break;
                case '|':
                    Start.Kind = Take('|') ? TokenKind::Or : TokenKind::BitOr;
                    break;
                case '^':
                    Start.Kind = TokenKind::BitXor;
                    break;
                case '~':
                    Start.Kind = TokenKind::BitNot;
                    break;
                case '%':
                    Start.Kind = TokenKind::Mod;
                    break;
                case ':':
                    Start.Kind = TokenKind::Colon;
                    break;
                case '@':
                    Start.Kind = TokenKind::At;
                    break;
                case '(':
                    Start.Kind = TokenKind::LeftParen;
                    break;
                case ')':
                    Start.Kind = TokenKind::RightParen;
                    break;
                case '{':
                    Start.Kind = TokenKind::LeftBrace;
                    break;
                case '}':
                    Start.Kind = TokenKind::RightBrace;
                    break;
                case '[':
                    Start.Kind = TokenKind::LeftBracket;
                    break;
                case ']':
                    Start.Kind = TokenKind::RightBracket;
                    break;
                case ',':
                    Start.Kind = TokenKind::Comma;
                    break;
                case '.':
                    Start.Kind = TokenKind::Dot;
                    break;
                case ';':
                    Start.Kind = TokenKind::Semicolon;
                    break;
                case '<':
                    if (Take('<'))
                    {
                        Start.Kind = TokenKind::ShiftLeft;
                        break;
                    }
                    [[fallthrough]];
                case '>':
                    if (Position < Input.size() && Input[Position] == '=')
                    {
                        Advance();
                        Start.Kind = C == '<' ? TokenKind::LessEqual : TokenKind::GreaterEqual;
                    }
                    else
                    {
                        Start.Kind = C == '<' ? TokenKind::Less : TokenKind::Greater;
                    }
                    break;
                case '+':
                    Start.Kind = TokenKind::Plus;
                    break;
                case '-':
                    if (Position < Input.size() && Input[Position] == '>')
                    {
                        Advance();
                        Start.Kind = TokenKind::Arrow;
                    }
                    else
                        Start.Kind = TokenKind::Minus;
                    break;
                case '*':
                    Start.Kind = TokenKind::Star;
                    break;
                case '/':
                    Start.Kind = TokenKind::Slash;
                    break;
                case '=':
                    if (Position < Input.size() && Input[Position] == '=')
                    {
                        Advance();
                        Start.Kind = TokenKind::Equal;
                    }
                    else
                        Start.Kind = TokenKind::Assign;
                    break;
                case '!':
                    if (Position < Input.size() && Input[Position] == '=')
                    {
                        Advance();
                        Start.Kind = TokenKind::NotEqual;
                    }
                    else
                        Start.Kind = TokenKind::Not;
                    break;
                default:
                    Fail(Start, "unexpected character");
                }
                switch (Start.Kind)
                {
                case TokenKind::Plus:
                case TokenKind::Minus:
                case TokenKind::Star:
                case TokenKind::Slash:
                case TokenKind::Mod:
                case TokenKind::BitAnd:
                case TokenKind::BitOr:
                case TokenKind::BitXor:
                case TokenKind::ShiftLeft:
                    if (Take('='))
                    {
                        Start.CompoundOperator = Start.Kind;
                        Start.Kind = TokenKind::Compound;
                    }
                    break;
                default:
                    break;
                }
            }
            Output.push_back(std::move(Start));
            AtLineStart = false;
        }
        Output.push_back({TokenKind::End, {}, Position, Line, Column});
        return Output;
    }

private:
    bool Take(char C)
    {
        if (Position == Input.size() || Input[Position] != C)
            return false;
        Advance();
        return true;
    }

    void Advance()
    {
        const char C = Input[Position++];
        if (C == '\r' || C == '\n')
        {
            if (C == '\r' || Position < 2 || Input[Position - 2] != '\r')
                ++Line;
            Column = 1;
        }
        else
            ++Column;
    }

    std::string_view Input;
    std::size_t Position = 0, Line = 1, Column = 1;
};

// 递归下降语法分析器：将 Token 流解析为 ProgramAst（Declarations 为真时仅解析原生声明头）。
class Parser
{
public:
    explicit Parser(std::vector<Token> Tokens, bool Declarations)
        : Tokens(std::move(Tokens)), Declarations(Declarations)
    {
    }

    bool Declarations;

    ProgramAst Parse()
    {
        ProgramAst Result;
        // 先预索引所有 typedef 别名位置，使类型注解可以先于其别名定义出现。
        for (std::size_t I = 0; I + 3 < Tokens.size(); ++I)
        {
            if (Tokens[I].Kind == TokenKind::TypeAlias && Tokens[I + 1].Kind == TokenKind::Name &&
                Tokens[I + 2].Kind == TokenKind::Assign)
            {
                AliasPositions.emplace(Tokens[I + 1].Text, I + 3);
            }
        }
#ifdef FEATHER_ENABLE_FFI
        for (std::size_t I = 0; I + 4 < Tokens.size(); ++I)
        {
            if (Tokens[I].Kind != TokenKind::Declare || Tokens[I + 1].Kind != TokenKind::Def ||
                Tokens[I + 2].Kind != TokenKind::Name || Tokens[I + 3].Kind != TokenKind::LeftParen)
                continue;
            auto End = I + 4;
            while (End < Tokens.size() &&
                   (Tokens[End].Kind == TokenKind::Name || Tokens[End].Kind == TokenKind::ByRef ||
                    Tokens[End].Kind == TokenKind::Colon || Tokens[End].Kind == TokenKind::Comma))
                ++End;
            if (End + 3 >= Tokens.size() || Tokens[End].Kind != TokenKind::RightParen ||
                Tokens[End + 1].Kind != TokenKind::Colon || Tokens[End + 3].Kind != TokenKind::Semicolon)
                continue;
            Position = I + 3;
            auto F = ParseForeign(Tokens[I], Tokens[I + 2].Text);
            if (Foreign::Lookup(F.Name) || F.Name == "number" || F.Name == "bool" || F.Name == "string")
                Fail(Tokens[I + 2], "reserved callback type name");
            CallbackTypes.emplace(F.Name, F.ForeignSignature);
            I = Position - 1;
        }
        Position = 0;
#endif
        std::unordered_set<std::string> Declared;
        while (!Check(TokenKind::End))
        {
            bool Exported = Match(TokenKind::Export);
            if (Match(TokenKind::Import))
            {
                const auto At = Previous();
                if (Exported)
                    Fail(At, "cannot export an import binding");
                auto Alias = Expect(TokenKind::Name, "expected module identifier");
                if (!Declared.insert(Alias.Text).second)
                    Fail(Alias, "duplicate global declaration");
                auto Path = Alias;
                if (!Check(TokenKind::Semicolon))
                {
                    if (Expect(TokenKind::Name, "expected from or ';'").Text != "from")
                        Fail(Previous(), "expected from");
                    Path = Expect(TokenKind::String, "expected literal module specifier");
                }
                if (Path.Text.empty() || Path.Text.find('\0') != std::string::npos)
                    Fail(Path, "invalid module specifier");
                Expect(TokenKind::Semicolon, "expected ';'");
                auto Binding = Make(NodeKind::Var, Alias);
                Binding->Name = Alias.Text;
                auto Import = Make(NodeKind::Import, At);
                Import->Name = Path.Text;
                Binding->Children.push_back(std::move(Import));
                Result.Statements.push_back(std::move(Binding));
            }
            else if (Match(TokenKind::Enum))
            {
                auto Name = Expect(TokenKind::Name, "expected enum name");
                if (!Declared.insert(Name.Text).second)
                {
                    Fail(Name, "duplicate global declaration");
                }
                if (Exported)
                    Result.Exports.push_back(Name.Text);
                ParseEnum(Result, Name);
            }
            else if (Match(TokenKind::TypeAlias))
            {
                if (Exported)
                {
                    Fail(Previous(), "type aliases are local to the module");
                }
                auto Name = Expect(TokenKind::Name, "expected alias name");
                if (!Declared.insert(Name.Text).second || Name.Text == "number" || Name.Text == "bool" ||
                    Name.Text == "void" || Name.Text == "string" || Name.Text == "pointer")
                {
                    Fail(Name, "duplicate or reserved type alias");
                }
                Expect(TokenKind::Assign, "expected '='");
                Result.Aliases.emplace_back(Name, TypeName());
                Expect(TokenKind::Semicolon, "expected ';'");
            }
            else if (Match(TokenKind::Class) || Match(TokenKind::Interface))
            {
                const auto& Name = ParseClass(Previous().Kind == TokenKind::Interface, Result);
                if (!Declared.insert(Name.Text).second)
                    Fail(Name, "duplicate global declaration");
                if (Exported)
                    Result.Exports.push_back(Name.Text);
            }
            else if (Check(TokenKind::Declare) || Check(TokenKind::Def))
            {
                bool Foreign = Match(TokenKind::Declare);
                Expect(TokenKind::Def, "expected def");
                auto At = Previous();
                auto Name = Expect(TokenKind::Name, "expected function name").Text;
                auto Function = Foreign ? ParseForeign(At, std::move(Name)) : ParseFunction(At, std::move(Name));
                if (!Declared.insert(Function.Name).second)
                    Fail(Function.At, "duplicate global declaration");
                if (!Function.Body && Foreign)
                {
                    if (Exported)
                        Fail(At, "callback type names are local to the module");
                    auto Alias = At;
                    Alias.Text = Function.Name;
                    Result.Aliases.emplace_back(Alias, Function.ForeignSignature);
                    continue;
                }
                if (Exported)
                    Result.Exports.push_back(Function.Name);
                Result.Functions.push_back(std::move(Function));
            }
            else
            {
                if (Exported && !Check(TokenKind::Var))
                    Fail(Peek(), "export requires a top-level var or def declaration");
                auto Statement = ParseStatement();
                if (Statement->Kind == NodeKind::Var && !Declared.insert(Statement->Name).second)
                    Fail(Statement->At, "duplicate global declaration");
                if (Exported)
                    Result.Exports.push_back(Statement->Name);
                Result.Statements.push_back(std::move(Statement));
            }
        }
        Result.QualifiedTypeReferences = std::move(QualifiedTypeReferences);
        return Result;
    }

private:
    const Token& Peek() const
    {
        return Tokens[Position];
    }

    const Token& Previous() const
    {
        return Tokens[Position - 1];
    }

    bool Check(TokenKind Kind) const
    {
        return Peek().Kind == Kind;
    }

    bool Match(TokenKind Kind)
    {
        if (!Check(Kind))
            return false;
        ++Position;
        return true;
    }

    Token Expect(TokenKind Kind, const char* Message)
    {
        if (!Check(Kind))
            Fail(Peek(), Message);
        return Tokens[Position++];
    }

    std::unordered_map<std::string, std::size_t> AliasPositions;
    std::unordered_map<std::string, std::string> ExpandedAliases;
    std::unordered_set<std::string> Expanding;
    std::unordered_map<std::string, std::string> CallbackTypes;
    std::vector<const std::vector<std::string>*> ParameterScopes;

    std::string TypeName(bool Cast = false)
    {
        DepthGuard Guard(Depth, Peek());
        if (Match(TokenKind::LeftParen))
        {
            FunctionType F;
            std::unordered_set<std::string> Names;
            std::size_t Length = 0;
            if (!Check(TokenKind::RightParen))
                do
                {
                    bool Ref = Match(TokenKind::ByRef);
                    if (Check(TokenKind::Name) && Tokens[Position + 1].Kind == TokenKind::Colon)
                    {
                        if (!Names.insert(Peek().Text).second)
                            Fail(Peek(), "duplicate parameter name");
                        Position += 2;
                    }
                    auto Parameter = TypeName();
                    Length += Parameter.size() + 7;
                    if (Length > 65536)
                        Fail(Peek(), "function type too large");
                    F.Parameters.push_back((Ref ? "byref " : "") + Parameter);
                } while (Match(TokenKind::Comma));
            Expect(TokenKind::RightParen, "expected ')'");
            Expect(TokenKind::Arrow, "expected '->' in function type");
            F.Result = TypeName();
            if (Length + F.Result.size() > 65536)
                Fail(Peek(), "function type too large");
            return F.Text();
        }
        if (Match(TokenKind::Byte) || Match(TokenKind::Null) || Match(TokenKind::Dynamic) || Match(TokenKind::Object))
            return Previous().Text;
        auto Name = Expect(TokenKind::Name, "expected type name");
        if (!Check(TokenKind::Dot))
        {
            for (auto It = ParameterScopes.rbegin(); It != ParameterScopes.rend(); ++It)
            {
                if (std::ranges::find(**It, Name.Text) == (*It)->end())
                    continue;
                if (It != ParameterScopes.rbegin())
                    Fail(Name, "nested type cannot capture enclosing type parameter " + Name.Text);
                return Name.Text;
            }
        }
        Name.Text = LexicalType(Name.Text);
        while (Match(TokenKind::Dot))
            Name.Text += "." + Expect(TokenKind::Name, "expected qualified type name").Text;
        if (Name.Text.find('.') != Name.Text.npos)
        {
            QualifiedTypeReferences.push_back(Name);
        }
        else if (auto It = AliasPositions.find(Name.Text); It != AliasPositions.end())
        {
            if (auto Cached = ExpandedAliases.find(Name.Text); Cached != ExpandedAliases.end())
            {
                return Cached->second;
            }
            if (!Expanding.insert(Name.Text).second)
            {
                Fail(Name, "cyclic type alias");
            }
            auto Saved = Position;
            Position = It->second;
            auto Scopes = std::exchange(TypeScopes, {});
            auto Params = std::exchange(ParameterScopes, {});
            auto Type = TypeName();
            ParameterScopes = std::move(Params);
            TypeScopes = std::move(Scopes);
            Position = Saved;
            Expanding.erase(Name.Text);
            ExpandedAliases.emplace(Name.Text, Type);
            return Type;
        }
        if (auto It = CallbackTypes.find(Name.Text); It != CallbackTypes.end())
        {
            return It->second;
        }
        if ((!Cast || GenericEnd(Position)) && Match(TokenKind::Less))
            Name.Text += Arguments();
        return Name.Text;
    }

    std::string Arguments()
    {
        std::string Result = "<";
        do
        {
            if (Result.size() > 1)
                Result += ",";
            Result += TypeName();
            if (Result.size() > 65536)
                Fail(Peek(), "generic type too large");
        } while (Match(TokenKind::Comma));
        if (Check(TokenKind::GreaterEqual))
        {
            // In a type annotation the '=' starts the initializer.
            Tokens[Position].Kind = TokenKind::Assign;
            ++Tokens[Position].Offset;
            ++Tokens[Position].Column;
        }
        else
            Expect(TokenKind::Greater, "expected '>' after type arguments");
        return Result + ">";
    }

    // Probe only the type-list grammar. A failed probe never touches parser state.
    size_t GenericEnd(size_t Start) const
    {
        if (Tokens[Start].Kind != TokenKind::Less)
            return 0;
        size_t I = Start + 1;
        auto Take = [&](TokenKind K)
        {
            if (Tokens[I].Kind != K)
                return false;
            ++I;
            return true;
        };
        auto Type = [&](auto&& Self, unsigned Depth) -> bool
        {
            if (Depth > 256)
                return false;
            if (Take(TokenKind::LeftParen))
            {
                if (!Take(TokenKind::RightParen))
                {
                    do
                    {
                        Take(TokenKind::ByRef);
                        if (Tokens[I].Kind == TokenKind::Name && Tokens[I + 1].Kind == TokenKind::Colon)
                            I += 2;
                        if (!Self(Self, Depth + 1))
                            return false;
                    } while (Take(TokenKind::Comma));
                    if (!Take(TokenKind::RightParen))
                        return false;
                }
                return Take(TokenKind::Arrow) && Self(Self, Depth + 1);
            }
            if (!Take(TokenKind::Name))
                return Take(TokenKind::Dynamic) || Take(TokenKind::Byte) || Take(TokenKind::Null);
            while (Take(TokenKind::Dot))
                if (!Take(TokenKind::Name))
                    return false;
            if (!Take(TokenKind::Less))
                return true;
            do
            {
                if (!Self(Self, Depth + 1))
                    return false;
            } while (Take(TokenKind::Comma));
            return Take(TokenKind::Greater);
        };
        do
        {
            if (!Type(Type, 1))
                return 0;
        } while (Take(TokenKind::Comma));
        return Take(TokenKind::Greater) ? I : 0;
    }

    bool GenericContinuation() const
    {
        auto End = GenericEnd(Position);
        return End && (Tokens[End].Kind == TokenKind::LeftParen || Tokens[End].Kind == TokenKind::Dot);
    }

    void ParseEnum(ProgramAst& Result, const Token& Name)
    {
        EnumLayout Layout{Name.Text};
        Expect(TokenKind::LeftBrace, "expected '{'");
        std::unordered_set<std::string> Members;
        double Next = 0;
        do
        {
            auto Member = Expect(TokenKind::Name, "expected enum member");
            if (!Members.insert(Member.Text).second)
            {
                Fail(Member, "duplicate enum member");
            }
            if (Match(TokenKind::Assign))
            {
                if (!Check(TokenKind::Number) && !Check(TokenKind::Minus))
                {
                    Fail(Peek(), "expected integer literal");
                }
                Next = ParseLiteral().AsNumber();
            }
            if (Next < INT32_MIN || Next > INT32_MAX || Next != std::trunc(Next))
            {
                Fail(Member, "enum value must be a signed 32-bit integer");
            }
            Layout.Entries.push_back({Member.Text, static_cast<std::int32_t>(Next++)});
        } while (Match(TokenKind::Comma) && !Check(TokenKind::RightBrace));
        Expect(TokenKind::RightBrace, "expected '}'");
        Result.Enums.emplace_back(Name, std::move(Layout));
    }

    // Collect direct type members before parsing signatures and method bodies.
    std::vector<std::map<std::string, std::string>> TypeScopes;

    std::string LexicalType(const std::string& Name) const
    {
        auto Dot = Name.find('.');
        for (auto Scope = TypeScopes.rbegin(); Scope != TypeScopes.rend(); ++Scope)
        {
            auto It = Scope->find(Name.substr(0, Dot));
            if (It != Scope->end())
                return It->second + Name.substr(It->first.size());
        }
        return Name;
    }

    const Token& ParseClass(bool Interface, ProgramAst& Result, std::string Prefix = {})
    {
        DepthGuard Guard(Depth, Peek());
        // Reserve the enclosing layout before any recursively parsed members.
        auto Index = Result.Classes.size();
        Result.Classes.emplace_back();
        ClassAst Type;
        Type.Interface = Interface;
        Type.At = Expect(TokenKind::Name, "expected type name");
        Type.At.Text = Prefix + Type.At.Text;
        if (Match(TokenKind::Less))
        {
            do
            {
                auto P = Expect(TokenKind::Name, "expected type parameter");
                if (std::ranges::find(Type.TypeParameters, P.Text) != Type.TypeParameters.end())
                    Fail(P, "duplicate type parameter " + P.Text);
                Type.TypeParameters.push_back(P.Text);
            } while (Match(TokenKind::Comma));
            Expect(TokenKind::Greater, "expected '>' after type parameters");
        }
        ParameterScopes.push_back(&Type.TypeParameters);
        if (!Interface && Match(TokenKind::Colon))
        {
            do
            {
                Type.ColonBases.push_back(TypeName());
            } while (Match(TokenKind::Comma));
        }
        if (!Interface && Match(TokenKind::Extend))
            Type.Parent = TypeName();
        if (!Interface && Match(TokenKind::Implement))
        {
            do
            {
                Type.Interfaces.push_back(TypeName());
            } while (Match(TokenKind::Comma));
        }
        Expect(TokenKind::LeftBrace, "expected type body");
        std::unordered_set<std::string> Names;
        auto& Members = TypeScopes.emplace_back();
        unsigned Braces = 0;
        for (size_t I = Position; I + 1 < Tokens.size(); ++I)
        {
            auto K = Tokens[I].Kind;
            if (K == TokenKind::RightBrace)
            {
                if (!Braces)
                    break;
                --Braces;
            }
            else if (K == TokenKind::LeftBrace)
                ++Braces;
            else if (!Braces && (K == TokenKind::Class || K == TokenKind::Interface || K == TokenKind::Enum))
            {
                const auto& Name = Tokens[I + 1].Text;
                Members.emplace(Name, Type.At.Text + "." + Name);
            }
        }
        while (!Match(TokenKind::RightBrace))
        {
            Visibility Level = Visibility::Public;
            if (Match(TokenKind::Private))
                Level = Visibility::Private;
            else if (Match(TokenKind::Protected))
                Level = Visibility::Protected;
            else
                Match(TokenKind::Public);
            auto RecordAccess = [&](const std::string& Name)
            {
                if (Level == Visibility::Public)
                    return;
                if (Interface)
                    Fail(Peek(), "interface members must be public");
                Type.Access.emplace(Name, MemberAccess{Level, Type.At.Text});
            };
            if (!Interface && (Check(TokenKind::Class) || Check(TokenKind::Interface) || Check(TokenKind::Enum)))
            {
                auto Kind = Tokens[Position++].Kind;
                auto Name = Peek();
                RecordAccess(Name.Text);
                if (!Names.insert(Name.Text).second)
                    Fail(Name, "duplicate member");
                if (Kind == TokenKind::Enum)
                {
                    Name = Expect(TokenKind::Name, "expected enum name");
                    Name.Text = Type.At.Text + "." + Name.Text;
                    ParseEnum(Result, Name);
                }
                else
                {
                    ParseClass(Kind == TokenKind::Interface, Result, Type.At.Text + ".");
                }
                continue;
            }
            if (!Interface && Check(TokenKind::Var))
            {
                auto Field = ParseStatement();
                if (!Names.insert(Field->Name).second)
                    Fail(Field->At, "duplicate member");
                RecordAccess(Field->Name);
                Type.Fields.push_back(std::move(Field));
                continue;
            }
            bool Static = !Interface && Match(TokenKind::Static);
            bool Override = !Interface && Match(TokenKind::Override);
            if (Static && Override)
                Fail(Previous(), "static method cannot override");
            Expect(TokenKind::Def, "expected method declaration");
            auto Name = Expect(TokenKind::Name, "expected method name");
            bool Meta = Name.Text == "meta" && Match(TokenKind::Colon);
            if (Meta)
            {
                auto Slot = Expect(TokenKind::Name, "expected metamethod name");
                if (Slot.Text != "index" && Slot.Text != "index_set" && Slot.Text != "call")
                    Fail(Slot, "unknown metamethod");
                if (Static)
                    Fail(Slot, "metamethod must be an instance method");
                Name.Text += ":" + Slot.Text;
            }
            if (!Names.insert(Name.Text).second)
                Fail(Name, "duplicate member");
            FunctionAst Method;
            Method.At = Name;
            Method.Name = Name.Text;
            Method.Static = Static;
            Method.Override = Override;
            ParseParameters(Method);
            if (Match(TokenKind::Colon))
                Method.ReturnType = TypeName();
            if (Name.Text == Type.At.Text.substr(Prefix.size()))
            {
                if (Static || Override || Interface || !Method.ReturnType.empty())
                    Fail(Name, "invalid constructor declaration");
                Method.Name = "#ctor";
                Method.ReturnType = "void";
            }
            RecordAccess(Method.Name);
            if (Meta && Name.Text != "meta:call")
            {
                bool Setter = Name.Text == "meta:index_set";
                if (Method.Parameters.size() != (Setter ? 2u : 1u) || !Method.ReferenceParameters.empty() ||
                    !Method.RestType.empty() ||
                    std::any_of(Method.Defaults.begin(), Method.Defaults.end(),
                                [](const auto& D) { return D.has_value(); }))
                    Fail(Name, "invalid index metamethod parameters");
                if (Setter && !Method.ReturnType.empty() && Method.ReturnType != "void")
                    Fail(Name, "meta:index_set must return void");
                if (!Setter && Method.ReturnType == "void")
                    Fail(Name, "meta:index must return a value");
            }
            if (Interface)
                Expect(TokenKind::Semicolon, "expected ';' after interface method");
            else
                Method.Body = ParseBlock();
            Type.Methods.push_back(std::move(Method));
        }
        TypeScopes.pop_back();
        ParameterScopes.pop_back();
        Result.Classes[Index] = std::move(Type);
        return Result.Classes[Index].At;
    }

    Value ParseLiteral()
    {
        Token Item = Tokens[Position++];
        switch (Item.Kind)
        {
        case TokenKind::Minus:
        {
            if (!Check(TokenKind::Number))
                Fail(Item, "expected numeric default");
            return Value::Number(-ParseLiteral().AsNumber());
        }
        case TokenKind::Byte:
        {
            Expect(TokenKind::LeftParen, "expected '(' after byte");
            if (!Check(TokenKind::Number))
                Fail(Peek(), "byte default requires a numeric literal");
            auto Input = ParseLiteral();
            Expect(TokenKind::RightParen, "expected ')' after byte literal");
            try
            {
                return Value::Byte(Input.AsNumber());
            }
            catch (const std::invalid_argument& Failure)
            {
                Fail(Item, Failure.what());
            }
        }
        case TokenKind::Null:
            return {};
        case TokenKind::True:
            return Value::Bool(true);
        case TokenKind::False:
            return Value::Bool(false);
        case TokenKind::String:
            return Value::String(Item.Text);
        case TokenKind::Number:
        {
            double Number = 0;
            auto Result = std::from_chars(Item.Text.data(), Item.Text.data() + Item.Text.size(), Number);
            if (Result.ec != std::errc{} || Result.ptr != Item.Text.data() + Item.Text.size() || !std::isfinite(Number))
                Fail(Item, "number out of range");
            return Value::Number(Number);
        }
        default:
            Fail(Item, "expected literal");
        }
    }

    FunctionAst ParseForeign(const Token& At, std::string Name)
    {
#ifndef FEATHER_ENABLE_FFI
        Fail(At, "FFI is disabled in this build");
#else
        FunctionAst F;
        F.At = At;
        F.Name = Name;
        std::unordered_set<std::string> Names;
        Expect(TokenKind::LeftParen, "expected '('");
        if (!Check(TokenKind::RightParen))
            do
            {
                bool Ref = Match(TokenKind::ByRef);
                auto T = Expect(TokenKind::Name, "expected ABI type or parameter name");
                std::string Param;
                if (Match(TokenKind::Colon))
                {
                    Param = T.Text;
                    if (!Names.insert(Param).second)
                        Fail(T, "duplicate parameter");
                    T = Expect(TokenKind::Name, "expected ABI type");
                }
                else
                    Param = "$" + std::to_string(F.Parameters.size());
                auto* Abi = Foreign::Lookup(T.Text);
                auto Callback = CallbackTypes.find(T.Text);
                if (Abi && (Abi->Base == Foreign::Kind::Void || (Ref && Abi->Script == "string")))
                    Fail(T, "invalid foreign parameter type");
                if (!Abi && (Callback == CallbackTypes.end() || Ref))
                    Fail(T, "invalid foreign parameter type");
                auto Type = Abi ? T.Text : Callback->second;
                F.Parameters.push_back(Param);
                F.AbiParameters.push_back((Ref ? "byref " : "") + Type);
                F.ParameterTypes.push_back(Abi ? std::string(Abi->Script) : Type);
                F.Defaults.emplace_back();
            } while (Match(TokenKind::Comma));
        Expect(TokenKind::RightParen, "expected ')'");
        Expect(TokenKind::Colon, "expected foreign return type");
        auto T = Expect(TokenKind::Name, "expected ABI type");
        auto* Result = Foreign::Lookup(T.Text);
        if (!Result || Result->Script == "string")
            Fail(T, "invalid foreign return type");
        F.ReturnType = Result->Script;
        if (Match(TokenKind::Semicolon))
        {
            F.ForeignSignature = "callback" + FunctionType{F.AbiParameters, T.Text}.Text();
            try
            {
                Foreign::CallbackAbi(F.ForeignSignature);
            }
            catch (const std::invalid_argument& E)
            {
                Fail(T, E.what());
            }
            return F;
        }
        if (Expect(TokenKind::Name, "expected from").Text != "from")
            Fail(Previous(), "expected from");
        auto Lib = Expect(TokenKind::String, "expected library name");
        if (Lib.Text.empty() || Lib.Text.find('\0') != std::string::npos)
            Fail(Lib, "invalid library name");
        F.ForeignSignature = Lib.Text + '\0' + Name + '\0' + T.Text;
        for (const auto& P : F.AbiParameters)
            F.ForeignSignature += '\0' + P;
        if (Match(TokenKind::As))
            F.Name = Expect(TokenKind::Name, "expected local function name").Text;
        Expect(TokenKind::Semicolon, "expected ';'");
        F.Body = Make(NodeKind::Block, At);
        return F;
#endif
    }

    FunctionAst ParseFunction(const Token& At, std::string Name)
    {
        FunctionAst Result;
        Result.At = At;
        Result.Name = std::move(Name);
        if (!Result.Name.empty() || Check(TokenKind::LeftParen))
            ParseParameters(Result);
        if (Match(TokenKind::Colon))
            Result.ReturnType = TypeName();
        Result.Body = ParseBlock();
        return Result;
    }

    void ParseParameters(FunctionAst& Result)
    {
        Expect(TokenKind::LeftParen, "expected '('");
        std::unordered_set<std::string> Names;
        bool SawDefault = false;
        if (!Check(TokenKind::RightParen))
            do
            {
                if (Declarations && Match(TokenKind::Dot))
                {
                    Expect(TokenKind::Dot, "expected ...");
                    Expect(TokenKind::Dot, "expected ...");
                    auto Rest = Expect(TokenKind::Name, "expected rest parameter name");
                    if (Names.contains(Rest.Text))
                        Fail(Rest, "duplicate rest parameter");
                    Expect(TokenKind::Colon, "expected rest parameter type");
                    Result.RestType = TypeName();
                    break;
                }
                bool Ref = Match(TokenKind::ByRef);
                auto Parameter = Expect(TokenKind::Name, "expected parameter name");
                if (Ref)
                    Result.ReferenceParameters.insert(Parameter.Text);
                if (!Names.insert(Parameter.Text).second)
                    Fail(Parameter, "duplicate parameter");
                Result.Parameters.push_back(Parameter.Text);
                if (Declarations && !Check(TokenKind::Colon))
                    Fail(Parameter, "native parameter requires a type");
                Result.ParameterTypes.push_back(Match(TokenKind::Colon) ? TypeName() : std::string{});
                if (Ref && (Result.ParameterTypes.back().empty() || Check(TokenKind::Assign)))
                    Fail(Parameter, "byref requires an explicit type and no default");
                if (Match(TokenKind::Assign))
                {
                    SawDefault = true;
                    Result.Defaults.push_back(ParseLiteral());
                    if (Result.ParameterTypes.back().empty())
                    {
                        switch (Result.Defaults.back()->GetType())
                        {
                        case ValueType::Number:
                            Result.ParameterTypes.back() = "number";
                            break;
                        case ValueType::Byte:
                            Result.ParameterTypes.back() = "byte";
                            break;
                        case ValueType::Bool:
                            Result.ParameterTypes.back() = "bool";
                            break;
                        case ValueType::String:
                            Result.ParameterTypes.back() = "string";
                            break;
                        default:
                            break;
                        }
                    }
                }
                else
                {
                    if (SawDefault)
                        Fail(Parameter, "required parameter after default");
                    Result.Defaults.push_back(std::nullopt);
                }
            } while (Match(TokenKind::Comma));
        Expect(TokenKind::RightParen, "expected ')'");
    }

    NodePtr ParseBlock()
    {
        auto At = Expect(TokenKind::LeftBrace, "expected '{'");
        auto Result = Make(NodeKind::Block, At);
        while (!Check(TokenKind::RightBrace))
        {
            if (Check(TokenKind::End))
                Fail(Peek(), "unterminated block");
            if (Check(TokenKind::Def))
                Fail(Peek(), "function declarations are top-level only");
            if (Check(TokenKind::Export))
                Fail(Peek(), "export declarations are top-level only");
            Result->Children.push_back(ParseStatement());
        }
        Expect(TokenKind::RightBrace, "expected '}'");
        return Result;
    }

    NodePtr ParseStatement()
    {
        DepthGuard Guard(Depth, Peek());
        if (Check(TokenKind::LeftBrace))
            return ParseBlock();
        if (Match(TokenKind::QuickHash) || Match(TokenKind::QuickDollar) || Match(TokenKind::QuickAmpersand) ||
            Match(TokenKind::QuickRightAngle))
            return ParseQuickLine(Previous());
        if (Match(TokenKind::Var))
        {
            auto Result = Make(NodeKind::Var, Previous());
            Result->Name = Expect(TokenKind::Name, "expected variable name").Text;
            if (Match(TokenKind::Colon))
                Result->Type = TypeName();
            if (Match(TokenKind::Assign))
                Result->Children.push_back(ParseExpression());
            Expect(TokenKind::Semicolon, "expected ';'");
            return Result;
        }
        if (Match(TokenKind::Try))
        {
            auto Result = Make(NodeKind::Try, Previous());
            Result->Children.push_back(ParseBlock());
            if (Match(TokenKind::Catch))
            {
                Expect(TokenKind::LeftParen, "expected '('");
                Result->Name = Expect(TokenKind::Name, "expected catch variable").Text;
                if (Match(TokenKind::Colon) && TypeName() != "Error")
                    Fail(Previous(), "catch requires Error");
                Expect(TokenKind::RightParen, "expected ')'");
                Result->Children.push_back(ParseBlock());
            }
            if (Match(TokenKind::Finally))
            {
                Result->HasFinally = true;
                auto OuterLoopDepth = std::exchange(FinallyLoopDepth, ActiveLoops.size());
                auto OuterSelect = std::exchange(FinallySelectBoundary, ActiveSelect);
                auto WasFinally = std::exchange(InFinally, true);
                Result->Children.push_back(ParseBlock());
                InFinally = WasFinally;
                FinallyLoopDepth = OuterLoopDepth;
                FinallySelectBoundary = OuterSelect;
            }
            else if (Result->Name.empty())
                Fail(Peek(), "expected catch or finally after try block");
            return Result;
        }
        if (Match(TokenKind::Throw))
        {
            auto Result = Make(NodeKind::Throw, Previous());
            Result->Children.push_back(ParseExpression());
            Expect(TokenKind::Semicolon, "expected ';'");
            return Result;
        }
        if (Match(TokenKind::Return))
        {
            if (InFinally)
                Fail(Previous(), "return cannot leave finally");
            auto Result = Make(NodeKind::Return, Previous());
            if (!Check(TokenKind::Semicolon))
                Result->Children.push_back(ParseExpression());
            Expect(TokenKind::Semicolon, "expected ';'");
            return Result;
        }
        if (Match(TokenKind::If))
        {
            auto Result = Make(NodeKind::If, Previous());
            Expect(TokenKind::LeftParen, "expected '('");
            Result->Children.push_back(ParseExpression());
            Expect(TokenKind::RightParen, "expected ')'");
            Result->Children.push_back(ParseBlock());
            if (Match(TokenKind::Else))
                Result->Children.push_back(Check(TokenKind::If) ? ParseStatement() : ParseBlock());
            return Result;
        }
        std::string Label;
        if (Check(TokenKind::Name) && Tokens[Position + 1].Kind == TokenKind::Colon)
        {
            Label = Peek().Text;
            Position += 2;
            if (!Check(TokenKind::For) && !Check(TokenKind::While))
                Fail(Peek(), "label requires for or while");
            if (std::ranges::find(ActiveLoops, Label, &Node::Name) != ActiveLoops.end())
                Fail(Peek(), "duplicate active loop label: " + Label);
        }
        if (Match(TokenKind::For))
        {
            auto Scope = Make(NodeKind::Block, Previous());
            auto Loop = Make(NodeKind::For, Previous());
            Expect(TokenKind::LeftParen, "expected '('");
            if (Check(TokenKind::Var))
                Scope->Children.push_back(ParseStatement());
            else if (!Match(TokenKind::Semicolon))
            {
                auto Init = Make(NodeKind::Expression, Peek());
                Init->Children.push_back(ParseExpression());
                Scope->Children.push_back(std::move(Init));
                Expect(TokenKind::Semicolon, "expected ';'");
            }
            if (Check(TokenKind::Semicolon))
            {
                auto Always = Make(NodeKind::Literal, Peek());
                Always->Literal = Value::Bool(true);
                Loop->Children.push_back(std::move(Always));
            }
            else
                Loop->Children.push_back(ParseExpression());
            Expect(TokenKind::Semicolon, "expected ';'");
            auto Update = Make(NodeKind::Block, Peek());
            if (!Check(TokenKind::RightParen))
            {
                auto Expr = Make(NodeKind::Expression, Peek());
                Expr->Children.push_back(ParseExpression());
                Update->Children.push_back(std::move(Expr));
            }
            Expect(TokenKind::RightParen, "expected ')'");
            Loop->Children.push_back(std::move(Update));
            Loop->Name = Label;
            ActiveLoops.push_back(Loop.get());
            Loop->Children.push_back(ParseBlock());
            ActiveLoops.pop_back();
            Scope->Children.push_back(std::move(Loop));
            return Scope;
        }
        if (Match(TokenKind::Select))
            return ParseSelect(false);
        if (Match(TokenKind::Out))
        {
            auto Result = Make(NodeKind::Out, Previous());
            if (InFinally && ActiveSelect == FinallySelectBoundary)
                Fail(Result->At, "out cannot leave finally");
            if (!ActiveSelect)
                Fail(Result->At, "out outside select");
            Result->Target = ActiveSelect;
            if (!Check(TokenKind::Semicolon))
                Result->Children.push_back(ParseExpression());
            if (ActiveSelect->Kind == NodeKind::SelectValue && Result->Children.empty())
                Fail(Result->At, "expression select requires out with a value");
            if (ActiveSelect->Kind == NodeKind::Select && !Result->Children.empty())
                Fail(Result->At, "statement select requires bare out");
            Expect(TokenKind::Semicolon, "expected ';'");
            return Result;
        }
        if (Match(TokenKind::While))
        {
            auto Result = Make(NodeKind::While, Previous());
            Expect(TokenKind::LeftParen, "expected '('");
            Result->Children.push_back(ParseExpression());
            Expect(TokenKind::RightParen, "expected ')'");
            Result->Name = Label;
            ActiveLoops.push_back(Result.get());
            Result->Children.push_back(ParseBlock());
            ActiveLoops.pop_back();
            return Result;
        }
        if (Match(TokenKind::Break) || Match(TokenKind::Continue))
        {
            auto At = Previous();
            auto Result = Make(At.Kind == TokenKind::Break ? NodeKind::Break : NodeKind::Continue, At);
            if (Match(TokenKind::Name))
            {
                auto Loop = std::ranges::find(ActiveLoops, Previous().Text, &Node::Name);
                if (Loop == ActiveLoops.end())
                    Fail(Previous(), "unknown loop label: " + Previous().Text);
                if (InFinally && static_cast<size_t>(Loop - ActiveLoops.begin()) < FinallyLoopDepth)
                    Fail(Previous(), "loop target outside finally");
                Result->Target = *Loop;
            }
            else
            {
                if (InFinally && ActiveLoops.size() == FinallyLoopDepth)
                    Fail(At, At.Text + " cannot leave finally");
                if (ActiveLoops.empty())
                    Fail(At, At.Text + " outside loop");
                Result->Target = ActiveLoops.back();
            }
            Expect(TokenKind::Semicolon, "expected ';'");
            return Result;
        }
        auto Result = Make(NodeKind::Expression, Peek());
        Result->Children.push_back(ParseExpression());
        Expect(TokenKind::Semicolon, "expected ';'");
        return Result;
    }

    NodePtr ParseSelect(bool ValueForm)
    {
        auto Result = Make(ValueForm ? NodeKind::SelectValue : NodeKind::Select, Previous());
        Expect(TokenKind::LeftParen, "expected '('");
        Result->Children.push_back(ParseExpression());
        Expect(TokenKind::RightParen, "expected ')'");
        Expect(TokenKind::LeftBrace, "expected '{'");
        auto Outer = std::exchange(ActiveSelect, Result.get());
        while (!Match(TokenKind::RightBrace))
        {
            auto Arm = Make(NodeKind::Case, Peek());
            // Store stacked labels together, followed by their shared block.
            do
            {
                auto Label = Make(NodeKind::Case, Peek());
                if (Match(TokenKind::Case))
                    Label->Children.push_back(ParseExpression());
                else
                {
                    Expect(TokenKind::Default, "expected case or default");
                    if (Result->Exhaustive)
                        Fail(Label->At, "duplicate default");
                    Result->Exhaustive = true;
                }
                Expect(TokenKind::Colon, "expected ':'");
                Arm->Children.push_back(std::move(Label));
            } while (Check(TokenKind::Case) || Check(TokenKind::Default));
            auto Body = Make(NodeKind::Block, Arm->At);
            while (!Check(TokenKind::Case) && !Check(TokenKind::Default) && !Check(TokenKind::RightBrace))
                Body->Children.push_back(ParseStatement());
            if (ValueForm && Body->Children.size() == 1 && Body->Children.front()->Kind == NodeKind::Expression)
            {
                auto& Statement = *Body->Children.front();
                Statement.Kind = NodeKind::Out;
                Statement.Target = Result.get();
            }
            Arm->Children.push_back(std::move(Body));
            Result->Children.push_back(std::move(Arm));
        }
        ActiveSelect = Outer;
        return Result;
    }

    NodePtr ParseQuickLine(const Token& At)
    {
        const char* Function = nullptr;
        switch (At.Kind)
        {
        case TokenKind::QuickHash:
            Function = "__quick_operator_hash";
            break;
        case TokenKind::QuickDollar:
            Function = "__quick_operator_dollar";
            break;
        case TokenKind::QuickAmpersand:
            Function = "__quick_operator_ampersand";
            break;
        case TokenKind::QuickRightAngle:
            Function = "__quick_operator_right_angle_bucket";
            break;
        default:
            Fail(At, "internal invalid quick operator");
        }
        auto Statement = Make(NodeKind::QuickLine, At);
        auto Call = Make(NodeKind::Call, At);
        auto Target = Make(NodeKind::Name, At);
        Target->Name = Function;
        auto Argument = Make(NodeKind::Literal, At);
        Argument->Literal = Value::String(At.Text);
        Call->Children.push_back(std::move(Target));
        Call->Children.push_back(std::move(Argument));
        Statement->Children.push_back(std::move(Call));
        return Statement;
    }

    NodePtr ParseExpression()
    {
        DepthGuard Guard(Depth, Peek());
        return ParseAssignment();
    }

    NodePtr ParseAssignment()
    {
        DepthGuard Guard(Depth, Peek());
        auto Left = ParseInfix(1);
        auto At = Peek();
        TokenKind Operation = TokenKind::Assign;
        if (RightShift(TokenKind::GreaterEqual))
        {
            Position += 2;
            Operation = TokenKind::ShiftRight;
        }
        else if (Match(TokenKind::Compound))
        {
            Operation = At.CompoundOperator;
        }
        else if (!Match(TokenKind::Assign))
            return Left;
        if (Left->Kind != NodeKind::Name && Left->Kind != NodeKind::Member)
            Fail(At, "invalid assignment target");
        auto Result = Make(NodeKind::Assign, At);
        Result->Operator = Operation;
        Result->Children.push_back(std::move(Left));
        Result->Children.push_back(ParseAssignment());
        return Result;
    }

    // Keep right angles separate for generic type lists. Only adjacent tokens form a shift.
    bool RightShift(TokenKind Second) const
    {
        return Check(TokenKind::Greater) && Tokens[Position + 1].Kind == Second &&
               Tokens[Position + 1].Offset == Peek().Offset + 1;
    }

    static int Precedence(TokenKind Kind)
    {
        switch (Kind)
        {
        case TokenKind::Or:
            return 1;
        case TokenKind::And:
            return 2;
        case TokenKind::BitOr:
            return 3;
        case TokenKind::BitXor:
            return 4;
        case TokenKind::BitAnd:
            return 5;
        case TokenKind::Equal:
        case TokenKind::NotEqual:
            return 6;
        case TokenKind::Less:
        case TokenKind::LessEqual:
        case TokenKind::Greater:
        case TokenKind::GreaterEqual:
            return 7;
        case TokenKind::Is:
        case TokenKind::As:
            return 8;
        case TokenKind::ShiftLeft:
        case TokenKind::ShiftRight:
            return 9;
        case TokenKind::Plus:
        case TokenKind::Minus:
            return 10;
        case TokenKind::Star:
        case TokenKind::Slash:
        case TokenKind::Mod:
            return 11;
        default:
            return 0;
        }
    }

    NodePtr ParseInfix(int Minimum)
    {
        auto Left = ParseUnary();
        while (!RightShift(TokenKind::GreaterEqual))
        {
            auto At = Peek();
            const bool Shift = RightShift(TokenKind::Greater);
            if (Shift)
                At.Kind = TokenKind::ShiftRight;
            int Level = Precedence(At.Kind);
            if (Level < Minimum)
                break;
            Position += Shift ? 2 : 1;
            if (At.Kind == TokenKind::As || At.Kind == TokenKind::Is)
            {
                auto Cast = Make(NodeKind::Cast, At);
                Cast->Type = TypeName(true);
                Cast->Children.push_back(std::move(Left));
                Left = ParsePostfix(std::move(Cast));
            }
            else
            {
                auto Result = Make(NodeKind::Binary, At);
                Result->Operator = At.Kind;
                Result->Children.push_back(std::move(Left));
                Result->Children.push_back(ParseInfix(Level + 1));
                Left = std::move(Result);
            }
        }
        return Left;
    }

    NodePtr ParseUnary()
    {
        if (!Match(TokenKind::Minus) && !Match(TokenKind::BitNot) && !Match(TokenKind::Not))
            return ParsePostfix(ParsePrimary());
        DepthGuard Guard(Depth, Previous());
        auto Result = Make(NodeKind::Unary, Previous());
        Result->Operator = Previous().Kind;
        Result->Children.push_back(ParseUnary());
        return Result;
    }

    NodePtr ParsePostfix(NodePtr Left)
    {
        while (true)
        {
            if ((Left->Kind == NodeKind::Name || Left->Kind == NodeKind::Member) && Check(TokenKind::Less) &&
                GenericContinuation())
            {
                ++Position;
                Left->TypeArguments = Arguments();
            }
            if (Match(TokenKind::LeftParen))
            {
                auto Result = Make(NodeKind::Call, Previous());
                Result->Children.push_back(std::move(Left));
                if (!Check(TokenKind::RightParen))
                    do
                    {
                        bool Ref = Match(TokenKind::ByRef);
                        auto Argument = ParseExpression();
                        if (Ref && Argument->Kind != NodeKind::Name)
                            Fail(Argument->At, "byref requires a local variable");
                        Argument->ByRef = Ref;
                        Result->Children.push_back(std::move(Argument));
                    } while (Match(TokenKind::Comma));
                Expect(TokenKind::RightParen, "expected ')'");
                Left = std::move(Result);
            }
            else if (Match(TokenKind::Dot))
            {
                auto Result = Make(NodeKind::Member, Previous());
                auto Name = Expect(TokenKind::Name, "expected member name");
                auto Key = Make(NodeKind::Literal, Name);
                Key->Literal = Value::String(Name.Text);
                Result->Children.push_back(std::move(Left));
                Result->Children.push_back(std::move(Key));
                Left = std::move(Result);
            }
            else if (Match(TokenKind::LeftBracket))
            {
                auto Result = Make(NodeKind::Member, Previous());
                Result->Children.push_back(std::move(Left));
                Result->Children.push_back(ParseExpression());
                Expect(TokenKind::RightBracket, "expected ']'");
                Left = std::move(Result);
            }
            else
            {
                return Left;
            }
        }
    }

    NodePtr ParsePrimary()
    {
        Token At = Peek();
        if (Match(TokenKind::Null) || Match(TokenKind::True) || Match(TokenKind::False) || Match(TokenKind::Number) ||
            Match(TokenKind::String))
        {
            --Position;
            auto Result = Make(NodeKind::Literal, At);
            Result->Literal = ParseLiteral();
            return Result;
        }
        if (Match(TokenKind::LeftBracket) || Match(TokenKind::LeftBrace))
        {
            const bool Object = At.Kind == TokenKind::LeftBrace;
            const auto Close = Object ? TokenKind::RightBrace : TokenKind::RightBracket;
            auto Result = Make(Object ? NodeKind::Object : NodeKind::ArrayLiteral, At);
            std::unordered_set<std::string> Seen;
            while (!Check(Close))
            {
                if (Object)
                {
                    if (!Match(TokenKind::Name) && !Match(TokenKind::String))
                        Fail(Peek(), "expected object key");
                    auto Key = Previous();
                    if (!Seen.insert(Key.Text).second)
                        Fail(Key, "duplicate object key: " + Key.Text);
                    Result->Keys.push_back(Key.Text);
                    Expect(TokenKind::Colon, "expected ':' after object key");
                }
                Result->Children.push_back(ParseExpression());
                if (!Match(TokenKind::Comma))
                    break;
            }
            Expect(Close, Object ? "expected '}'" : "expected ']'");
            return Result;
        }
        if (Match(TokenKind::Select))
            return ParseSelect(true);
        if (Match(TokenKind::At))
        {
            DepthGuard Guard(Depth, At);
            auto Result = Make(NodeKind::AnonymousFunction, At);
            std::vector<std::string> Captures;
            if (Match(TokenKind::LeftBracket))
            {
                std::unordered_set<std::string> Seen;
                while (!Check(TokenKind::RightBracket))
                {
                    if (Match(TokenKind::ByRef))
                        Fail(Previous(), "byref capture is not supported");
                    auto Name = Match(TokenKind::This) ? Previous() : Expect(TokenKind::Name, "expected capture name");
                    if (!Seen.insert(Name.Text).second)
                        Fail(Name, "duplicate capture: " + Name.Text);
                    Captures.push_back(Name.Text);
                    if (Name.Kind != TokenKind::This && Match(TokenKind::Assign))
                    {
                        Result->Children.push_back(ParseExpression());
                    }
                    else
                    {
                        auto Source = Make(NodeKind::Name, Name);
                        Source->Name = Name.Text;
                        Source->BareCapture = true;
                        Result->Children.push_back(std::move(Source));
                    }
                    if (!Match(TokenKind::Comma))
                        break;
                }
                Expect(TokenKind::RightBracket, "expected ']'");
            }
            auto SavedFinally = std::exchange(InFinally, false);
            auto SavedLoops = std::exchange(ActiveLoops, {});
            auto Outer = std::exchange(ActiveSelect, nullptr);
            Result->Function = std::make_unique<FunctionAst>(ParseFunction(At, ""));
            for (const auto& P : Result->Function->Parameters)
                if (std::ranges::find(Captures, P) != Captures.end())
                    Fail(At, "capture collides with parameter: " + P);
            Result->Function->Captures = std::move(Captures);
            InFinally = SavedFinally;
            ActiveLoops = std::move(SavedLoops);
            ActiveSelect = Outer;
            return Result;
        }
        if (Match(TokenKind::Name) || Match(TokenKind::This) || Match(TokenKind::Super))
        {
            auto Result = Make(NodeKind::Name, At);
            Result->Name = At.Text;
            if (!TypeScopes.empty())
                Result->Type = LexicalType(At.Text);
            return Result;
        }
        if (Match(TokenKind::Byte))
        {
            Expect(TokenKind::LeftParen, "expected '(' after byte");
            auto Result = Make(NodeKind::Byte, At);
            Result->Children.push_back(ParseExpression());
            Expect(TokenKind::RightParen, "byte() takes exactly one argument");
            return Result;
        }
        if (Match(TokenKind::Object))
        {
            Expect(TokenKind::LeftParen, "expected '(' after object");
            Expect(TokenKind::RightParen, "object() takes no arguments");
            return Make(NodeKind::Object, At);
        }
        if (Match(TokenKind::LeftParen))
        {
            auto Result = ParseExpression();
            Expect(TokenKind::RightParen, "expected ')'");
            return Result;
        }
        Fail(At, "expected expression");
    }

    std::vector<Token> Tokens, QualifiedTypeReferences;
    std::size_t Position = 0;
    std::size_t Depth = 0;
    std::vector<const Node*> ActiveLoops;
    bool InFinally = false;
    size_t FinallyLoopDepth = 0;
    const Node* FinallySelectBoundary = nullptr;
    const Node* ActiveSelect = nullptr;
};

// 泛型方法的按需特化实例描述符：特化产物作为私有函数常量存放，反射/导入/虚派发仍保留原始声明身份。
struct MethodInstance
{
    unsigned Target;
    TypeId Application;
    unsigned Depth;
};

// 模块级代码生成共享上下文：维护常量池去重表、FFI 签名表以及待延迟编译的泛型特化队列。
struct EmissionContext
{
    std::map<unsigned, FunctionAst*> Templates;
    std::map<std::pair<unsigned, TypeId>, unsigned> Specialized;
    std::vector<std::pair<unsigned, MethodInstance>> Pending;
    std::unordered_map<unsigned, std::string> Foreign;
    std::unordered_map<std::string, std::uint32_t> Strings;
    std::unordered_map<std::uint64_t, std::uint32_t> Numbers;
    std::unordered_map<std::uint8_t, std::uint32_t> Bytes;
};

// 寄存器式字节码生成器：管理单个函数的局部变量作用域、临时寄存器分配、异常处理器区间及调试位置信息。
class Emitter
{
public:
    Emitter(Module& Program, EmissionContext& Emission, const Token& At, const MethodInstance* Instance = nullptr)
        : Program(Program), Emission(Emission), Instance(Instance), At(At), CurrentAt(&this->At)
    {
        Scopes.emplace_back();
        ScopeSymbols.emplace_back();
    }

    // 编译单个函数（或泛型方法特化实例）为 FunctionPrototype，并在入口处插入泛型/回调契约校验。
    static void CompileFunction(Module& Program, EmissionContext& Emission, const FunctionAst& Function,
                                FunctionPrototype& Prototype, const MethodInstance* Instance = nullptr,
                                bool MethodBody = false)
    {
        Emitter Output(Program, Emission, Function.At, Instance);
        if (Instance && Prototype.DeclaredType)
        {
            Prototype.DeclaredType = Output.Bind(*Prototype.DeclaredType);
            if (MethodBody && !Function.Static)
            {
                auto Type = Program.Types[*Prototype.DeclaredType];
                Type.Children.front() = Instance->Application;
                Prototype.DeclaredType = Program.InternType(std::move(Type));
            }
            if (Prototype.DeclaredRest)
                Prototype.DeclaredRest = Output.Bind(*Prototype.DeclaredRest);
        }
        Output.AddParameters(Function);
        // 调用 ABI 仅校验擦除后的参数类型名，因此在函数入口处为泛型应用/回调签名/类型参数补发一次 CheckType。
        if (Prototype.DeclaredType)
        {
            const auto Params = Program.Types.at(*Prototype.DeclaredType).Children;
            for (unsigned I = 0; I < Function.Parameters.size(); ++I)
            {
                auto Kind = Program.Types.at(Params[I]).Kind;
                if (Kind == TypeKind::Apply || Kind == TypeKind::FunctionSignature || Kind == TypeKind::TypeParam)
                    Output.ABx(Op::CheckType, static_cast<unsigned>(Function.Captures.size()) + I, Params[I]);
            }
        }
        Output.EmitFunctionBody(Function);
        SetSignature(Function, Prototype);
        if (Instance && Prototype.DeclaredType)
        {
            const auto& Parts = Program.Types[*Prototype.DeclaredType].Children;
            for (unsigned I = 0; I < Prototype.ParameterCount; ++I)
                Prototype.ParameterTypes[I] = EraseType(Program.TypeName(Parts[I]), {});
            Prototype.ReturnType = EraseType(Program.TypeName(Parts.back()), {});
            if (Prototype.DeclaredRest)
                Prototype.RestType = EraseType(Program.TypeName(*Prototype.DeclaredRest), {});
        }
        Prototype.DebugName = Function.Name.empty() ? "<anonymous>" : Function.Name;
        if (Instance)
            Prototype.DebugName += " [" + Program.TypeName(Instance->Application) + "]";
        Output.FinishFrame(Prototype);
    }

    static void SetSignature(const FunctionAst& Function, FunctionPrototype& Prototype)
    {
        Prototype.ParameterCount = static_cast<std::uint32_t>(Function.Parameters.size());
        Prototype.CaptureCount = static_cast<unsigned>(Function.Captures.size());
        Prototype.Defaults = Function.Defaults;
        Prototype.ParameterTypes = Function.ParameterTypes;
        for (std::size_t I = 0; I < Function.AbiParameters.size(); ++I)
            Prototype.ParameterTypes[I] = "ffi " + Function.AbiParameters[I];
        for (std::size_t I = 0; I < Function.Parameters.size(); ++I)
            if (Function.ReferenceParameters.contains(Function.Parameters[I]))
                Prototype.ParameterTypes[I] = "byref " + Prototype.ParameterTypes[I];
        Prototype.ReturnType = Function.ReturnType;
        Prototype.RestType = Function.RestType;
    }

    void AddParameters(const FunctionAst& Function)
    {
        if (Function.Parameters.size() + Function.Captures.size() > 65'536)
            Fail(Function.At, "too many parameters");
        ParameterCount = static_cast<unsigned>(Function.Parameters.size() + Function.Captures.size());
        for (const auto& Name : Function.Captures)
        {
            Scopes.back()[Name] = LocalCount;
            LocalVariables.push_back({Name, LocalCount++, 0, SIZE_MAX});
        }
        for (const auto& Name : Function.Parameters)
        {
            auto Slot = LocalCount++;
            if (Function.ReferenceParameters.contains(Name))
            {
                RefSlots.insert(Slot);
                const auto& Type = Function.ParameterTypes[Slot - Function.Captures.size()];
                if (Type != "dynamic")
                    RefContracts.emplace(Slot, Program.AddType(Type));
            }
            Scopes.back()[Name] = Slot;
            ScopeSymbols.back().push_back(LocalVariables.size());
            LocalVariables.push_back({Name, Slot, 0, std::numeric_limits<std::size_t>::max()});
        }
    }

    void EmitFunctionBody(const FunctionAst& Function)
    {
        if (Function.Body)
            PlanLocals(*Function.Body, false);
        FreeReg = MaxRegisters = LocalCount;
#ifdef FEATHER_ENABLE_FFI
        if (!Function.ForeignSignature.empty())
        {
            auto Base = Reserve(Function.Parameters.size() + 1);
            for (unsigned I = 0; I < Function.Parameters.size(); ++I)
                ABC(Op::Move, Base + 1 + I, I);
            ABC(Op::CallForeign, Base, StringConstant(Function.ForeignSignature),
                static_cast<unsigned>(Function.Parameters.size()));
            ABC(Op::Move, Base, Base);
            ABC(Op::Return, Base);
            return;
        }
#endif
        for (unsigned I = 0; I < Function.ParameterTypes.size(); ++I)
        {
            const auto& Type = Function.ParameterTypes[I];
            auto Slot = static_cast<unsigned>(Function.Captures.size()) + I;
            if (Type.starts_with("callback(") && !RefSlots.contains(Slot))
                ABx(Op::MakeCallback, Slot, StringConstant(Type));
        }
        for (const auto& Statement : Function.Body->Children)
            EmitStatement(*Statement, false);
        if (Function.Body->Children.empty() || Function.Body->Children.back()->Kind != NodeKind::Return)
        {
            BreakableGuard Synthetic(CurrentBreakable, false);
            EmitReturn(nullptr);
        }
    }

    void EmitReturn(const Node* Expression)
    {
        if (!Expression)
        {
            ABC(Op::ReturnNull, 0);
            return;
        }
        auto Mark = FreeReg;
        // A pending handler needs this frame. Keep the Return for calls the VM cannot reuse.
        const bool CanTailCall =
            Expression->Kind == NodeKind::Call || (Expression->Kind == NodeKind::VirtualCall && Expression->FixedOwner);
        if (!TryDepth && CanTailCall && Expression->CallbackType.empty() && !Expression->ReadContract)
        {
            auto Result = Reserve();
            EmitCall(*Expression, Result, false, true);
            ABC(Op::Return, Result);
        }
        else
        {
            ABC(Op::Return, Operand(*Expression));
        }
        Release(Mark);
    }

    // 生成模块顶层初始化函数：依次发布 def 函数、绑定导入模块并执行顶层语句。
    void EmitInitializer(const ProgramAst& Ast)
    {
        for (const auto& S : Ast.Statements)
            PlanLocals(*S, true);
        FreeReg = MaxRegisters = LocalCount;
        auto Define = [&](const Token& At, const std::string& Name, Op Load, unsigned Id)
        {
            SourceGuard Source(CurrentAt, At);
            BreakableGuard Synthetic(CurrentBreakable, false);
            auto Temp = Reserve();
            Program.DeclareBinding(Name, BindingKind::Type, Program.AddType(Name));
            ABx(Load, Temp, Id);
            ABx(Op::SetGlobal, Temp, StringConstant(Name));
            Release(Temp);
        };
        for (const auto& F : Ast.Functions)
        {
            SourceGuard Source(CurrentAt, F.At);
            BreakableGuard Synthetic(CurrentBreakable, false);
            ABx(Op::PublishDef, 0, StringConstant(F.Name));
        }
        std::vector<unsigned> NestedEnums;
        for (unsigned I = 0; I < Ast.Enums.size(); ++I)
        {
            const auto& [At, E] = Ast.Enums[I];
            if (!E.ImportAlias.empty())
                continue;
            if (E.Name.find('.') == E.Name.npos)
                Define(At, E.Name, Op::EnumValue, I);
            else
                NestedEnums.push_back(I);
        }
        for (unsigned I = 0; I < Ast.Classes.size(); ++I)
        {
            const auto& C = Ast.Classes[I];
            if (C.Alias.empty())
                Define(C.At, C.At.Text, Op::ClassValue, I);
        }
        for (auto I : NestedEnums)
        {
            const auto& [At, E] = Ast.Enums[I];
            Define(At, E.Name, Op::EnumValue, I);
        }
        for (const auto& S : Ast.Statements)
            EmitStatement(*S, true);
        BreakableGuard Synthetic(CurrentBreakable, false);
        EmitReturn(nullptr);
    }

    void FinishFrame(FunctionPrototype& F)
    {
        F.LocalCount = LocalCount;
        F.MaxRegisters = MaxRegisters;
        F.Code = std::move(Code).Finish();
        F.Locations = std::move(Locations);
        for (auto& V : LocalVariables)
            if (V.EndPc == SIZE_MAX)
                V.EndPc = F.Code.size();
        F.LocalVariables = std::move(LocalVariables);
        std::sort(Handlers.begin(), Handlers.end(), [](const auto& A, const auto& B)
                  { return A.Start < B.Start || (A.Start == B.Start && A.End > B.End); });
        F.Handlers = std::move(Handlers);
        if (!CountedLoops.empty() || !ConditionalJumps.empty())
            CompactCode(F);
    }

private:
    void CompactCode(FunctionPrototype& F)
    {
        // Each comparison initially skips a full-width jump. Collapse short edges
        // after all labels are bound and remap every consumer of instruction PCs.
        std::vector<bool> Removed(F.Code.size());
        for (const auto& Latch : CountedLoops)
        {
            auto& Add = F.Code[Latch.Backedge - 1];
            const auto Delta = int(Latch.Body) - int(Latch.Backedge);
            if (Add.Code != Op::AddConst || Add.A != Latch.Counter || Add.BC.B != Latch.Counter ||
                Program.Constants[Add.BC.C].Numeric != 1 || !std::in_range<std::int16_t>(Delta))
                continue;
            Add = {Op::IncrementBranchLessConst, 0, Add.A, {{Latch.Limit, static_cast<std::uint16_t>(Delta)}}};
            Removed[Latch.Backedge] = true;
        }
        for (auto Pc : ConditionalJumps)
        {
            auto Delta = F.Code[Pc].sBx + 1;
            if (std::in_range<std::int16_t>(Delta))
            {
                Removed[Pc] = true;
                F.Code[Pc - 1].Flags ^= Instruction::Invert;
                F.Code[Pc - 1].BC.C = static_cast<std::uint16_t>(Delta);
            }
        }
        Bytecode::RemoveInstructions(F, Removed);
    }

    struct LoopContext
    {
        size_t CleanupDepth;
        std::vector<std::size_t> ContinueJumps;
        std::vector<std::size_t> BreakJumps;
    };

    struct SourceGuard
    {
        SourceGuard(const Token*& Current, const Token& At) : Current(Current), Previous(Current)
        {
            Current = &At;
        }

        ~SourceGuard()
        {
            Current = Previous;
        }

        const Token*& Current;
        const Token* Previous;
    };

    struct BreakableGuard
    {
        BreakableGuard(bool& Current, bool Value) : Current(Current), Previous(Current)
        {
            Current = Value;
        }

        ~BreakableGuard()
        {
            Current = Previous;
        }

        bool& Current;
        bool Previous;
    };

    void RecordLocation()
    {
        Locations.push_back({Code.Offset(), {CurrentAt->Offset, CurrentAt->Line, CurrentAt->Column}, CurrentBreakable});
    }

    template <class Map, class Key, class Add>
    std::uint32_t Intern(Map& Table, const Key& Input, const Token& Location, Add Append)
    {
        auto [Slot, Inserted] = Table.try_emplace(Input);
        if (Inserted)
        {
            if (Program.Constants.size() >= 65'536)
                Fail(Location, "too many constants");
            Slot->second = Append();
        }
        return Slot->second;
    }

    std::uint32_t ConstantFor(const Value& Input, const Token& At)
    {
        if (Input.GetType() == ValueType::Number)
            return Intern(Emission.Numbers, std::bit_cast<std::uint64_t>(Input.AsNumber()), At,
                          [&] { return Program.AddNumber(Input.AsNumber()); });
        if (Input.GetType() == ValueType::Byte)
            return Intern(Emission.Bytes, Input.AsByte(), At, [&] { return Program.AddByte(Input.AsByte()); });
        if (Input.GetType() == ValueType::String)
            return StringConstant(Input.AsString());
        Fail(At, "internal nonconstant literal");
    }

    std::uint32_t StringConstant(const std::string& Input)
    {
        return Intern(Emission.Strings, Input, *CurrentAt, [&] { return Program.AddString(Input); });
    }

    std::optional<std::uint32_t> FindLocal(const std::string& Name) const
    {
        for (auto Scope = Scopes.rbegin(); Scope != Scopes.rend(); ++Scope)
        {
            auto Found = Scope->find(Name);
            if (Found != Scope->end())
                return Found->second;
        }
        return std::nullopt;
    }

    void PlanLocals(const Node& S, bool TopLevel)
    {
        DepthGuard Guard(Depth, S.At);
        if (S.Kind == NodeKind::Try || (S.Kind == NodeKind::Var && !TopLevel))
        {
            if (LocalCount == 65536)
                Fail(S.At, "too many local slots");
            Slots.emplace(&S, LocalCount++);
            if (S.HasFinally)
            {
                if (LocalCount > 65534)
                    Fail(S.At, "too many local slots");
                LocalCount += 2; // Saved transfer value and continuation number.
            }
        }
        if (S.ByRef)
            AddressTaken.insert(S.Name);
        for (const auto& Child : S.Children)
            PlanLocals(*Child, false);
    }

    unsigned Reserve(std::size_t Count = 1)
    {
        if (Count > 65536 - FreeReg)
            Fail(*CurrentAt, "register limit exceeded");
        auto Start = FreeReg;
        FreeReg += static_cast<unsigned>(Count);
        MaxRegisters = std::max(MaxRegisters, FreeReg);
        return Start;
    }

    void Release(unsigned Mark)
    {
        FreeReg = Mark;
    }

    TypeId Bind(TypeId Id)
    {
        if (!Instance || Program.IsClosedType(Id))
            return Id;
        if (auto It = BoundTypes.find(Id); It != BoundTypes.end())
            return It->second;
        auto Type = Program.Types[Id];
        TypeId Bound;
        if (Type.Kind == TypeKind::TypeParam)
        {
            const auto& App = Program.Types[Instance->Application];
            if (Program.Types[App.Children.front()].Name != Type.Name)
                return Id;
            Bound = App.Children.at(1u + Type.Parameter);
        }
        else
        {
            for (auto& Child : Type.Children)
                Child = Bind(Child);
            Bound = Program.InternType(std::move(Type));
        }
        return BoundTypes.emplace(Id, Bound).first->second;
    }

    unsigned DirectMethod(unsigned Target, std::optional<TypeId> Receiver)
    {
        if (!Receiver)
            return Target;
        auto Application = Bind(*Receiver);
        if (!Program.IsClosedType(Application))
            return Target;
        auto Key = std::pair{Target, Application};
        auto It = Emission.Specialized.find(Key);
        if (It != Emission.Specialized.end())
            return It->second;
        // Bound both recursive expansion and the total code growth in one module.
        unsigned Depth = Instance ? Instance->Depth + 1 : 1;
        if (Depth > 8 || Emission.Pending.size() >= 1024 || Program.Constants.size() >= 65000)
            return Target;
        unsigned Nodes = 0;
        auto WithinBudget = [&](auto&& Self, TypeId Type, unsigned Level) -> bool
        {
            if (++Nodes > 64 || Level > 12)
                return false;
            for (auto Child : Program.Types[Type].Children)
                if (!Self(Self, Child, Level + 1))
                    return false;
            return true;
        };
        if (!WithinBudget(WithinBudget, Application, 1))
            return Target;
        auto Id = Program.AddFunction(std::make_shared<FunctionPrototype>());
        Emission.Specialized.emplace(Key, Id);
        Emission.Pending.push_back({Id, {Target, Application, Depth}});
        return Id;
    }

    void ABC(Op O, unsigned A, unsigned B = 0, unsigned C = 0, unsigned Flags = 0)
    {
        RecordLocation();
        Code.ABC(O, A, B, O == Op::LocalRef ? Bind(static_cast<TypeId>(C)) : C, Flags);
    }

    void ABx(Op O, unsigned A, unsigned B)
    {
        if (Instance && Bytecode::Describe(O).B == Bytecode::Role::Type)
            B = Bind(static_cast<TypeId>(B));
        RecordLocation();
        Code.ABx(O, A, B);
    }

    std::size_t Jump(Op O = Op::Jump, unsigned A = 0)
    {
        RecordLocation();
        return Code.AsBx(O, A);
    }

    std::optional<unsigned> PlainLocal(const Node& N) const
    {
        if (N.Kind != NodeKind::Name || !N.CallbackType.empty() || N.ReadContract)
            return {};
        auto Slot = FindLocal(N.Name);
        return Slot && !RefSlots.contains(*Slot) ? Slot : std::nullopt;
    }

    unsigned Operand(const Node& N, bool Borrow = true, std::optional<unsigned> Destination = {})
    {
        if (Borrow && N.At.Line == CurrentAt->Line)
            if (auto L = PlainLocal(N); L && !AddressTaken.contains(N.Name))
                return *L;
        // Only a private temporary can hold a partial result across a mutation or throw.
        auto Temp = Destination && *Destination >= LocalCount ? *Destination : Reserve();
        EmitExpr(N, Temp);
        return Temp;
    }

    void EmitBlock(const Node& Block, bool NewScope)
    {
        DepthGuard Guard(Depth, Block.At);
        if (NewScope)
        {
            Scopes.emplace_back();
            ScopeSymbols.emplace_back();
        }
        for (const auto& Statement : Block.Children)
            EmitStatement(*Statement, false);
        if (NewScope)
        {
            for (auto Index : ScopeSymbols.back())
                LocalVariables[Index].EndPc = Code.Offset();
            ScopeSymbols.pop_back();
            Scopes.pop_back();
        }
    }

    struct CleanupContext
    {
        unsigned Value, Reason;
        std::vector<const Node*> Transfers;
        std::vector<size_t> Entries;
    };

    std::vector<CleanupContext*> Cleanups;

    size_t TargetDepth(const Node& S) const
    {
        if (S.Kind == NodeKind::Return)
            return 0;
        if (S.Kind == NodeKind::Out)
            return Selects.at(S.Target).CleanupDepth;
        return Loops.at(S.Target).CleanupDepth;
    }

    // A transfer enters each crossed cleanup outside its protected PC range.
    // Locals survive exception handling inside the finally body.
    void Transfer(const Node& S, std::optional<unsigned> Saved = {})
    {
        if (Cleanups.size() > TargetDepth(S))
        {
            auto& Cleanup = *Cleanups.back();
            if (!S.Children.empty())
            {
                if (Saved)
                    ABC(Op::Move, Cleanup.Value, *Saved);
                else
                    EmitExpr(*S.Children[0], Cleanup.Value);
            }
            Cleanup.Transfers.push_back(&S);
            ABx(Op::LoadConst, Cleanup.Reason,
                ConstantFor(Value::Number(static_cast<double>(Cleanup.Transfers.size())), S.At));
            Cleanup.Entries.push_back(Jump());
        }
        else if (S.Kind == NodeKind::Return)
        {
            if (Saved && !S.Children.empty())
                ABC(Op::Return, *Saved);
            else
                EmitReturn(S.Children.empty() ? nullptr : S.Children[0].get());
        }
        else if (S.Kind == NodeKind::Out)
        {
            auto& Select = Selects.at(S.Target);
            if (!S.Children.empty())
            {
                if (Saved)
                    ABC(Op::Move, Select.Destination, *Saved);
                else
                    EmitExpr(*S.Children[0], Select.Destination);
            }
            Select.Exits.push_back(Jump());
        }
        else
        {
            auto& Loop = Loops.at(S.Target);
            auto& Jumps = S.Kind == NodeKind::Break ? Loop.BreakJumps : Loop.ContinueJumps;
            Jumps.push_back(Jump());
        }
    }

    // 生成 try/catch/finally 字节码，登记受保护指令区间并处理异常路径与正常路径的 finally 复制展开。
    void EmitTry(const Node& S)
    {
        auto Slot = Slots.at(&S);
        CleanupContext Cleanup{Slot + 1, Slot + 2};
        if (S.HasFinally)
            Cleanups.push_back(&Cleanup);
        auto Protect = [&](size_t Start, size_t End, size_t Handler)
        {
            if (Start < End)
                Handlers.push_back({static_cast<unsigned>(Start), static_cast<unsigned>(End),
                                    static_cast<unsigned>(Handler), static_cast<std::uint16_t>(Slot),
                                    static_cast<std::uint16_t>(FreeReg - LocalCount)});
        };

        auto Start = Code.Offset();
        ++TryDepth;
        EmitBlock(*S.Children[0], true);
        --TryDepth;
        auto End = Jump();
        if (!S.Name.empty())
        {
            auto Catch = Code.Offset();
            Protect(Start, End, Catch);
            Scopes.push_back({{S.Name, Slot}});
            ScopeSymbols.push_back({LocalVariables.size()});
            LocalVariables.push_back({S.Name, Slot, Catch, 0});
            if (S.HasFinally)
                ++TryDepth;
            EmitBlock(*S.Children[1], false);
            if (S.HasFinally)
                --TryDepth;
            for (auto I : ScopeSymbols.back())
                LocalVariables[I].EndPc = Code.Offset();
            ScopeSymbols.pop_back();
            Scopes.pop_back();
            Start = Catch;
            Code.PatchJump(End, Code.Offset());
            if (!S.HasFinally)
                return;
            End = Jump();
        }

        Cleanups.pop_back();
        Protect(Start, End, Code.Offset());
        // Reason -1 rethrows, 0 falls through, positive values resume transfers.
        ABx(Op::LoadConst, Cleanup.Reason, ConstantFor(Value::Number(-1), S.At));
        auto Exceptional = Jump();
        Code.PatchJump(End, Code.Offset());
        ABx(Op::LoadConst, Cleanup.Reason, ConstantFor(Value::Number(0), S.At));
        Code.PatchJump(Exceptional, Code.Offset());
        for (auto Pc : Cleanup.Entries)
            Code.PatchJump(Pc, Code.Offset());
        EmitBlock(*S.Children.back(), true);
        auto Normal = Jump(Op::JumpIfFalse, Cleanup.Reason);
        for (size_t I = 0; I < Cleanup.Transfers.size(); ++I)
        {
            auto Test = Reserve();
            ABx(Op::LoadConst, Test, ConstantFor(Value::Number(static_cast<double>(I + 1)), S.At));
            ABC(Op::Equal, Test, Test, Cleanup.Reason);
            auto Next = Jump(Op::JumpIfFalse, Test);
            Release(Test);
            Transfer(*Cleanup.Transfers[I], Cleanup.Value);
            Code.PatchJump(Next, Code.Offset());
        }
        ABC(Op::Throw, Slot);
        Code.PatchJump(Normal, Code.Offset());
    }

    void EmitStatement(const Node& S, bool TopLevel)
    {
        DepthGuard Guard(Depth, S.At);
        SourceGuard Source(CurrentAt, S.At);
        const auto Mark = FreeReg;
        switch (S.Kind)
        {
        case NodeKind::Var:
        {
            if (!TopLevel && Scopes.back().contains(S.Name))
                Fail(S.At, "duplicate local declaration");
            auto Dst = TopLevel ? Reserve() : Slots.at(&S);
            if (S.Children.empty())
                ABC(Op::LoadNull, Dst);
            else
                EmitExpr(*S.Children.front(), Dst);
            if (TopLevel)
                ABx(Program.Bindings.at(S.Name).Kind == BindingKind::Import ? Op::BindImport : Op::SetGlobal, Dst,
                    StringConstant(S.Name));
            else
            {
                Scopes.back()[S.Name] = Dst;
                ScopeSymbols.back().push_back(LocalVariables.size());
                LocalVariables.push_back({S.Name, Dst, Code.Offset(), SIZE_MAX});
            }
            break;
        }
        case NodeKind::Throw:
            ABC(Op::Throw, Operand(*S.Children[0]));
            Release(Mark);
            return;
        case NodeKind::Return:
        case NodeKind::Out:
        case NodeKind::Break:
        case NodeKind::Continue:
            Transfer(S);
            break;
        case NodeKind::Try:
            EmitTry(S);
            break;
        case NodeKind::Block:
            EmitBlock(S, true);
            break;
        case NodeKind::Select:
            EmitSelect(S, 0);
            break;
        case NodeKind::For:
        case NodeKind::While:
        {
            const bool IsFor = S.Kind == NodeKind::For;
            const auto& Condition = *S.Children[0];
            const auto& Block = *S.Children[IsFor ? 2 : 1];
            const auto& Tail = *S.Children[1]; // for update or while body
            // A counted loop needs a separate guard for zero trips and continue.
            const auto Counter = Condition.Kind == NodeKind::Binary && Condition.Operator == TokenKind::Less
                                     ? PlainLocal(*Condition.Children[0])
                                     : std::nullopt;
            const bool Counted = Counter && Condition.Children[1]->Kind == NodeKind::Literal &&
                                 Condition.Children[1]->Literal.GetType() == ValueType::Number &&
                                 IsUnitIncrement(Tail, *Counter);
            const auto Head = Code.Offset();
            const auto Entry = Counted ? EmitCondition(Condition, false) : Jumps{Jump()};
            const auto Body = Code.Offset();
            auto& Loop = Loops[&S];
            Loop.CleanupDepth = Cleanups.size();
            EmitBlock(Block, true);
            const auto Update = Code.Offset();
            if (IsFor)
                EmitBlock(Tail, true);
            const auto Test = Counted ? Head : Code.Offset();
            if (Counted)
            {
                auto Back = Jump();
                Code.PatchJump(Back, Head);
                CountedLoops.push_back(
                    {Body, Back, *Counter,
                     static_cast<std::uint16_t>(ConstantFor(Condition.Children[1]->Literal, Condition.At))});
                Patch(Entry, Code.Offset());
            }
            else
            {
                Patch(Entry, Test);
                Patch(EmitCondition(Condition, true), Body);
            }
            for (auto Pc : Loop.ContinueJumps)
                Code.PatchJump(Pc, IsFor ? Update : Test);
            for (auto Pc : Loop.BreakJumps)
                Code.PatchJump(Pc, Code.Offset());
            Loops.erase(&S);
            break;
        }
        case NodeKind::If:
        {
            const auto& Test = *S.Children[0];
            const auto& Block = *S.Children[1];
            if (S.Children.size() == 2 && Test.Kind == NodeKind::Binary && Test.Operator == TokenKind::Less &&
                Block.Children.size() == 1 && Block.Children[0]->Kind == NodeKind::Expression)
            {
                const auto& Assignment = *Block.Children[0]->Children[0];
                if (Assignment.Kind == NodeKind::Assign && Assignment.Operator == TokenKind::Assign)
                {
                    const auto Candidate = PlainLocal(*Test.Children[0]);
                    const auto Best = PlainLocal(*Test.Children[1]);
                    if (Candidate && Best && PlainLocal(*Assignment.Children[0]) == Best &&
                        PlainLocal(*Assignment.Children[1]) == Candidate)
                    {
                        SourceGuard At(CurrentAt, Test.At);
                        ABC(Op::MinAssign, *Best, *Candidate);
                        break;
                    }
                }
            }
            auto Exit = EmitCondition(*S.Children[0], false);
            EmitBlock(*S.Children[1], true);
            if (S.Children.size() == 3)
            {
                auto End = Jump();
                Patch(Exit, Code.Offset());
                EmitStatement(*S.Children[2], false);
                Code.PatchJump(End, Code.Offset());
            }
            else
                Patch(Exit, Code.Offset());
            break;
        }
        case NodeKind::QuickLine:
        case NodeKind::Expression:
        {
            const auto& E = *S.Children[0];
            if (E.Kind == NodeKind::Assign && E.Operator == TokenKind::Plus)
            {
                const auto Local = PlainLocal(*E.Children[0]);
                const auto& Rhs = *E.Children[1];
                if (Local && !E.Children[0]->ReadContract && Rhs.Kind == NodeKind::Literal &&
                    Rhs.CallbackType.empty() && !Rhs.ReadContract && Rhs.Literal.GetType() == ValueType::Number)
                {
                    SourceGuard At(CurrentAt, E.At);
                    ABC(Op::AddConst, *Local, *Local, ConstantFor(Rhs.Literal, Rhs.At));
                    break;
                }
            }
            if (E.Kind == NodeKind::Assign && E.Operator == TokenKind::Assign && E.Children[0]->Kind == NodeKind::Name)
            {
                const auto& Target = *E.Children[0];
                if (auto L = PlainLocal(Target))
                {
                    EmitExpr(*E.Children[1], *L);
                    break;
                }
            }
            if (E.Kind == NodeKind::Assign && E.Operator == TokenKind::Assign &&
                E.Children[0]->Kind == NodeKind::Member)
            {
                EmitMemberStore(*E.Children[0], *E.Children[1], std::nullopt);
                break;
            }
            if ((E.Kind == NodeKind::Call || E.Kind == NodeKind::VirtualCall) && !E.ReadContract)
                EmitCall(E, 0, true);
            else
                EmitExpr(E, Reserve());
            break;
        }
        default:
            Fail(S.At, "internal invalid statement");
        }
        Release(Mark);
    }

    bool IsUnitIncrement(const Node& Block, unsigned Counter) const
    {
        if (Block.Children.empty() || Block.Children.back()->Kind != NodeKind::Expression)
            return false;
        const auto& E = *Block.Children.back()->Children[0];
        if (E.Kind != NodeKind::Assign || PlainLocal(*E.Children[0]) != Counter)
            return false;
        const Node* Step = E.Children[1].get();
        if (E.Operator == TokenKind::Assign)
        {
            if (Step->Kind != NodeKind::Binary || Step->Operator != TokenKind::Plus ||
                PlainLocal(*Step->Children[0]) != Counter)
                return false;
            Step = Step->Children[1].get();
        }
        else if (E.Operator != TokenKind::Plus)
            return false;
        return Step->Kind == NodeKind::Literal && Step->Literal.GetType() == ValueType::Number &&
               Step->Literal.AsNumber() == 1;
    }

    // A local without an escaped reference cannot be rebound by a getter or call.
    // Parameters may contain a raised host value, so preserve their read order.
    bool CanDefer(const Node& Local, const Node& Later) const
    {
        if (Later.Kind == NodeKind::Literal || PlainLocal(Later))
            return true;
        auto Slot = PlainLocal(Local);
        if (!Slot || AddressTaken.contains(Local.Name))
            return false;
        if (Later.Kind == NodeKind::Member || Later.Kind == NodeKind::Binary || Later.Kind == NodeKind::Unary ||
            Later.Kind == NodeKind::Cast)
        {
            for (const auto& Child : Later.Children)
                if (!CanDefer(Local, *Child))
                    return false;
            if (*Slot >= ParameterCount)
                return true;
            // Reading this receiver again is the first observable operation.
            if (Later.Kind == NodeKind::Member)
                return PlainLocal(*Later.Children[0]) == Slot;
            if (Later.Kind == NodeKind::Binary)
            {
                const auto& First = *Later.Children[0];
                const auto& Read = First.Kind == NodeKind::Literal ? *Later.Children[1] : First;
                return Read.Kind == NodeKind::Member && PlainLocal(*Read.Children[0]) == Slot;
            }
            return false;
        }
        return false;
    }

    using Jumps = std::vector<std::size_t>;

    void Patch(const Jumps& Edges, std::size_t Target)
    {
        for (auto Pc : Edges)
            Code.PatchJump(Pc, Target);
    }

    Jumps EmitCondition(const Node& Condition, bool JumpOnTrue)
    {
        Jumps Exits;
        EmitBranches(Condition, JumpOnTrue, Exits);
        return Exits;
    }

    // 生成布尔短路条件跳转，将满足 JumpOnTrue 的分支待回填地址收集到 Exits。
    void EmitBranches(const Node& Condition, bool JumpOnTrue, Jumps& Exits)
    {
        // In control flow the selected operand is never materialized. A short
        // circuit either takes the enclosing branch or skips the right operand.
        if (!Condition.ReadContract && Condition.CallbackType.empty() && !Condition.FactoryType)
        {
            if (Condition.Kind == NodeKind::Unary && Condition.Operator == TokenKind::Not)
            {
                DepthGuard Guard(Depth, Condition.At);
                EmitBranches(*Condition.Children[0], !JumpOnTrue, Exits);
                return;
            }
            if (Condition.Kind == NodeKind::Binary &&
                (Condition.Operator == TokenKind::And || Condition.Operator == TokenKind::Or))
            {
                DepthGuard Guard(Depth, Condition.At);
                Jumps Skip;
                const bool ShortCircuit = Condition.Operator == TokenKind::Or;
                EmitBranches(*Condition.Children[0], ShortCircuit, ShortCircuit == JumpOnTrue ? Exits : Skip);
                EmitBranches(*Condition.Children[1], JumpOnTrue, Exits);
                Patch(Skip, Code.Offset());
                return;
            }
        }
        SourceGuard Source(CurrentAt, Condition.At);
        auto Mark = FreeReg;
        const Node* N = &Condition;
        bool Negate = false;
        if (N->Kind == NodeKind::Binary && N->Operator == TokenKind::Equal &&
            N->Children[1]->Kind == NodeKind::Literal && N->Children[1]->Literal.GetType() == ValueType::Bool &&
            !N->Children[1]->Literal.AsBool())
        {
            const auto& Inner = *N->Children[0];
            if (Inner.Kind == NodeKind::Binary &&
                (Inner.Operator == TokenKind::Equal || Inner.Operator == TokenKind::NotEqual))
            {
                N = &Inner;
                Negate = true;
            }
        }
        const auto OpKind = N->Operator;
        const bool Equality = OpKind == TokenKind::Equal || OpKind == TokenKind::NotEqual;
        const bool Reverse = OpKind == TokenKind::Greater || OpKind == TokenKind::GreaterEqual;
        const bool Inclusive = OpKind == TokenKind::LessEqual || OpKind == TokenKind::GreaterEqual;
        if (N->Kind == NodeKind::Binary && (Equality || Reverse || Inclusive || OpKind == TokenKind::Less))
        {
            const auto& Left = *N->Children[0];
            const auto& Right = *N->Children[1];
            bool Constant = !Equality && !Reverse && Right.Kind == NodeKind::Literal && Right.Literal.IsNumeric();
            Op Branch = Equality ? ((OpKind == TokenKind::NotEqual) != Negate ? Op::BranchNotEqual : Op::BranchEqual)
                                 : (Constant ? Op::BranchLessConst : Op::BranchLess);
            auto A = Operand(Left, CanDefer(Left, Right));
            auto B = Constant ? ConstantFor(Right.Literal, Right.At) : Operand(Right);
            // Evaluate operands in source order. Inverting < would be incorrect for NaN.
            if (Reverse)
                std::swap(A, B);
            unsigned Flags = (JumpOnTrue ? Instruction::Invert : 0) | (Inclusive ? Instruction::Inclusive : 0);
            ABC(Branch, A, B, 1, Flags);
            Release(Mark);
            ConditionalJumps.push_back(Jump());
            Exits.push_back(ConditionalJumps.back());
            return;
        }
        auto Test = Operand(Condition);
        Exits.push_back(Jump(JumpOnTrue ? Op::JumpIfTrue : Op::JumpIfFalse, Test));
        Release(Mark);
    }

    void WriteRef(unsigned Input, unsigned Ref)
    {
        if (RefContracts.contains(Ref))
            ABx(Op::CheckType, Input, RefContracts.at(Ref));
        ABC(Op::WriteRef, Input, Ref);
    }

    void EmitArgument(const Node& Arg, unsigned Dst)
    {
        if (!Arg.ByRef)
        {
            EmitExpr(Arg, Dst);
            return;
        }
        auto L = FindLocal(Arg.Name);
        if (!Arg.CheckedRef || !L || Arg.Name == "this")
        {
            Fail(Arg.At, "byref requires a writable local and a declared byref parameter");
        }
        if (RefSlots.contains(*L))
            ABC(Op::Move, Dst, *L);
        else
            ABC(Op::LocalRef, Dst, *L, Arg.RefContract.value());
    }

    void CheckCallArguments(const Node& N, unsigned First)
    {
        for (size_t I = 1; I < N.Children.size(); ++I)
            if (auto Type = N.Children[I]->CallContract)
                ABx(Op::CheckType, First + unsigned(I - 1), *Type);
    }

    // 生成各类调用指令（直接调用、虚调用、内置标量/数组/字符串/缓冲区方法、FFI
    // 及通用动态调用），支持尾调用与弃用返回值。
    void EmitCall(const Node& N, unsigned Dst, bool Discard = false, bool Tail = false)
    {
        SourceGuard Source(CurrentAt, N.At);
        const auto& Target = *N.Children[0];
        if (N.Builtin)
        {
            const auto Mark = FreeReg;
            const auto Operation = *N.Builtin;
            const auto Count = unsigned(N.Children.size() - 1);
            const bool Buffer =
                Operation == Op::CallBufferMethod || Operation == Op::ByteBufferGet || Operation == Op::ByteBufferSet;
            // Snapshot the receiver and resolve host overrides before evaluating arguments.
            auto Standard = Buffer ? Reserve() : 0;
            auto Base = Buffer ? Reserve() : 0;
            auto Self = Reserve();
            if (N.ArrayReceiver && PlainLocal(*Target.Children[0]) && !AddressTaken.contains(Target.Children[0]->Name))
            {
                auto Local = *PlainLocal(*Target.Children[0]);
                ABx(Op::CheckType, Local, *N.ArrayReceiver);
                ABC(Op::CheckNonNull, Local);
                ABC(Op::Move, Self, Local);
            }
            else
            {
                EmitExpr(*Target.Children[0], Self);
                if (Buffer)
                {
                    ABC(Op::IsBuiltinBuffer, Standard, Self);
                    auto Ready = Jump(Op::JumpIfTrue, Standard);
                    ABC(Op::ResolveMethod, Base, Self, ConstantFor(Target.Children[1]->Literal, Target.At));
                    Code.PatchJump(Ready, Code.Offset());
                }
                else if (N.ArrayReceiver)
                {
                    ABx(Op::CheckType, Self, *N.ArrayReceiver);
                    ABC(Op::CheckNonNull, Self);
                }
                else
                    ABC(Op::CheckStringReceiver, Self);
            }
            for (unsigned I = 1; I <= Count; ++I)
                EmitArgument(*N.Children[I], Reserve());

            auto Fallback = Buffer ? Jump(Op::JumpIfFalse, Standard) : 0;
            if (Operation == Op::ByteBufferGet || Operation == Op::StringByteAt)
                ABC(Operation, Discard ? Self : Dst, Self, Self + 1);
            else if (Operation == Op::ByteBufferSet)
            {
                ABC(Operation, Self + 2, Self, Self + 1);
                if (!Discard)
                    ABC(Op::LoadNull, Dst);
            }
            else
                ABC(Operation, Discard ? Self : Dst, Self, N.BuiltinMethod, Count);
            if (Buffer)
            {
                auto Done = Jump();
                Code.PatchJump(Fallback, Code.Offset());
                ABC(Op::CallMethod, Discard ? 0 : Dst, Base, Count, Discard ? Instruction::Discard : 0);
                Code.PatchJump(Done, Code.Offset());
            }
            Release(Mark);
            return;
        }
        if (N.ArrayReceiver)
        {
            auto Mark = FreeReg;
            const auto& Receiver = *Target.Children[0];
            auto Self = Operand(Receiver, CanDefer(Receiver, *N.Children[1]));
            ABx(Op::CheckType, Self, *N.ArrayReceiver);
            ABC(Op::CheckNonNull, Self);
            auto Value = Operand(*N.Children[1]);
            ABC(Op::ArrayAppend, Self, Value);
            if (!Discard)
                ABC(Op::LoadBool, Dst, 1);
            Release(Mark);
            return;
        }
        bool Virtual = N.Kind == NodeKind::VirtualCall;
        bool Method = Virtual || (Target.Kind == NodeKind::Member && Target.At.Kind == TokenKind::Dot &&
                                  !Target.FactoryType && !Target.ImportRef);
        auto Count = static_cast<unsigned>(N.Children.size() - 1);
        auto Mark = FreeReg;
        bool Reuse = !Discard && Dst >= LocalCount && Dst + 1 == FreeReg;
        auto Base = Reuse ? Dst : FreeReg;
        const auto Flags = Discard                                          ? Instruction::Discard
                           : Tail && (!Method || (Virtual && N.FixedOwner)) ? Instruction::Tail
                                                                            : 0;
        auto Direct = N.DirectTarget;
        if (Target.Kind == NodeKind::FunctionRef)
        {
            auto Id = DirectMethod(Target.Index, N.ReceiverApplication);
            if (!Target.FactoryType || Id != Target.Index)
                Direct = static_cast<std::uint16_t>(Id);
        }
        else if (Direct)
            Direct = static_cast<std::uint16_t>(DirectMethod(*Direct, N.ReceiverApplication));
        if (Direct && Program.Constants[*Direct].Type == Constant::Kind::ImportedMethod)
        {
            if (!Reuse)
                Reserve();
            ABx(Op::LoadConst, Base, *Direct);
            if (Virtual)
            {
                auto Self = Reserve();
                EmitReceiver(Target, Self, *N.FixedOwner);
            }
            for (unsigned I = 0; I < Count; ++I)
                EmitArgument(*N.Children[I + 1], Reserve());
            CheckCallArguments(N, Base + 1 + unsigned(Virtual));
            ABC(Op::Call, Discard ? 0 : Dst, Base, Count + unsigned(Virtual), Flags);
            Release(Mark);
            return;
        }
#ifdef FEATHER_ENABLE_FFI
        if (Direct && Emission.Foreign.contains(*Direct) && !Virtual)
        {
            const auto& Signature = Emission.Foreign.at(*Direct);
            if (!Reuse)
                Reserve();
            if (N.DirectTarget)
                ABx(Op::GetGlobal, Base, StringConstant(Target.Name));
            auto Types = Foreign::ParseSignature(Signature);
            bool Cells = false;
            std::map<unsigned, unsigned> Locals;
            for (unsigned I = 0; I < Count; ++I)
            {
                const auto& Arg = *N.Children[I + 1];
                if (!Arg.ByRef)
                    continue;
                auto Local = FindLocal(Arg.Name);
                if (!Local || !Arg.CheckedRef || RefSlots.contains(*Local) ||
                    !Locals.emplace(*Local, Base + 1 + I).second)
                {
                    Cells = false;
                    break;
                }
                Cells = true;
            }
            for (unsigned I = 0; I < Count; ++I)
            {
                auto Slot = Reserve();
                if (!Cells || !N.Children[I + 1]->ByRef)
                    EmitArgument(*N.Children[I + 1], Slot);
            }
            // Snapshot referents after all argument expressions have run.
            if (Cells)
                for (auto [Local, Slot] : Locals)
                    ABC(Op::Move, Slot, Local);
            ABC(Op::CallForeign, Base, StringConstant(Signature), Count, Cells);
            if (Cells)
                for (auto [Local, Slot] : Locals)
                {
                    auto Index = Slot - Base - 1;
                    auto Contract = N.Children[Index + 1]->RefContract;
                    if (Contract && Types.Params[Index].Base == Foreign::Kind::U8)
                        ABx(Op::CheckType, Slot, *Contract);
                    ABC(Op::Move, Local, Slot);
                }
            if (Types.Result == Foreign::Kind::Word || Types.Result == Foreign::Kind::Ptr ||
                Types.Result == Foreign::Kind::U8)
                ABC(Op::Move, Base, Base);
            if (!Discard && Base != Dst)
                ABC(Op::Move, Dst, Base);
            Release(Mark);
            return;
        }
#endif
        if (Direct || (Virtual && N.FixedOwner))
        {
            // The window starts with the receiver (virtual) or the first argument (direct).
            // Capture the receiver before evaluating arguments which may replace its source.
            if (!Reuse)
                Reserve();
            if (Virtual)
            {
                EmitReceiver(Target, Base, *N.FixedOwner);
            }
            else if (N.DirectTarget)
            {
                // Publication is observable before argument evaluation, including during initialization.
                ABx(Op::GetGlobal, Base, StringConstant(Target.Name));
            }
            for (unsigned I = 0; I < Count; ++I)
            {
                auto Slot = I || Virtual ? Reserve() : Base;
                EmitArgument(*N.Children[I + 1], Slot);
            }
            CheckCallArguments(N, Base + unsigned(Virtual));
            if (Direct)
                ABC(Op::CallDirect, Base, *Direct, Count + unsigned(Virtual), Flags);
            else
                ABC(Op::CallVirtual, Base, MemberRef(Program.MethodRefs, *N.FixedOwner, N.Name), Count, Flags);
            if (!Discard && Base != Dst)
                ABC(Op::Move, Dst, Base);
            Release(Mark);
            return;
        }
        // A debugger can rebind the global even at a literal argument's
        // instruction boundary. Capture before any argument instructions.
        if (!Count && (Reuse || Discard) && !Method && Target.Kind == NodeKind::Name && Target.CallbackType.empty() &&
            !FindLocal(Target.Name))
        {
            if (!Reuse)
            {
                Reserve();
            }
            ABC(Op::CallGlobal, Base, StringConstant(Target.Name), 0, Flags);
            Release(Mark);
            return;
        }
        Reserve((Method ? 2 : 1) - Reuse);
        if (Method)
        {
            const auto& Receiver = Virtual ? Target : *Target.Children[0];
            auto Self = PlainLocal(Receiver).value_or(Base + 1);
            if (Self == Base + 1)
            {
                EmitExpr(Receiver, Self);
            }
            SourceGuard Lookup(CurrentAt, Target.At);
            auto Name = Virtual ? StringConstant(N.Name) : ConstantFor(Target.Children[1]->Literal, Target.At);
            ABC(N.ScalarAbi ? Op::ResolveNative : Op::ResolveMethod, Base, Self, Name,
                Virtual ? Instruction::VirtualOnly : 0);
        }
        else
        {
            EmitExpr(Target, Base);
        }
        // Reserve each slot as its argument is evaluated so nested expressions can use the remaining suffix.
        for (unsigned I = 0; I < Count; ++I)
        {
            EmitArgument(*N.Children[I + 1], Reserve());
        }
        if (Target.ImportRef)
            CheckCallArguments(N, Base + 1);
        if (N.ScalarAbi)
        {
            ABC(Op::CallScalar, Base, N.ScalarAbi, Count, Flags);
            if (!Discard && Base != Dst)
                ABC(Op::Move, Dst, Base);
        }
        else
            ABC(Method ? Op::CallMethod : Op::Call, Dst, Base, Count, Flags);
        Release(Mark);
    }

    void EmitExpr(const Node& N, unsigned Dst)
    {
        DepthGuard Guard(Depth, N.At);
        SourceGuard Source(CurrentAt, N.At);
        auto Mark = FreeReg;
        if (!N.CallbackType.empty())
        {
            auto Temp = Reserve();
            EmitValue(N, Temp);
            ABx(Op::MakeCallback, Temp, StringConstant(N.CallbackType));
            ABC(Op::Move, Dst, Temp);
        }
        else if (N.ReadContract)
        {
            // A failed read must leave an assignment destination untouched.
            auto Temp = Dst >= LocalCount ? Dst : Reserve();
            EmitValue(N, Temp);
            ABx(Op::CheckType, Temp, *N.ReadContract);
            if (Temp != Dst)
                ABC(Op::Move, Dst, Temp);
        }
        else
            EmitValue(N, Dst);
        if (N.FactoryType && !(Instance && N.Kind == NodeKind::AnonymousFunction))
            ABx(Op::BindFactory, Dst, *N.FactoryType);
        Release(Mark);
    }

    unsigned MemberRef(std::vector<MemberReference>& Refs, unsigned Owner, const std::string& Name,
                       std::optional<TypeId> Application = {})
    {
        MemberReference Ref{static_cast<std::uint16_t>(Owner), Name, Application};
        auto It = std::ranges::find(Refs, Ref);
        if (It != Refs.end())
            return static_cast<unsigned>(It - Refs.begin());
        if (Refs.size() >= 65536)
            Fail(*CurrentAt, "too many member references");
        Refs.push_back(std::move(Ref));
        return static_cast<unsigned>(Refs.size() - 1);
    }

    unsigned PromoteByte(unsigned Input)
    {
        unsigned Temp = Reserve();
        ABC(Op::Move, Temp, Input);
        ABx(Op::CheckType, Temp, Program.AddType("byte"));
        ABC(Op::ByteToNum, Temp, Temp);
        return Temp;
    }

    void EmitReceiver(const Node& Target, unsigned Dst, unsigned Owner)
    {
        // Check the original home so the proof survives consumption of the call window.
        if (auto Local = PlainLocal(Target); Local && !AddressTaken.contains(Target.Name))
        {
            GuardReceiver(*Local, Owner);
            ABC(Op::Move, Dst, *Local);
        }
        else
        {
            EmitExpr(Target, Dst);
            GuardReceiver(Dst, Owner);
        }
    }

    void GuardReceiver(unsigned Reg, unsigned Owner)
    {
        ABx(Op::CheckType, Reg, Program.AddType(Program.Classes[Owner].Name));
        ABC(Op::CheckNonNull, Reg);
    }

    void FieldOp(const Node& Target, bool Store, bool Named, unsigned Value, unsigned Receiver, unsigned Key,
                 unsigned Flags = 0)
    {
        if (Target.Builtin)
        {
            if (*Target.Builtin == Op::StringLength)
                ABC(Op::CheckStringReceiver, Receiver);
            ABC(*Target.Builtin, Value, Receiver, *Target.Builtin == Op::ByteBufferLength ? Key : 0);
        }
        else if (Target.ArrayReceiver)
        {
            ABx(Op::CheckType, Receiver, *Target.ArrayReceiver);
            ABC(Op::CheckNonNull, Receiver);
            if (Named)
                ABC(Op::ArrayLength, Value, Receiver);
            else
                ABC(Store ? Op::ArraySet : Op::ArrayGet, Value, Receiver, Key);
        }
        else if (Target.FixedOwner)
        {
            auto Application = Target.ReceiverApplication;
            if (Application)
            {
                Application = Bind(*Application);
                if (!Program.IsClosedType(*Application))
                    Application.reset();
            }
            auto Type = Application ? *Application : Program.AddType(Program.Classes[*Target.FixedOwner].Name);
            ABx(Op::CheckType, Receiver, Type);
            auto Ref =
                MemberRef(Program.FieldRefs, *Target.FixedOwner, Target.Children[1]->Literal.AsString(), Application);
            ABC(Store ? Op::StoreSlot : Op::LoadSlot, Value, Receiver, Ref, Instruction::CheckReceiver);
        }
        else
        {
            auto O = Store ? (Named ? Op::SetField : Op::SetIndex) : (Named ? Op::GetField : Op::GetIndex);
            ABC(O, Value, Receiver, Key, Flags);
        }
    }

    void EmitMemberStore(const Node& Target, const Node& Input, std::optional<unsigned> Dst)
    {
        const auto& Receiver = *Target.Children[0];
        const auto& Key = *Target.Children[1];
        const bool Named = Target.At.Kind != TokenKind::LeftBracket && Key.Kind == NodeKind::Literal &&
                           Key.Literal.GetType() == ValueType::String;
        auto B = Operand(Receiver, (Named || CanDefer(Receiver, Key)) && CanDefer(Receiver, Input));
        auto C = Named ? ConstantFor(Key.Literal, Key.At) : Operand(Key, CanDefer(Key, Input));
        if (!Dst)
        {
            FieldOp(Target, true, Named, Operand(Input), B, C, Instruction::Discard);
            return;
        }
        auto V = *Dst >= LocalCount ? *Dst : Reserve();
        EmitExpr(Input, V);
        FieldOp(Target, true, Named, V, B, C);
        if (V != *Dst)
            ABC(Op::Move, *Dst, V);
    }

    static Op ArithmeticOp(TokenKind Kind)
    {
        switch (Kind)
        {
        case TokenKind::Plus:
            return Op::Add;
        case TokenKind::Minus:
            return Op::Sub;
        case TokenKind::Star:
            return Op::Mul;
        case TokenKind::Slash:
            return Op::Div;
        case TokenKind::Mod:
            return Op::Mod;
        case TokenKind::ShiftLeft:
            return Op::ShiftLeft;
        case TokenKind::ShiftRight:
            return Op::ShiftRight;
        case TokenKind::BitAnd:
            return Op::BitAnd;
        case TokenKind::BitOr:
            return Op::BitOr;
        case TokenKind::BitXor:
            return Op::BitXor;
        default:
            throw std::logic_error("invalid arithmetic operator");
        }
    }

    static bool StringSum(const Node& N)
    {
        return N.Kind == NodeKind::Binary && N.StringAddition;
    }

    void EmitConcat(const Node& N, unsigned Dst)
    {
        const auto Base = FreeReg;
        unsigned Count = 0;
        auto Part = [&](auto&& Self, const Node& E) -> void
        {
            if (StringSum(E))
            {
                Self(Self, *E.Children[0]);
                Self(Self, *E.Children[1]);
                return;
            }
            if (Count == Bytecode::MaxConcatParts)
            {
                ABC(Op::ConcatStrings, Base, Base, Count);
                Release(Base + 1);
                Count = 1;
            }
            auto Slot = Reserve();
            EmitExpr(E, Slot);
            ABx(Op::CheckType, Slot, Program.AddType("string"));
            ++Count;
        };
        Part(Part, *N.Children[0]);
        Part(Part, *N.Children[1]);
        ABC(Op::ConcatStrings, Dst, Base, Count);
    }

    void EmitCompound(const Node& N, unsigned Dst)
    {
        const auto& Target = *N.Children[0];
        if (N.StringAddition && StringSum(*N.Children[1]))
        {
            if (auto Local = PlainLocal(Target))
            {
                EmitConcat(N, *Local);
                if (Dst != *Local)
                    ABC(Op::Move, Dst, *Local);
                return;
            }
        }
        if (auto Local = PlainLocal(Target))
        {
            const auto& Input = *N.Children[1];
            auto Left = Operand(Target, CanDefer(Target, Input));
            ABC(ArithmeticOp(N.Operator), *Local, Left, Operand(Input));
            if (Dst != *Local)
                ABC(Op::Move, Dst, *Local);
            return;
        }
        const auto Value = Reserve();
        unsigned Receiver = 0, Key = 0;
        bool Named = Target.At.Kind == TokenKind::Dot;
        if (Target.Kind == NodeKind::Member)
        {
            const auto& Base = *Target.Children[0];
            const auto& Index = *Target.Children[1];
            const auto& Input = *N.Children[1];
            Receiver = Operand(Base, (Named || CanDefer(Base, Index)) && CanDefer(Base, Input));
            Key = Named ? ConstantFor(Index.Literal, Target.At) : Operand(Index, CanDefer(Index, Input));
            FieldOp(Target, false, Named, Value, Receiver, Key);
            if (Target.ReadContract)
                ABx(Op::CheckType, Value, *Target.ReadContract);
        }
        else
            EmitExpr(Target, Value);
        ABC(ArithmeticOp(N.Operator), Value, Value, Operand(*N.Children[1]));
        if (Target.Kind == NodeKind::Member)
            FieldOp(Target, true, Named, Value, Receiver, Key);
        else if (auto Local = FindLocal(Target.Name))
        {
            if (RefSlots.contains(*Local))
                WriteRef(Value, *Local);
            else
                ABC(Op::Move, *Local, Value);
        }
        else
            ABx(Op::SetGlobal, Value, StringConstant(Target.Name));
        ABC(Op::Move, Dst, Value);
    }

    void EmitSelect(const Node& N, unsigned Dst)
    {
        auto& Context = Selects[&N];
        Context.CleanupDepth = Cleanups.size();
        Context.Destination = Dst;
        auto Subject = Operand(*N.Children[0], false);
        std::vector<std::vector<std::size_t>> Entries(N.Children.size());
        std::size_t Default = 0;
        for (std::size_t I = 1; I < N.Children.size(); ++I)
        {
            const auto& Arm = *N.Children[I];
            for (std::size_t J = 0; J + 1 < Arm.Children.size(); ++J)
            {
                const auto& Label = *Arm.Children[J];
                if (Label.Children.empty())
                {
                    Default = I;
                    continue;
                }
                SourceGuard Source(CurrentAt, Label.At);
                auto Test = Reserve();
                auto Key = Operand(*Label.Children[0]);
                ABC(Op::Equal, Test, Subject, Key);
                Release(Test + 1);
                Entries[I].push_back(Jump(Op::JumpIfTrue, Test));
                Release(Test);
            }
        }
        Entries[Default].push_back(Jump());
        for (std::size_t I = 1; I < N.Children.size(); ++I)
        {
            for (auto Pc : Entries[I])
                Code.PatchJump(Pc, Code.Offset());
            EmitBlock(*N.Children[I]->Children.back(), true);
            Context.Exits.push_back(Jump());
        }
        if (!Default)
            Code.PatchJump(Entries[0].front(), Code.Offset());
        for (auto Pc : Context.Exits)
            Code.PatchJump(Pc, Code.Offset());
        Selects.erase(&N);
    }

    void EmitValue(const Node& N, unsigned Dst)
    {
        switch (N.Kind)
        {
        case NodeKind::SelectValue:
            EmitSelect(N, Dst);
            break;
        case NodeKind::Import:
        {
            auto Base = Reserve(2);
            ABx(Op::GetGlobal, Base, StringConstant("#"));
            ABx(Op::LoadConst, Base + 1, StringConstant(N.Name));
            ABC(Op::Call, Dst, Base, 1);
            Release(Base);
            break;
        }
        case NodeKind::AnonymousFunction:
        {
            auto F = std::make_shared<FunctionPrototype>();
            F->DeclaredType = N.Function->DeclaredType;
            F->DeclaredRest = N.Function->DeclaredRest;
            CompileFunction(Program, Emission, *N.Function, *F, Instance);
            if (Program.Constants.size() >= 65536)
                Fail(N.At, "too many constants");
            auto Index = Program.AddFunction(std::move(F));
            if (N.Children.empty())
            {
                ABx(Op::LoadConst, Dst, Index);
                return;
            }
            auto Base = FreeReg;
            for (const auto& Capture : N.Children)
                EmitExpr(*Capture, Reserve());
            ABC(Op::MakeClosure, Dst, Index, Base);
            break;
        }
        case NodeKind::FunctionRef:
            ABx(Op::LoadConst, Dst, N.Index);
            return;
        case NodeKind::Construct:
        {
            if (N.Children.empty())
            {
                ABx(N.AppliedType ? Op::NewTypedInstance : Op::NewInstance, Dst,
                    N.AppliedType ? *N.AppliedType : N.Index);
                break;
            }
            auto Instance = Reserve();
            ABx(N.AppliedType ? Op::NewTypedInstance : Op::NewInstance, Instance,
                N.AppliedType ? *N.AppliedType : N.Index);
            auto Base = Reserve();
            auto Id = N.Children.front()->Index;
            bool Imported = Program.Constants[Id].Type == Constant::Kind::ImportedMethod;
            if (Imported)
                ABx(Op::LoadConst, Base, Id);
            auto Self = Imported ? Reserve() : Base;
            ABC(Op::Move, Self, Instance);
            for (size_t I = 1; I < N.Children.size(); ++I)
                EmitArgument(*N.Children[I], Reserve());
            CheckCallArguments(N, Self + 1);
            if (Imported)
                ABC(Op::Call, 0, Base, static_cast<unsigned>(N.Children.size()), Instruction::Discard);
            else
                ABC(Op::CallDirect, Base, DirectMethod(Id, N.ReceiverApplication),
                    static_cast<unsigned>(N.Children.size()), Instruction::Discard);
            ABC(Op::Move, Dst, Instance);
            break;
        }
        case NodeKind::MethodRef:
            ABx(Op::MethodRef, Dst, N.Index);
            break;
        case NodeKind::ArrayLiteral:
        case NodeKind::Object:
        {
            const bool Array = N.Kind == NodeKind::ArrayLiteral;
            if (!Array && N.Children.empty())
            {
                ABC(Op::NewObject, Dst);
                break;
            }
            auto Container = Reserve();
            if (Array)
                ABx(Op::NewArray, Container, Program.Types.at(*N.AppliedType).Children.at(1));
            else
                ABC(Op::NewObject, Container);
            for (unsigned I = 0; I < N.Children.size(); ++I)
            {
                auto Base = FreeReg;
                if (Array)
                {
                    ABC(Op::ArrayAppend, Container, Operand(*N.Children[I]));
                }
                else
                {
                    auto Value = Operand(*N.Children[I]);
                    ABC(Op::SetField, Value, Container, StringConstant(N.Keys[I]), Instruction::Discard);
                }
                Release(Base);
            }
            ABC(Op::Move, Dst, Container);
            break;
        }
        case NodeKind::Literal:
            if (N.Literal.GetType() == ValueType::Null)
                ABC(Op::LoadNull, Dst);
            else if (N.Literal.GetType() == ValueType::Bool)
                ABC(Op::LoadBool, Dst, N.Literal.AsBool());
            else
                ABx(Op::LoadConst, Dst, ConstantFor(N.Literal, N.At));
            return;
        case NodeKind::Name:
        {
            auto L = FindLocal(N.Name);
            if (L)
                ABC(RefSlots.contains(*L) ? Op::ReadRef : Op::Move, Dst, *L);
            else
                ABx(Op::GetGlobal, Dst, StringConstant(N.Name));
            break;
        }
        case NodeKind::MakeError:
            ABC(Op::MakeError, Dst, Operand(*N.Children[1]));
            break;
        case NodeKind::Unary:
            if (N.Operator == TokenKind::Not)
            {
                auto Falsy = EmitCondition(*N.Children[0], false);
                ABC(Op::LoadBool, Dst, 0);
                auto End = Jump();
                Patch(Falsy, Code.Offset());
                ABC(Op::LoadBool, Dst, 1);
                Code.PatchJump(End, Code.Offset());
            }
            else if (N.Operator == TokenKind::BitNot)
            {
                auto Input = Operand(*N.Children[0]);
                auto Mask = Reserve();
                ABx(Op::LoadConst, Mask, ConstantFor(Value::Number(-1), N.At));
                ABC(Op::BitXor, Dst, Input, Mask);
            }
            else
            {
                auto Arg = Operand(*N.Children[0]);
                ABC(Op::Negate, Dst, N.PromoteLeft ? PromoteByte(Arg) : Arg);
            }
            return;
        case NodeKind::Byte:
        {
            const auto& V = *N.Children[0];
            if (V.Kind == NodeKind::Literal && V.Literal.IsNumeric())
            {
                try
                {
                    ABx(Op::LoadConst, Dst, ConstantFor(Value::Byte(V.Literal.AsNumber()), V.At));
                    return;
                }
                catch (const std::invalid_argument&)
                {
                }
            }
            ABC(Op::ToByte, Dst, Operand(V));
            return;
        }
        case NodeKind::Cast:
        {
            auto Temp = Dst >= LocalCount ? Dst : Reserve();
            EmitExpr(*N.Children[0], Temp);
            if (N.At.Kind != TokenKind::Is && N.Type.starts_with("callback("))
                ABx(Op::MakeCallback, Temp, StringConstant(N.Type));
            else
                ABx(N.At.Kind == TokenKind::Is ? Op::IsType : Op::Cast, Temp, *N.AppliedType);
            if (Dst != Temp)
                ABC(Op::Move, Dst, Temp);
            return;
        }
        case NodeKind::Call:
        case NodeKind::VirtualCall:
            EmitCall(N, Dst);
            break;
        case NodeKind::Binary:
        {
            if (N.StringAddition && (StringSum(*N.Children[0]) || StringSum(*N.Children[1])))
            {
                EmitConcat(N, Dst);
                return;
            }
            if (N.Operator == TokenKind::And || N.Operator == TokenKind::Or)
            {
                auto Temp = Reserve();
                EmitExpr(*N.Children[0], Temp);
                auto End = Jump(N.Operator == TokenKind::And ? Op::JumpIfFalse : Op::JumpIfTrue, Temp);
                EmitExpr(*N.Children[1], Temp);
                Code.PatchJump(End, Code.Offset());
                ABC(Op::Move, Dst, Temp);
                return;
            }
            auto NumberLiteral = [](const Node& E)
            {
                return E.Kind == NodeKind::Literal && E.CallbackType.empty() &&
                       E.Literal.GetType() == ValueType::Number;
            };
            const bool Commute = N.Operator == TokenKind::Star && NumberLiteral(*N.Children[0]);
            const auto& Left = *N.Children[Commute ? 1 : 0];
            const auto& Right = *N.Children[Commute ? 0 : 1];
            auto B = Operand(Left, CanDefer(Left, Right), Dst);
            if (Commute ? N.PromoteRight : N.PromoteLeft)
                B = PromoteByte(B);
            bool K = NumberLiteral(Right) &&
                     (N.Operator == TokenKind::Plus || N.Operator == TokenKind::Minus || N.Operator == TokenKind::Star);
            auto C = K ? ConstantFor(Right.Literal, Right.At) : Operand(Right);
            if (Commute ? N.PromoteLeft : N.PromoteRight)
                C = PromoteByte(C);
            Op O;
            switch (N.Operator)
            {
            case TokenKind::Plus:
                O = K ? Op::AddConst : Op::Add;
                break;
            case TokenKind::Minus:
                O = K ? Op::SubConst : Op::Sub;
                break;
            case TokenKind::Star:
                O = K ? Op::MulConst : Op::Mul;
                break;
            case TokenKind::Slash:
                O = Op::Div;
                break;
            case TokenKind::Greater:
                std::swap(B, C);
                [[fallthrough]];
            case TokenKind::Less:
                O = Op::Less;
                break;
            case TokenKind::GreaterEqual:
                std::swap(B, C);
                [[fallthrough]];
            case TokenKind::LessEqual:
                O = Op::LessEqual;
                break;
            case TokenKind::Equal:
                O = Op::Equal;
                break;
            case TokenKind::NotEqual:
                O = Op::NotEqual;
                break;
            default:
                O = ArithmeticOp(N.Operator);
            }
            ABC(O, Dst, B, C);
            return;
        }
        case NodeKind::Assign:
        case NodeKind::Member:
        {
            if (N.ImportRef)
            {
                ABx(Op::LoadImport, Dst, *N.ImportRef);
                break;
            }
            bool Set = N.Kind == NodeKind::Assign;
            if (Set && N.Operator != TokenKind::Assign)
            {
                EmitCompound(N, Dst);
                break;
            }
            const auto& T = Set ? *N.Children[0] : N;
            if (Set && T.Kind == NodeKind::Name)
            {
                auto L = FindLocal(T.Name);
                if (L && !RefSlots.contains(*L))
                {
                    EmitExpr(*N.Children[1], *L);
                    if (*L != Dst)
                        ABC(Op::Move, Dst, *L);
                }
                else
                {
                    auto V = Operand(*N.Children[1]);
                    if (L)
                        WriteRef(V, *L);
                    else
                        ABx(Op::SetGlobal, V, StringConstant(T.Name));
                    if (V != Dst)
                        ABC(Op::Move, Dst, V);
                }
                break;
            }
            if (Set)
            {
                EmitMemberStore(T, *N.Children[1], Dst);
                break;
            }
            const auto& Key = *T.Children[1];
            bool Named = T.At.Kind != TokenKind::LeftBracket && Key.Kind == NodeKind::Literal &&
                         Key.Literal.GetType() == ValueType::String;
            const auto& Receiver = *T.Children[0];
            if (!T.ArrayReceiver && Key.Kind == NodeKind::Binary && Key.Children[1]->Kind == NodeKind::Literal &&
                Key.Children[1]->Literal.GetType() == ValueType::Number &&
                (Key.Operator == TokenKind::Plus || Key.Operator == TokenKind::Minus))
            {
                const auto Offset = Key.Children[1]->Literal.AsNumber() * (Key.Operator == TokenKind::Minus ? -1 : 1);
                if (Offset != 0 && Offset >= INT8_MIN && Offset <= INT8_MAX && std::trunc(Offset) == Offset)
                {
                    auto B = Operand(Receiver, CanDefer(Receiver, Key));
                    auto C = Operand(*Key.Children[0]);
                    ABC(Op::GetIndexOffset, Dst, B, C, static_cast<std::uint8_t>(static_cast<std::int8_t>(Offset)));
                    break;
                }
            }
            auto B = Operand(Receiver, Named || CanDefer(Receiver, Key));
            auto C = Named ? ConstantFor(Key.Literal, Key.At) : Operand(Key);
            FieldOp(T, false, Named, Dst, B, C);
            break;
        }
        default:
            Fail(N.At, "invalid expression");
        }
    }

    struct CountedLoop
    {
        std::size_t Body, Backedge;
        unsigned Counter;
        std::uint16_t Limit;
    };

    unsigned TryDepth = 0;
    std::vector<CountedLoop> CountedLoops;
    std::vector<std::size_t> ConditionalJumps;
    unsigned FreeReg = 0, MaxRegisters = 0;
    std::unordered_map<const Node*, unsigned> Slots;
    std::vector<HandlerRegion> Handlers;
    Module& Program;
    EmissionContext& Emission;
    const MethodInstance* Instance;
    std::map<TypeId, TypeId> BoundTypes;
    Token At;
    const Token* CurrentAt;
    bool CurrentBreakable = true;
    Builder Code;
    std::vector<InstructionLocation> Locations;
    std::unordered_set<std::uint32_t> RefSlots;
    std::map<unsigned, TypeId> RefContracts;
    std::uint32_t LocalCount = 0;
    unsigned ParameterCount = 0;
    std::unordered_set<std::string> AddressTaken;
    std::size_t Depth = 0;
    std::vector<std::unordered_map<std::string, std::uint32_t>> Scopes;
    std::vector<std::vector<std::size_t>> ScopeSymbols;
    std::vector<LocalVariableInfo> LocalVariables;
    std::unordered_map<const Node*, LoopContext> Loops;

    struct SelectContext
    {
        size_t CleanupDepth;
        unsigned Destination;
        std::vector<std::size_t> Exits;
    };

    std::unordered_map<const Node*, SelectContext> Selects;
};

#include "ClassAnalysis.inc"

} // namespace

// 完整编译单元管线：词法扫描 -> 语法解析 -> 类/类型语义分析 -> 函数与初始化器字节码生成
// -> 延迟泛型特化 -> 字节码特化/校验 -> 生成模块源码指纹。
static CompiledProgram CompileParsedUnit(ParsedUnit Unit, const DeclarationResolver& Resolve,
                                         std::optional<NativeModuleGuid> Native, const GlobalDeclarations& HostGlobals)
{
    auto Ast = std::move(Unit.Ast);
    auto QuickHandlers = std::move(Unit.QuickHandlers);
    if (Native)
    {
        auto RequireResult = [](const FunctionAst& F)
        {
            if (F.ReturnType.empty())
                Fail(F.At, "native function requires a result type");
        };
        for (const auto& F : Ast.Functions)
            RequireResult(F);
        for (auto& C : Ast.Classes)
        {
            C.NativeModule = Native;
            C.DefinitionName = C.At.Text;
            for (const auto& M : C.Methods)
                RequireResult(M);
            for (const auto& Field : C.Fields)
                if (Field->Type.empty())
                    Fail(Field->At, "native field requires a type");
        }
    }
    bool UsesQuickOperators = false;
    for (const auto& Handler : QuickHandlers)
    {
        bool Defined = false;
        for (const auto& Function : Ast.Functions)
            if (Function.Name == Handler)
                Defined = true;
        if (!Defined)
            UsesQuickOperators = true;
    }
    CompiledProgram Result;
    Result.UsesQuickOperators = UsesQuickOperators;
    Result.NativeDeclaration = Native.has_value();
    if (Native)
    {
        for (const auto& Statement : Ast.Statements)
            if (Statement->Kind == NodeKind::Var &&
                std::ranges::find(Ast.Exports, Statement->Name) != Ast.Exports.end())
            {
                if (Statement->Type.empty())
                    Fail(Statement->At, "native export requires a type");
                Result.NativeValueTypes.emplace(Statement->Name, Statement->Type);
            }
    }
    Result.Program = std::make_shared<Module>();
    for (const auto& Function : Ast.Functions)
    {
        auto Prototype = std::make_shared<FunctionPrototype>();
        auto Id = Result.Program->AddFunction(std::move(Prototype));
        Result.Functions.emplace(Function.Name, Id);
        Result.Program->DeclareBinding(Function.Name, BindingKind::Def, Id);
    }
    auto Initializer = std::make_shared<FunctionPrototype>();
    Result.Initializer = Result.Program->AddFunction(Initializer);
    Result.Program->DeclarationInitializer = Result.Initializer;
    EmissionContext Emission;
    for (const auto& F : Ast.Functions)
        if (!F.ForeignSignature.empty())
            Emission.Foreign.emplace(Result.Functions.at(F.Name), F.ForeignSignature);
    ClassAnalysis Analyzer(Ast, *Result.Program, Native.has_value());
    Analyzer.Import(Resolve);
    auto Declarations = HostGlobals;
    for (const auto& Name : QuickHandlers)
        if (!Result.Functions.contains(Name))
        {
            auto [It, Added] = Declarations.emplace(Name, "(string)->void");
            if (!Added && It->second != "(string)->void")
                throw std::invalid_argument("invalid quick handler signature");
        }
    Analyzer.Run(Emission, Declarations);
    Result.Exports = std::move(Ast.Exports);
    for (auto& Function : Ast.Functions)
    {
        auto& Body = Result.Program->Constants[Result.Functions.at(Function.Name)].EditFunction();
        Body.DeclaredType = ClassAnalysis::DeclarationType(*Result.Program, Function, {});
        if (!Function.RestType.empty())
            Body.DeclaredRest = Result.Program->AddType(Function.RestType);
        ClassAnalysis::EraseSignature(Function, {});
        auto& Prototype = Result.Program->Constants[Result.Functions.at(Function.Name)].EditFunction();
        Emitter::CompileFunction(*Result.Program, Emission, Function, Prototype);
    }
    Token Start{TokenKind::End, {}, 0, 1, 1};
    Emitter Output(*Result.Program, Emission, Start);
    Output.EmitInitializer(Ast);
    Initializer->DebugName = "<initializer>";
    Initializer->ReturnType = "void";
    Output.FinishFrame(*Initializer);
    for (size_t I = 0; I < Emission.Pending.size(); ++I)
    {
        auto [Id, Instance] = Emission.Pending[I];
        auto& Body = Result.Program->Constants[Id].EditFunction();
        const auto& Generic = *Result.Program->Constants[Instance.Target].Function;
        Body.DeclaredType = Generic.DeclaredType;
        Body.DeclaredRest = Generic.DeclaredRest;
        Emitter::CompileFunction(*Result.Program, Emission, *Emission.Templates.at(Instance.Target), Body, &Instance,
                                 true);
    }
    try
    {
        Bytecode::Specialize(*Result.Program);
        Result.Program->Validate();
    }
    catch (const std::exception& Error)
    {
        Fail(Start, std::string("generated bytecode invalid: ") + Error.what());
    }
    if (!Result.Program->Classes.empty() || !Result.Program->Enums.empty())
        Result.Program->SourceIdentity = Module::Fingerprint(SerializeProgram(Result));
    return Result;
}

static CompiledProgram CompileUnit(std::string_view Source, const DeclarationResolver& Resolve,
                                   std::optional<NativeModuleGuid> Native, const GlobalDeclarations& HostGlobals)
{
    auto Tokens = Lexer(Source).Scan();
    // 脚本可自定义快捷运算符处理器；仅当源码未定义对应函数时才标记为需要宿主注入。
    ParsedUnit Unit;
    for (const auto& Token : Tokens)
    {
        switch (Token.Kind)
        {
        case TokenKind::QuickHash:
            Unit.QuickHandlers.emplace_back("__quick_operator_hash");
            break;
        case TokenKind::QuickDollar:
            Unit.QuickHandlers.emplace_back("__quick_operator_dollar");
            break;
        case TokenKind::QuickAmpersand:
            Unit.QuickHandlers.emplace_back("__quick_operator_ampersand");
            break;
        case TokenKind::QuickRightAngle:
            Unit.QuickHandlers.emplace_back("__quick_operator_right_angle_bucket");
            break;
        default:
            break;
        }
    }
    Unit.Ast = Parser(std::move(Tokens), Native.has_value()).Parse();
    return CompileParsedUnit(std::move(Unit), Resolve, Native, HostGlobals);
}

CompiledProgram Compile(std::string_view Source, const DeclarationResolver& Resolve,
                        const GlobalDeclarations& HostGlobals)
{
    return CompileUnit(Source, Resolve, {}, HostGlobals);
}

CompiledProgram CompileWithSyntax(std::string_view Source, std::string_view GrammarConfig,
                                  const DeclarationResolver& Resolve, const GlobalDeclarations& HostGlobals)
{
    if (GrammarConfig.empty())
        return CompileUnit(Source, Resolve, {}, HostGlobals);
#if FEATHER_ENABLE_CUSTOM_SYNTAX
    auto Unit = ParseWithSyntaxConfig(Source, GrammarConfig);
    return CompileParsedUnit(std::move(Unit), Resolve, {}, HostGlobals);
#else
    (void)Source;
    (void)Resolve;
    (void)HostGlobals;
    throw std::runtime_error("custom syntax frontend is disabled in this build");
#endif
}

// 编译原生模块声明文件：校验首行 `// Feather native <32位十六进制GUID>` 头并按声明模式编译。
CompiledProgram CompileNativeDeclarations(std::string_view Source)
{
    constexpr std::string_view Prefix = "// Feather native ";
    if (!Source.starts_with(Prefix))
        throw std::invalid_argument("missing native declaration header");
    const auto Line = Source.substr(Prefix.size(), Source.find_first_of("\r\n") - Prefix.size());
    NativeModuleGuid Guid{};
    if (Line.size() != Guid.Bytes.size() * 2)
        throw std::invalid_argument("invalid native module GUID");
    for (std::size_t I = 0; I < Guid.Bytes.size(); ++I)
    {
        const char* Begin = Line.data() + I * 2;
        auto End = std::from_chars(Begin, Begin + 2, Guid.Bytes[I], 16);
        if (End.ec != std::errc{} || End.ptr != Begin + 2)
            throw std::invalid_argument("invalid native module GUID");
    }
    return CompileUnit(Source, {}, Guid, {});
}

namespace
{

DiagnosticItem ParseDiagnosticMessage(const std::string& Raw)
{
    DiagnosticItem Item;
    Item.Message = Raw;
    constexpr std::string_view Prefix = "source byte ";
    if (!Raw.starts_with(Prefix))
        return Item;
    std::size_t P = Prefix.size();
    std::size_t Off = 0;
    auto R1 = std::from_chars(Raw.data() + P, Raw.data() + Raw.size(), Off);
    if (R1.ec != std::errc{})
        return Item;
    Item.Offset = Off;
    P = static_cast<std::size_t>(R1.ptr - Raw.data());
    if (P + 2 < Raw.size() && Raw[P] == ' ' && Raw[P + 1] == '(')
    {
        P += 2;
        std::size_t Ln = 1, Col = 1;
        auto R2 = std::from_chars(Raw.data() + P, Raw.data() + Raw.size(), Ln);
        if (R2.ec == std::errc{} && R2.ptr < Raw.data() + Raw.size() && *R2.ptr == ':')
        {
            auto R3 = std::from_chars(R2.ptr + 1, Raw.data() + Raw.size(), Col);
            if (R3.ec == std::errc{})
            {
                Item.Line = Ln;
                Item.Column = Col;
                std::size_t Close = Raw.find("): ", static_cast<std::size_t>(R3.ptr - Raw.data()));
                if (Close != std::string::npos)
                    Item.Message = Raw.substr(Close + 3);
            }
        }
    }
    return Item;
}

void ScanNativeSemanticTokens(std::string_view Source, std::vector<SemanticToken>& OutTokens,
                              std::vector<std::string>& OutKeywords, std::vector<std::string>& OutTypes)
{
    static const std::unordered_set<std::string_view> Keywords = {
        "def",      "var",       "export",   "return",   "if",       "else",     "while",  "for",
        "select",   "out",       "case",     "default",  "break",    "continue", "null",   "true",
        "false",    "class",     "interface","extend",   "implement","this",     "super",  "public",
        "protected","private",   "override", "static",   "as",       "is",       "import", "from",
        "try",      "catch",     "finally",  "throw",    "declare",  "byref",    "enum",   "typedef"
    };
    static const std::unordered_set<std::string_view> BuiltinTypes = {
        "number", "string", "bool", "byte", "void", "dynamic", "object", "Array", "ByteBuffer", "Error"
    };
    for (auto K : Keywords) OutKeywords.emplace_back(K);
    std::sort(OutKeywords.begin(), OutKeywords.end());
    for (auto T : BuiltinTypes) OutTypes.emplace_back(T);
    std::sort(OutTypes.begin(), OutTypes.end());

    std::size_t Pos = 0, Line = 1, Col = 1;
    auto Advance = [&](std::size_t N = 1)
    {
        for (std::size_t I = 0; I < N && Pos < Source.size(); ++I)
        {
            if (Source[Pos++] == '\n') { ++Line; Col = 1; }
            else ++Col;
        }
    };
    bool PrevDot = false;
    while (Pos < Source.size())
    {
        char C = Source[Pos];
        if (C == ' ' || C == '\t' || C == '\r' || C == '\n')
        {
            Advance();
            continue;
        }
        if (Source.substr(Pos).starts_with("//"))
        {
            std::size_t Ln = Line, Cl = Col, Start = Pos;
            while (Pos < Source.size() && Source[Pos] != '\r' && Source[Pos] != '\n')
                Advance();
            OutTokens.push_back(SemanticToken{Ln, Cl, Pos - Start, SemanticTokenKind::Comment});
            PrevDot = false;
            continue;
        }
        if (Source.substr(Pos).starts_with("/*"))
        {
            std::size_t SegLn = Line, SegCl = Col, SegStart = Pos;
            Advance(2);
            while (Pos < Source.size() && !Source.substr(Pos).starts_with("*/"))
            {
                if (Source[Pos] == '\n')
                {
                    std::size_t Len = Pos - SegStart;
                    if (Len > 0 && Source[Pos - 1] == '\r') --Len;
                    if (Len > 0)
                        OutTokens.push_back(SemanticToken{SegLn, SegCl, Len, SemanticTokenKind::Comment});
                    Advance();
                    SegLn = Line; SegCl = Col; SegStart = Pos;
                }
                else Advance();
            }
            if (Source.substr(Pos).starts_with("*/")) Advance(2);
            if (Pos > SegStart)
                OutTokens.push_back(SemanticToken{SegLn, SegCl, Pos - SegStart, SemanticTokenKind::Comment});
            PrevDot = false;
            continue;
        }
        if (C == '"')
        {
            std::size_t Ln = Line, Cl = Col, Start = Pos;
            Advance();
            while (Pos < Source.size() && Source[Pos] != '\r' && Source[Pos] != '\n')
            {
                if (Source[Pos] == '"') { Advance(); break; }
                if (Source[Pos] == '\\' && Pos + 1 < Source.size()) Advance(2);
                else Advance();
            }
            OutTokens.push_back(SemanticToken{Ln, Cl, Pos - Start, SemanticTokenKind::String});
            PrevDot = false;
            continue;
        }
        if (C >= '0' && C <= '9')
        {
            std::size_t Ln = Line, Cl = Col, Start = Pos;
            while (Pos < Source.size() && ((Source[Pos] >= '0' && Source[Pos] <= '9') || Source[Pos] == '.'))
                Advance();
            OutTokens.push_back(SemanticToken{Ln, Cl, Pos - Start, SemanticTokenKind::Number});
            PrevDot = false;
            continue;
        }
        unsigned char UC = static_cast<unsigned char>(C);
        if ((UC >= 'A' && UC <= 'Z') || (UC >= 'a' && UC <= 'z') || UC == '_')
        {
            std::size_t Ln = Line, Cl = Col, Start = Pos;
            while (Pos < Source.size())
            {
                unsigned char U = static_cast<unsigned char>(Source[Pos]);
                if ((U >= 'A' && U <= 'Z') || (U >= 'a' && U <= 'z') || (U >= '0' && U <= '9') || U == '_')
                    Advance();
                else break;
            }
            std::string_view Text = Source.substr(Start, Pos - Start);
            SemanticTokenKind Kind = SemanticTokenKind::Variable;
            if (PrevDot) Kind = SemanticTokenKind::Property;
            else if (BuiltinTypes.contains(Text)) Kind = SemanticTokenKind::Type;
            else if (Keywords.contains(Text)) Kind = SemanticTokenKind::Keyword;
            else
            {
                std::size_t Look = Pos;
                while (Look < Source.size() && (Source[Look] == ' ' || Source[Look] == '\t')) ++Look;
                if (Look < Source.size() && Source[Look] == '(') Kind = SemanticTokenKind::Function;
            }
            OutTokens.push_back(SemanticToken{Ln, Cl, Pos - Start, Kind});
            PrevDot = false;
            continue;
        }
        PrevDot = (C == '.');
        Advance();
    }
}

std::string FormatFunctionSignature(const FunctionAst& F)
{
    std::string Sig = F.Name + "(";
    for (std::size_t I = 0; I < F.Parameters.size(); ++I)
    {
        if (I > 0) Sig += ", ";
        if (F.ReferenceParameters.contains(F.Parameters[I])) Sig += "byref ";
        Sig += F.Parameters[I];
        if (I < F.ParameterTypes.size() && !F.ParameterTypes[I].empty())
            Sig += ": " + F.ParameterTypes[I];
        if (I < F.Defaults.size() && F.Defaults[I].has_value())
            Sig += " = ...";
    }
    Sig += ")";
    if (!F.ReturnType.empty())
        Sig += ": " + F.ReturnType;
    return Sig;
}

void CollectLocalVars(const Node& N, std::size_t ScopeStart, std::size_t ScopeEnd, std::vector<SymbolEntry>& Out)
{
    if (N.Kind == NodeKind::Var)
    {
        SymbolEntry S;
        S.Name = N.Name;
        S.Kind = "variable";
        S.Type = N.Type;
        S.ExplicitType = !N.Type.empty();
        S.Detail = "var " + N.Name + (N.Type.empty() ? "" : (": " + N.Type));
        S.Offset = N.At.Offset;
        S.Line = N.At.Line;
        S.Column = N.At.Column;
        S.Length = N.Name.size();
        S.ScopeStart = ScopeStart;
        S.ScopeEnd = ScopeEnd;
        S.IsLocal = true;
        Out.push_back(std::move(S));
    }
    for (const auto& Child : N.Children)
        if (Child)
            CollectLocalVars(*Child, ScopeStart, ScopeEnd, Out);
}

std::size_t FindMaxOffset(const Node& N)
{
    std::size_t Max = N.At.Offset + N.At.Text.size();
    for (const auto& C : N.Children)
        if (C) Max = std::max(Max, FindMaxOffset(*C));
    return Max;
}

void ExtractAstSymbols(const ProgramAst& Ast, std::size_t SourceLen, std::vector<SymbolEntry>& Out)
{
    for (const auto& [Tok, Target] : Ast.Aliases)
    {
        SymbolEntry S;
        S.Name = Tok.Text;
        S.Kind = "typealias";
        S.Type = Target;
        S.Detail = "typedef " + Tok.Text + " = " + Target;
        S.Offset = Tok.Offset;
        S.Line = Tok.Line;
        S.Column = Tok.Column;
        S.Length = Tok.Text.size();
        Out.push_back(std::move(S));
    }
    for (const auto& [Tok, Layout] : Ast.Enums)
    {
        SymbolEntry S;
        S.Name = Layout.Name;
        S.Kind = "enum";
        S.Type = Layout.Name;
        S.Detail = "enum " + Layout.Name;
        S.Offset = Tok.Offset;
        S.Line = Tok.Line;
        S.Column = Tok.Column;
        S.Length = Tok.Text.size();
        Out.push_back(std::move(S));
        for (const auto& E : Layout.Entries)
        {
            SymbolEntry M;
            M.Name = E.Name;
            M.Kind = "field";
            M.Owner = Layout.Name;
            M.Type = Layout.Name;
            M.Detail = Layout.Name + "." + E.Name + " = " + std::to_string(E.Value);
            M.Offset = Tok.Offset;
            M.Line = Tok.Line;
            M.Column = Tok.Column;
            M.Length = E.Name.size();
            M.Static = true;
            Out.push_back(std::move(M));
        }
    }
    for (const auto& C : Ast.Classes)
    {
        SymbolEntry S;
        S.Name = C.At.Text;
        S.Kind = C.Interface ? "interface" : "class";
        S.Type = C.At.Text;
        S.Detail = (C.Interface ? "interface " : "class ") + C.At.Text;
        if (!C.TypeParameters.empty())
        {
            S.Detail += "<";
            for (std::size_t I = 0; I < C.TypeParameters.size(); ++I)
                S.Detail += (I ? ", " : "") + C.TypeParameters[I];
            S.Detail += ">";
        }
        S.Offset = C.At.Offset;
        S.Line = C.At.Line;
        S.Column = C.At.Column;
        S.Length = C.At.Text.size();
        Out.push_back(std::move(S));

        for (const auto& F : C.Fields)
        {
            if (!F) continue;
            SymbolEntry FE;
            FE.Name = F->Name;
            FE.Kind = "field";
            FE.Owner = C.At.Text;
            FE.Type = F->Type;
            FE.Detail = C.At.Text + "." + F->Name + (F->Type.empty() ? "" : (": " + F->Type));
            FE.Offset = F->At.Offset;
            FE.Line = F->At.Line;
            FE.Column = F->At.Column;
            FE.Length = F->Name.size();
            Out.push_back(std::move(FE));
        }
        for (const auto& M : C.Methods)
        {
            SymbolEntry ME;
            ME.Name = M.Name;
            ME.Kind = "method";
            ME.Owner = C.At.Text;
            ME.Type = M.ReturnType;
            ME.Detail = FormatFunctionSignature(M);
            ME.Offset = M.At.Offset;
            ME.Line = M.At.Line;
            ME.Column = M.At.Column;
            ME.Length = M.Name.size();
            ME.Static = M.Static;
            for (std::size_t I = 0; I < M.Parameters.size(); ++I)
            {
                SymbolParam P;
                P.Name = M.Parameters[I];
                if (I < M.ParameterTypes.size()) P.Type = M.ParameterTypes[I];
                P.ByRef = M.ReferenceParameters.contains(P.Name);
                P.HasDefault = (I < M.Defaults.size() && M.Defaults[I].has_value());
                ME.Params.push_back(std::move(P));
            }
            Out.push_back(std::move(ME));
            if (M.Body)
            {
                std::size_t EndOff = std::max(M.At.Offset + M.Name.size(), FindMaxOffset(*M.Body) + 512);
                for (std::size_t I = 0; I < M.Parameters.size(); ++I)
                {
                    SymbolEntry PE;
                    PE.Name = M.Parameters[I];
                    PE.Kind = "parameter";
                    PE.Type = (I < M.ParameterTypes.size()) ? M.ParameterTypes[I] : "";
                    PE.Detail = "param " + PE.Name + (PE.Type.empty() ? "" : (": " + PE.Type));
                    PE.Offset = M.At.Offset;
                    PE.Line = M.At.Line;
                    PE.Column = M.At.Column;
                    PE.Length = PE.Name.size();
                    PE.ScopeStart = M.At.Offset;
                    PE.ScopeEnd = std::min(SourceLen, EndOff);
                    PE.IsLocal = true;
                    Out.push_back(std::move(PE));
                }
                CollectLocalVars(*M.Body, M.At.Offset, std::min(SourceLen, EndOff), Out);
            }
        }
    }
    for (const auto& F : Ast.Functions)
    {
        SymbolEntry FE;
        FE.Name = F.Name;
        FE.Kind = "function";
        FE.Type = F.ReturnType;
        FE.Detail = FormatFunctionSignature(F);
        FE.Offset = F.At.Offset;
        FE.Line = F.At.Line;
        FE.Column = F.At.Column;
        FE.Length = F.Name.size();
        for (std::size_t I = 0; I < F.Parameters.size(); ++I)
        {
            SymbolParam P;
            P.Name = F.Parameters[I];
            if (I < F.ParameterTypes.size()) P.Type = F.ParameterTypes[I];
            P.ByRef = F.ReferenceParameters.contains(P.Name);
            P.HasDefault = (I < F.Defaults.size() && F.Defaults[I].has_value());
            FE.Params.push_back(std::move(P));
        }
        Out.push_back(std::move(FE));
        if (F.Body)
        {
            std::size_t EndOff = std::max(F.At.Offset + F.Name.size(), FindMaxOffset(*F.Body) + 512);
            for (std::size_t I = 0; I < F.Parameters.size(); ++I)
            {
                SymbolEntry PE;
                PE.Name = F.Parameters[I];
                PE.Kind = "parameter";
                PE.Type = (I < F.ParameterTypes.size()) ? F.ParameterTypes[I] : "";
                PE.Detail = "param " + PE.Name + (PE.Type.empty() ? "" : (": " + PE.Type));
                PE.Offset = F.At.Offset;
                PE.Line = F.At.Line;
                PE.Column = F.At.Column;
                PE.Length = PE.Name.size();
                PE.ScopeStart = F.At.Offset;
                PE.ScopeEnd = std::min(SourceLen, EndOff);
                PE.IsLocal = true;
                Out.push_back(std::move(PE));
            }
            CollectLocalVars(*F.Body, F.At.Offset, std::min(SourceLen, EndOff), Out);
        }
    }
    for (const auto& Stmt : Ast.Statements)
    {
        if (!Stmt || Stmt->Kind != NodeKind::Var)
            continue;
        SymbolEntry VE;
        VE.Name = Stmt->Name;
        VE.Offset = Stmt->At.Offset;
        VE.Line = Stmt->At.Line;
        VE.Column = Stmt->At.Column;
        VE.Length = Stmt->Name.size();
        if (!Stmt->Children.empty() && Stmt->Children[0] && Stmt->Children[0]->Kind == NodeKind::Import)
        {
            VE.Kind = "import";
            VE.ImportSpec = Stmt->Children[0]->Name;
            VE.Type = "module:" + VE.ImportSpec;
            VE.Detail = "import " + VE.Name + " from \"" + VE.ImportSpec + "\"";
        }
        else
        {
            VE.Kind = "variable";
            VE.Type = Stmt->Type;
            VE.ExplicitType = !Stmt->Type.empty();
            VE.Detail = "var " + VE.Name + (VE.Type.empty() ? "" : (": " + VE.Type));
        }
        Out.push_back(std::move(VE));
    }
}

} // namespace

AnalysisResult AnalyzeSource(std::string_view Source, std::string_view GrammarConfig,
                             const DeclarationResolver& Resolve, const GlobalDeclarations& HostGlobals)
{
    AnalysisResult Result;
    // 1. 无论源码是否完整，先产出语义高亮 Token 与方言关键字/类型表
    try
    {
        if (GrammarConfig.empty())
        {
            ScanNativeSemanticTokens(Source, Result.Tokens, Result.Keywords, Result.Types);
        }
        else
        {
#if FEATHER_ENABLE_CUSTOM_SYNTAX
            ScanCustomSemanticTokens(Source, GrammarConfig, Result.Tokens, Result.Keywords, Result.Types);
#endif
        }
    }
    catch (const std::exception& E)
    {
        Result.Diagnostics.push_back(ParseDiagnosticMessage(E.what()));
        return Result;
    }

    // 2. 解析 AST 并提取基础符号表
    ParsedUnit Unit;
    try
    {
        if (GrammarConfig.empty())
        {
            auto Tokens = Lexer(Source).Scan();
            for (const auto& T : Tokens)
            {
                switch (T.Kind)
                {
                case TokenKind::QuickHash: Unit.QuickHandlers.emplace_back("__quick_operator_hash"); break;
                case TokenKind::QuickDollar: Unit.QuickHandlers.emplace_back("__quick_operator_dollar"); break;
                case TokenKind::QuickAmpersand: Unit.QuickHandlers.emplace_back("__quick_operator_ampersand"); break;
                case TokenKind::QuickRightAngle: Unit.QuickHandlers.emplace_back("__quick_operator_right_angle_bucket"); break;
                default: break;
                }
            }
            Unit.Ast = Parser(std::move(Tokens), false).Parse();
        }
        else
        {
#if FEATHER_ENABLE_CUSTOM_SYNTAX
            Unit = ParseWithSyntaxConfig(Source, GrammarConfig);
#else
            throw std::runtime_error("custom syntax frontend is disabled in this build");
#endif
        }
    }
    catch (const std::exception& E)
    {
        Result.Diagnostics.push_back(ParseDiagnosticMessage(E.what()));
        return Result;
    }

    ExtractAstSymbols(Unit.Ast, Source.size(), Result.Symbols);

    // 3. 运行语义分析与类型推导，并回填推导出的函数返回类型/字段类型
    try
    {
        auto Compiled = CompileParsedUnit(std::move(Unit), Resolve, {}, HostGlobals);
        for (auto& S : Result.Symbols)
        {
            if (S.Kind == "function")
            {
                if (auto It = Compiled.Functions.find(S.Name); It != Compiled.Functions.end())
                {
                    const auto& Proto = *Compiled.Program->Constants[It->second].Function;
                    if (S.Type.empty() && !Proto.ReturnType.empty())
                    {
                        S.Type = Proto.ReturnType;
                        S.Detail += ": " + Proto.ReturnType;
                    }
                }
            }
        }
        Result.Program = std::move(Compiled);
        Result.Ok = true;
    }
    catch (const std::exception& E)
    {
        Result.Diagnostics.push_back(ParseDiagnosticMessage(E.what()));
    }
    return Result;
}

} // namespace Feather
