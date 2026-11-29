#include "../FunctionType.hpp"
#include <cmath>
#ifdef FEATHER_ENABLE_FFI
#include "../ForeignAbi.hpp"
#endif
#include <Feather/Compiler.hpp>
#include <Feather/Utf8.hpp>
#include "../FileModulePath.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cctype>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <utility>

namespace Feather {
namespace {

enum class TokenKind {
    End, Name, Number, String, Def, Var, Export, Return, If, Else, While, Break,
    Class, Interface, Extend, Implement, Static, Override, Colon, As, Dynamic, This,
    Import, Try, Catch, Throw, Declare, ByRef, Continue, Null,
    True, False, Byte, Object, LeftParen, RightParen, LeftBrace, RightBrace,
    LeftBracket, RightBracket, Comma, Dot, Semicolon, Assign, Equal, NotEqual,
    Arrow, TypeAlias, Less, Plus, Minus, Star, Slash, QuickHash, QuickDollar,
    QuickAmpersand, QuickRightAngle, At
};
struct Token {
    TokenKind Kind;
    std::string Text;
    std::size_t Offset;
    std::size_t Line;
    std::size_t Column;
};
[[noreturn]] void Fail(const Token& At, const std::string& Message) {
    throw std::runtime_error("source byte " + std::to_string(At.Offset) + " (" +
        std::to_string(At.Line) + ":" + std::to_string(At.Column) + "): " + Message);
}
class DepthGuard {
public:
    DepthGuard(std::size_t& Depth, const Token& At) : Depth(Depth) {
        if (++Depth > 256) Fail(At, "source nesting limit exceeded");
    }
    ~DepthGuard() { --Depth; }
private:
    std::size_t& Depth;
};
bool Alpha(char C) { return (C >= 'a' && C <= 'z') || (C >= 'A' && C <= 'Z') || C == '_'; }
bool Digit(char C) { return C >= '0' && C <= '9'; }

class Lexer {
public:
    explicit Lexer(std::string_view Input) : Input(Input) {}
    std::vector<Token> Scan() {
        if (auto Invalid = InvalidUtf8(Input)) {
            Token At{TokenKind::End, {}, *Invalid, 1, 1};
            for (std::size_t I = 0; I < *Invalid; ++I) {
                if (Input[I] == '\n') { ++At.Line; At.Column = 1; }
                else ++At.Column;
            }
            Fail(At, "invalid UTF-8 source");
        }
        std::vector<Token> Output;
        bool AtLineStart = true;
        while (Position < Input.size()) {
            char C = Input[Position];
            if (C == ' ' || C == '\t' || C == '\r' || C == '\n') {
                if (C == '\n') AtLineStart = true;
                Advance(); continue;
            }
            if (C == '/' && Position + 1 < Input.size() && Input[Position + 1] == '/') {
                while (Position < Input.size() && Input[Position] != '\n') Advance();
                continue;
            }
            Token Start{TokenKind::End, {}, Position, Line, Column};
            if (AtLineStart && (C == '#' || C == '$' || C == '&' || C == '>')) {
                Start.Kind = C == '#' ? TokenKind::QuickHash :
                             C == '$' ? TokenKind::QuickDollar :
                             C == '&' ? TokenKind::QuickAmpersand : TokenKind::QuickRightAngle;
                Advance();
                while (Position < Input.size() && Input[Position] != '\n' && Input[Position] != '\r') {
                    if (Input[Position] == '\\' && Position + 2 < Input.size() &&
                        Input[Position + 1] == '/' && Input[Position + 2] == '/') {
                        Start.Text += "//";
                        Advance(); Advance(); Advance();
                    } else if (Input[Position] == '/' && Position + 1 < Input.size() &&
                               Input[Position + 1] == '/') break;
                    else { Start.Text += Input[Position]; Advance(); }
                }
                while (!Start.Text.empty() && (Start.Text.back() == ' ' || Start.Text.back() == '\t'))
                    Start.Text.pop_back();
                Output.push_back(std::move(Start));
                AtLineStart = false;
                continue;
            }
            if (Alpha(C)) {
                std::size_t Begin = Position;
                do { Advance(); } while (Position < Input.size() && (Alpha(Input[Position]) || Digit(Input[Position])));
                Start.Text = std::string(Input.substr(Begin, Position - Begin));
                static const std::unordered_map<std::string, TokenKind> Keywords{
                    {"class", TokenKind::Class}, {"interface", TokenKind::Interface}, {"this", TokenKind::This}, {"dynamic", TokenKind::Dynamic},
                    {"extend", TokenKind::Extend}, {"implement", TokenKind::Implement},
                    {"static", TokenKind::Static}, {"override", TokenKind::Override}, {"as", TokenKind::As},
                    {"type", TokenKind::TypeAlias}, {"declare", TokenKind::Declare}, {"byref", TokenKind::ByRef},
                    {"def", TokenKind::Def}, {"var", TokenKind::Var},
                    {"import", TokenKind::Import}, {"export", TokenKind::Export}, {"return", TokenKind::Return},
                    {"try", TokenKind::Try}, {"catch", TokenKind::Catch}, {"throw", TokenKind::Throw},
                    {"if", TokenKind::If}, {"else", TokenKind::Else}, {"while", TokenKind::While},
                    {"break", TokenKind::Break}, {"continue", TokenKind::Continue},
                    {"null", TokenKind::Null}, {"true", TokenKind::True}, {"false", TokenKind::False},
                    {"object", TokenKind::Object}, {"byte", TokenKind::Byte}};
                auto Found = Keywords.find(Start.Text);
                Start.Kind = Found == Keywords.end() ? TokenKind::Name : Found->second;
            } else if (Digit(C)) {
                std::size_t Begin = Position;
                do { Advance(); } while (Position < Input.size() && Digit(Input[Position]));
                if (Position < Input.size() && Input[Position] == '.') {
                    if (Position + 1 < Input.size() && Digit(Input[Position + 1])) {
                        Advance();
                        do { Advance(); } while (Position < Input.size() && Digit(Input[Position]));
                    }
                }
                if (Position < Input.size() && (Input[Position] == 'e' || Input[Position] == 'E')) {
                    Advance();
                    if (Position < Input.size() && (Input[Position] == '+' || Input[Position] == '-')) Advance();
                    if (Position == Input.size() || !Digit(Input[Position])) Fail(Start, "invalid number exponent");
                    do { Advance(); } while (Position < Input.size() && Digit(Input[Position]));
                }
                Start.Kind = TokenKind::Number;
                Start.Text = std::string(Input.substr(Begin, Position - Begin));
            } else if (C == '"') {
                Advance();
                Start.Kind = TokenKind::String;
                bool Closed = false;
                while (Position < Input.size()) {
                    C = Input[Position];
                    if (C == '"') { Advance(); Closed = true; break; }
                    if (C == '\n' || C == '\r') Fail(Start, "newline in string");
                    if (C == '\\') {
                        Advance();
                        if (Position == Input.size()) Fail(Start, "unterminated escape");
                        switch (Input[Position]) {
                        case '\\': Start.Text += '\\'; break;
                        case '"': Start.Text += '"'; break;
                        case 'n': Start.Text += '\n'; break;
                        case 'r': Start.Text += '\r'; break;
                        case 't': Start.Text += '\t'; break;
                        default: Fail(Start, "invalid string escape");
                        }
                    } else Start.Text += C;
                    Advance();
                }
                if (!Closed) Fail(Start, "unterminated string");
                try { ValidateUtf8(Start.Text); }
                catch (const std::exception&) { Fail(Start, "invalid UTF-8 string"); }
            } else {
                Advance();
                switch (C) {
                case ':': Start.Kind = TokenKind::Colon; break;
                case '@': Start.Kind = TokenKind::At; break;
                case '(': Start.Kind = TokenKind::LeftParen; break;
                case ')': Start.Kind = TokenKind::RightParen; break;
                case '{': Start.Kind = TokenKind::LeftBrace; break;
                case '}': Start.Kind = TokenKind::RightBrace; break;
                case '[': Start.Kind = TokenKind::LeftBracket; break;
                case ']': Start.Kind = TokenKind::RightBracket; break;
                case ',': Start.Kind = TokenKind::Comma; break;
                case '.': Start.Kind = TokenKind::Dot; break;
                case ';': Start.Kind = TokenKind::Semicolon; break;
                case '<': Start.Kind = TokenKind::Less; break;
                case '+': Start.Kind = TokenKind::Plus; break;
                case '-':
                    if (Position < Input.size() && Input[Position] == '>') { Advance(); Start.Kind = TokenKind::Arrow; }
                    else Start.Kind = TokenKind::Minus;
                    break;
                case '*': Start.Kind = TokenKind::Star; break;
                case '/': Start.Kind = TokenKind::Slash; break;
                case '=':
                    if (Position < Input.size() && Input[Position] == '=') { Advance(); Start.Kind = TokenKind::Equal; }
                    else Start.Kind = TokenKind::Assign;
                    break;
                case '!':
                    if (Position < Input.size() && Input[Position] == '=') {
                        Advance(); Start.Kind = TokenKind::NotEqual;
                    } else Fail(Start, "expected '=' after '!'");
                    break;
                default: Fail(Start, "unexpected character");
                }
            }
            Output.push_back(std::move(Start));
            AtLineStart = false;
        }
        Output.push_back({TokenKind::End, {}, Position, Line, Column});
        return Output;
    }
private:
    void Advance() {
        if (Input[Position++] == '\n') { ++Line; Column = 1; }
        else ++Column;
    }
    std::string_view Input;
    std::size_t Position = 0, Line = 1, Column = 1;
};

struct FunctionAst;
enum class NodeKind { Import, AnonymousFunction, Literal, Name, Byte, Object, Member, Call, Construct, VirtualCall, Cast, ForeignFunction, FunctionRef, MethodRef, Unary, Binary, Assign,
    Try, Throw, MakeError, Var, Return, If, While, Break, Continue, Block, Expression };
struct Node {
    NodeKind Kind;
    Token At;
    std::string Name;
    std::unique_ptr<FunctionAst> Function;
    Value Literal;
    bool ByRef = false, CheckedRef = false;
    std::string Type, RequiredType;
    std::uint32_t Index = 0;
    TokenKind Operator = TokenKind::End;
    std::vector<std::unique_ptr<Node>> Children;
};
using NodePtr = std::unique_ptr<Node>;
NodePtr Make(NodeKind Kind, const Token& At) {
    auto Result = std::make_unique<Node>(); Result->Kind = Kind; Result->At = At; return Result;
}
struct FunctionAst {
    Token At;
    std::string Name;
    std::vector<std::string> Parameters;
    std::vector<std::optional<Value>> Defaults;
    NodePtr Body;
    std::vector<std::string> ParameterTypes;
    std::string ReturnType;
    std::string RestType;
    std::string ForeignSignature;
    std::vector<std::string> AbiParameters;
    std::unordered_set<std::string> ReferenceParameters;
    bool NativeParameters = false;
    bool Static = false, Override = false;
};
struct ClassAst {
    ClassAst() = default;
    ClassAst(ClassAst&&) = default;
    ClassAst(const ClassAst&) = delete;
    Token At;
    bool Interface = false;
    std::optional<NativeModuleGuid> NativeModule;
    std::string Alias, ImportedName;
    std::string DefinitionPath, DefinitionName;
    std::uint64_t Fingerprint = 0;
    std::vector<std::string> ImportedSupers;
    std::map<std::string, std::uint32_t> ImportedBodies;
    std::string Parent;
    std::vector<std::string> Interfaces;
    std::vector<FunctionAst> Methods;
    std::vector<NodePtr> Fields;
};
struct ProgramAst {
    std::vector<std::pair<Token, std::string>> Aliases;
    std::vector<Token> QualifiedTypeReferences;
    std::vector<ClassAst> Classes;
    std::vector<FunctionAst> Functions;
    std::vector<NodePtr> Statements;
    std::vector<std::string> Exports;
};

class Parser {
public:
    explicit Parser(std::vector<Token> Tokens, bool Declarations) : Tokens(std::move(Tokens)), Declarations(Declarations) {}
    bool Declarations;
    ProgramAst Parse() {
        ProgramAst Result;
        // Index declarations first so annotations can precede their aliases.
        for (std::size_t I = 0; I + 3 < Tokens.size(); ++I)
            if (Tokens[I].Kind == TokenKind::TypeAlias && Tokens[I + 1].Kind == TokenKind::Name &&
                Tokens[I + 2].Kind == TokenKind::Assign)
                AliasPositions.emplace(Tokens[I + 1].Text, I + 3);
#ifdef FEATHER_ENABLE_FFI
        for (std::size_t I = 0; I + 4 < Tokens.size(); ++I) {
            if (Tokens[I].Kind != TokenKind::Declare || Tokens[I+1].Kind != TokenKind::Def ||
                Tokens[I+2].Kind != TokenKind::Name || Tokens[I+3].Kind != TokenKind::LeftParen) continue;
            auto End = I + 4;
            while (End < Tokens.size() && (Tokens[End].Kind == TokenKind::Name || Tokens[End].Kind == TokenKind::ByRef ||
                   Tokens[End].Kind == TokenKind::Colon || Tokens[End].Kind == TokenKind::Comma)) ++End;
            if (End + 3 >= Tokens.size() || Tokens[End].Kind != TokenKind::RightParen ||
                Tokens[End+1].Kind != TokenKind::Colon || Tokens[End+3].Kind != TokenKind::Semicolon) continue;
            Position = I + 3;
            auto F = ParseForeign(Tokens[I], Tokens[I+2].Text);
            if (Foreign::Lookup(F.Name) || F.Name == "number" || F.Name == "bool" || F.Name == "string")
                Fail(Tokens[I+2], "reserved callback type name");
            CallbackTypes.emplace(F.Name, F.ForeignSignature);
            I = Position - 1;
        }
        Position = 0;
#endif
        std::unordered_set<std::string> Declared;
        while (!Check(TokenKind::End)) {
            bool Exported = Match(TokenKind::Export);
            if (Match(TokenKind::Import)) {
                const auto At = Previous();
                if (Exported) Fail(At, "cannot export an import binding");
                auto Alias = Expect(TokenKind::Name, "expected module identifier");
                if (!Declared.insert(Alias.Text).second) Fail(Alias, "duplicate global declaration");
                auto Path = Alias;
                if (!Check(TokenKind::Semicolon)) {
                    if (Expect(TokenKind::Name, "expected from or ';'").Text != "from") Fail(Previous(), "expected from");
                    Path = Expect(TokenKind::String, "expected literal module specifier");
                }
                if (Path.Text.empty() || Path.Text.find('\0') != std::string::npos) Fail(Path, "invalid module specifier");
                Expect(TokenKind::Semicolon, "expected ';'");
                auto Binding = Make(NodeKind::Var, Alias);
                Binding->Name = Alias.Text;
                auto Import = Make(NodeKind::Import, At);
                Import->Name = Path.Text;
                Binding->Children.push_back(std::move(Import));
                Result.Statements.push_back(std::move(Binding));
            } else if (Match(TokenKind::TypeAlias)) {
                if (Exported) Fail(Previous(), "type aliases are local to the module");
                auto Name = Expect(TokenKind::Name, "expected alias name");
                if (!Declared.insert(Name.Text).second || Name.Text == "number" || Name.Text == "bool" ||
                    Name.Text == "void" || Name.Text == "string" || Name.Text == "pointer")
                    Fail(Name, "duplicate or reserved type alias");
                Expect(TokenKind::Assign, "expected '='");
                Result.Aliases.emplace_back(Name, TypeName());
                Expect(TokenKind::Semicolon, "expected ';'");
            } else if (Match(TokenKind::Class) || Match(TokenKind::Interface)) {
                auto Type = ParseClass(Previous().Kind == TokenKind::Interface);
                if (!Declared.insert(Type.At.Text).second) Fail(Type.At, "duplicate global declaration");
                if (Exported) Result.Exports.push_back(Type.At.Text);
                Result.Classes.push_back(std::move(Type));
            } else if (Check(TokenKind::Declare) || Check(TokenKind::Def)) {
                bool Foreign = Match(TokenKind::Declare);
                Expect(TokenKind::Def, "expected def");
                auto At = Previous();
                auto Name = Expect(TokenKind::Name, "expected function name").Text;
                auto Function = Foreign ? ParseForeign(At, std::move(Name)) : ParseFunction(At, std::move(Name));
                if (!Declared.insert(Function.Name).second) Fail(Function.At, "duplicate global declaration");
                if (!Function.Body && Foreign) {
                    if (Exported) Fail(At, "callback type names are local to the module");
                    auto Alias = At;
                    Alias.Text = Function.Name;
                    Result.Aliases.emplace_back(Alias, Function.ForeignSignature);
                    continue;
                }
                if (Exported) Result.Exports.push_back(Function.Name);
                Result.Functions.push_back(std::move(Function));
            } else {
                if (Exported && !Check(TokenKind::Var))
                    Fail(Peek(), "export requires a top-level var or def declaration");
                auto Statement = ParseStatement();
                if (Statement->Kind == NodeKind::Var && !Declared.insert(Statement->Name).second)
                    Fail(Statement->At, "duplicate global declaration");
                if (Exported) Result.Exports.push_back(Statement->Name);
                Result.Statements.push_back(std::move(Statement));
            }
        }
        Result.QualifiedTypeReferences = std::move(QualifiedTypeReferences);
        return Result;
    }
private:
    const Token& Peek() const { return Tokens[Position]; }
    const Token& Previous() const { return Tokens[Position - 1]; }
    bool Check(TokenKind Kind) const { return Peek().Kind == Kind; }
    bool Match(TokenKind Kind) { if (!Check(Kind)) return false; ++Position; return true; }
    Token Expect(TokenKind Kind, const char* Message) {
        if (!Check(Kind)) Fail(Peek(), Message);
        return Tokens[Position++];
    }
    std::unordered_map<std::string, std::size_t> AliasPositions;
    std::unordered_map<std::string, std::string> ExpandedAliases;
    std::unordered_set<std::string> Expanding;
    std::unordered_map<std::string, std::string> CallbackTypes;
    std::string TypeName() {
        DepthGuard Guard(Depth, Peek());
        if (Match(TokenKind::LeftParen)) {
            FunctionType F;
            std::unordered_set<std::string> Names;
            std::size_t Length = 0;
            if (!Check(TokenKind::RightParen)) do {
                bool Ref = Match(TokenKind::ByRef);
                if (Check(TokenKind::Name) && Tokens[Position + 1].Kind == TokenKind::Colon) {
                    if (!Names.insert(Peek().Text).second) Fail(Peek(), "duplicate parameter name");
                    Position += 2;
                }
                auto Parameter = TypeName();
                Length += Parameter.size() + 7;
                if (Length > 65536) Fail(Peek(), "function type too large");
                F.Parameters.push_back((Ref ? "byref " : "") + Parameter);
            } while (Match(TokenKind::Comma));
            Expect(TokenKind::RightParen, "expected ')'");
            Expect(TokenKind::Arrow, "expected '->' in function type");
            F.Result = TypeName();
            if (Length + F.Result.size() > 65536) Fail(Peek(), "function type too large");
            return F.Text();
        }
        if (Match(TokenKind::Byte) || Match(TokenKind::Dynamic)) return Previous().Text;
        auto Name = Expect(TokenKind::Name, "expected type name");
        if (Match(TokenKind::Dot)) {
            Name.Text += "." + Expect(TokenKind::Name, "expected qualified type name").Text;
            QualifiedTypeReferences.push_back(Name);
        } else if (auto It = AliasPositions.find(Name.Text); It != AliasPositions.end()) {
            if (auto Cached = ExpandedAliases.find(Name.Text); Cached != ExpandedAliases.end()) return Cached->second;
            if (!Expanding.insert(Name.Text).second) Fail(Name, "cyclic type alias");
            auto Saved = Position; Position = It->second;
            auto Type = TypeName(); Position = Saved;
            Expanding.erase(Name.Text); ExpandedAliases.emplace(Name.Text, Type);
            return Type;
        }
        if (auto It = CallbackTypes.find(Name.Text); It != CallbackTypes.end()) return It->second;
        return Name.Text;
    }
    ClassAst ParseClass(bool Interface) {
        ClassAst Type;
        Type.Interface = Interface;
        Type.At = Expect(TokenKind::Name, "expected type name");
        if (!Interface && Match(TokenKind::Extend)) Type.Parent = TypeName();
        if (!Interface && Match(TokenKind::Implement)) {
            do { Type.Interfaces.push_back(TypeName()); } while (Match(TokenKind::Comma));
        }
        Expect(TokenKind::LeftBrace, "expected type body");
        std::unordered_set<std::string> Names;
        while (!Match(TokenKind::RightBrace)) {
            if (!Interface && Check(TokenKind::Var)) {
                auto Field = ParseStatement();
                if (!Names.insert(Field->Name).second) Fail(Field->At, "duplicate member");
                Type.Fields.push_back(std::move(Field));
                continue;
            }
            bool Static = !Interface && Match(TokenKind::Static);
            bool Override = !Interface && Match(TokenKind::Override);
            if (Static && Override) Fail(Previous(), "static method cannot override");
            Expect(TokenKind::Def, "expected method declaration");
            auto Name = Expect(TokenKind::Name, "expected method name");
            bool Meta = Name.Text == "meta" && Match(TokenKind::Colon);
            if (Meta) {
                auto Slot = Expect(TokenKind::Name, "expected metamethod name");
                if (Slot.Text != "index" && Slot.Text != "index_set" && Slot.Text != "call")
                    Fail(Slot, "unknown metamethod");
                if (Static) Fail(Slot, "metamethod must be an instance method");
                Name.Text += ":" + Slot.Text;
            }
            if (!Names.insert(Name.Text).second) Fail(Name, "duplicate member");
            FunctionAst Method;
            Method.At = Name; Method.Name = Name.Text;
            Method.Static = Static; Method.Override = Override;
            ParseParameters(Method);
            if (Match(TokenKind::Colon)) Method.ReturnType = TypeName();
            if (Meta && Name.Text != "meta:call") {
                bool Setter = Name.Text == "meta:index_set";
                if (Method.Parameters.size() != (Setter ? 2u : 1u) || !Method.ReferenceParameters.empty() ||
                    !Method.RestType.empty() || std::any_of(Method.Defaults.begin(), Method.Defaults.end(),
                        [](const auto& D) { return D.has_value(); }))
                    Fail(Name, "invalid index metamethod parameters");
                if (Setter && !Method.ReturnType.empty() && Method.ReturnType != "void")
                    Fail(Name, "meta:index_set must return void");
                if (!Setter && Method.ReturnType == "void") Fail(Name, "meta:index must return a value");
            }
            if (Interface) Expect(TokenKind::Semicolon, "expected ';' after interface method");
            else Method.Body = ParseBlock();
            Type.Methods.push_back(std::move(Method));
        }
        return Type;
    }
    Value ParseLiteral() {
        Token Item = Tokens[Position++];
        switch (Item.Kind) {
        case TokenKind::Minus: {
            if (!Check(TokenKind::Number)) Fail(Item, "expected numeric default");
            return Value::Number(-ParseLiteral().AsNumber());
        }
        case TokenKind::Byte: {
            Expect(TokenKind::LeftParen, "expected '(' after byte");
            if (!Check(TokenKind::Number)) Fail(Peek(), "byte default requires a numeric literal");
            auto Input = ParseLiteral();
            Expect(TokenKind::RightParen, "expected ')' after byte literal");
            try { return Value::Byte(Input.AsNumber()); }
            catch (const std::invalid_argument& Failure) { Fail(Item, Failure.what()); }
        }
        case TokenKind::Null: return {};
        case TokenKind::True: return Value::Bool(true);
        case TokenKind::False: return Value::Bool(false);
        case TokenKind::String: return Value::String(Item.Text);
        case TokenKind::Number: {
            double Number = 0;
            auto Result = std::from_chars(Item.Text.data(), Item.Text.data() + Item.Text.size(), Number);
            if (Result.ec != std::errc{} || Result.ptr != Item.Text.data() + Item.Text.size() ||
                !std::isfinite(Number)) Fail(Item, "number out of range");
            return Value::Number(Number);
        }
        default: Fail(Item, "expected literal");
        }
    }
    FunctionAst ParseForeign(const Token& At, std::string Name) {
#ifndef FEATHER_ENABLE_FFI
        Fail(At, "FFI is disabled in this build");
#else
        FunctionAst F; F.At = At; F.Name = Name;
        std::unordered_set<std::string> Names;
        Expect(TokenKind::LeftParen, "expected '('");
        if (!Check(TokenKind::RightParen)) do {
            bool Ref = Match(TokenKind::ByRef);
            auto T = Expect(TokenKind::Name, "expected ABI type or parameter name");
            std::string Param;
            if (Match(TokenKind::Colon)) {
                Param = T.Text;
                if (!Names.insert(Param).second) Fail(T, "duplicate parameter");
                T = Expect(TokenKind::Name, "expected ABI type");
            } else Param = "$" + std::to_string(F.Parameters.size());
            auto* Abi = Foreign::Lookup(T.Text);
            auto Callback = CallbackTypes.find(T.Text);
            if (Abi && (Abi->Base == Foreign::Kind::Void || (Ref && Abi->Script == "string")))
                Fail(T, "invalid foreign parameter type");
            if (!Abi && (Callback == CallbackTypes.end() || Ref)) Fail(T, "invalid foreign parameter type");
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
        if (!Result || Result->Script == "string") Fail(T, "invalid foreign return type");
        F.ReturnType = Result->Script;
        if (Match(TokenKind::Semicolon)) {
            F.ForeignSignature = "callback" + FunctionType{F.AbiParameters, T.Text}.Text();
            try { Foreign::CallbackAbi(F.ForeignSignature); }
            catch (const std::invalid_argument& E) { Fail(T, E.what()); }
            return F;
        }
        if (Expect(TokenKind::Name, "expected from").Text != "from") Fail(Previous(), "expected from");
        auto Lib = Expect(TokenKind::String, "expected library name");
        if (Lib.Text.empty() || Lib.Text.find('\0') != std::string::npos) Fail(Lib, "invalid library name");
        F.ForeignSignature = Lib.Text + '\0' + Name + '\0' + T.Text;
        for (const auto& P : F.AbiParameters) F.ForeignSignature += '\0' + P;
        if (Match(TokenKind::As)) F.Name = Expect(TokenKind::Name, "expected local function name").Text;
        Expect(TokenKind::Semicolon, "expected ';'");
        F.Body = Make(NodeKind::Block, At);
        return F;
#endif
    }
    FunctionAst ParseFunction(const Token& At, std::string Name) {
        FunctionAst Result; Result.At = At;
        Result.Name = std::move(Name);
        if (!Result.Name.empty() || Check(TokenKind::LeftParen)) ParseParameters(Result);
        if (Match(TokenKind::Colon)) Result.ReturnType = TypeName();
        Result.Body = ParseBlock();
        return Result;
    }
    void ParseParameters(FunctionAst& Result) {
        Expect(TokenKind::LeftParen, "expected '('");
        std::unordered_set<std::string> Names;
        bool SawDefault = false;
        if (!Check(TokenKind::RightParen)) do {
            if (Declarations && Match(TokenKind::Dot)) {
                Expect(TokenKind::Dot, "expected ...");
                Expect(TokenKind::Dot, "expected ...");
                auto Rest = Expect(TokenKind::Name, "expected rest parameter name");
                if (Names.contains(Rest.Text)) Fail(Rest, "duplicate rest parameter");
                Expect(TokenKind::Colon, "expected rest parameter type");
                Result.RestType = TypeName();
                break;
            }
            bool Ref = Match(TokenKind::ByRef);
            auto Parameter = Expect(TokenKind::Name, "expected parameter name");
            if (Ref) Result.ReferenceParameters.insert(Parameter.Text);
            if (!Names.insert(Parameter.Text).second) Fail(Parameter, "duplicate parameter");
            Result.Parameters.push_back(Parameter.Text);
            Result.ParameterTypes.push_back(Match(TokenKind::Colon) ? TypeName() : std::string{});
            if (Ref && (Result.ParameterTypes.back().empty() || Check(TokenKind::Assign))) Fail(Parameter, "byref requires an explicit type and no default");
            if (Match(TokenKind::Assign)) {
                SawDefault = true;
                Result.Defaults.push_back(ParseLiteral());
                if (Result.ParameterTypes.back().empty()) {
                    switch (Result.Defaults.back()->GetType()) {
                    case ValueType::Number: Result.ParameterTypes.back() = "number"; break;
                    case ValueType::Byte: Result.ParameterTypes.back() = "byte"; break;
                    case ValueType::Bool: Result.ParameterTypes.back() = "bool"; break;
                    case ValueType::String: Result.ParameterTypes.back() = "string"; break;
                    default: break;
                    }
                }
            }
            else { if (SawDefault) Fail(Parameter, "required parameter after default"); Result.Defaults.push_back(std::nullopt); }
        } while (Match(TokenKind::Comma));
        Expect(TokenKind::RightParen, "expected ')'");
    }
    NodePtr ParseBlock() {
        auto At = Expect(TokenKind::LeftBrace, "expected '{'");
        auto Result = Make(NodeKind::Block, At);
        while (!Check(TokenKind::RightBrace)) {
            if (Check(TokenKind::End)) Fail(Peek(), "unterminated block");
            if (Check(TokenKind::Def)) Fail(Peek(), "function declarations are top-level only");
            if (Check(TokenKind::Export)) Fail(Peek(), "export declarations are top-level only");
            Result->Children.push_back(ParseStatement());
        }
        Expect(TokenKind::RightBrace, "expected '}'");
        return Result;
    }
    NodePtr ParseStatement() {
        DepthGuard Guard(Depth, Peek());
        if (Check(TokenKind::LeftBrace)) return ParseBlock();
        if (Match(TokenKind::QuickHash) || Match(TokenKind::QuickDollar) ||
            Match(TokenKind::QuickAmpersand) || Match(TokenKind::QuickRightAngle))
            return ParseQuickLine(Previous());
        if (Match(TokenKind::Var)) {
            auto Result = Make(NodeKind::Var, Previous());
            Result->Name = Expect(TokenKind::Name, "expected variable name").Text;
            if (Match(TokenKind::Colon)) Result->Type = TypeName();
            if (Match(TokenKind::Assign)) Result->Children.push_back(ParseExpression());
            Expect(TokenKind::Semicolon, "expected ';'"); return Result;
        }
        if (Match(TokenKind::Try)) {
            auto Result = Make(NodeKind::Try, Previous());
            Result->Children.push_back(ParseBlock());
            Expect(TokenKind::Catch, "expected catch after try block");
            Expect(TokenKind::LeftParen, "expected '('");
            Result->Name = Expect(TokenKind::Name, "expected catch variable").Text;
            if (Match(TokenKind::Colon) && TypeName() != "Error") Fail(Previous(), "catch requires Error");
            Expect(TokenKind::RightParen, "expected ')'");
            Result->Children.push_back(ParseBlock());
            return Result;
        }
        if (Match(TokenKind::Throw)) {
            auto Result = Make(NodeKind::Throw, Previous());
            Result->Children.push_back(ParseExpression());
            Expect(TokenKind::Semicolon, "expected ';'");
            return Result;
        }
        if (Match(TokenKind::Return)) {
            auto Result = Make(NodeKind::Return, Previous());
            if (!Check(TokenKind::Semicolon)) Result->Children.push_back(ParseExpression());
            Expect(TokenKind::Semicolon, "expected ';'"); return Result;
        }
        if (Match(TokenKind::If)) {
            auto Result = Make(NodeKind::If, Previous());
            Expect(TokenKind::LeftParen, "expected '('");
            Result->Children.push_back(ParseExpression());
            Expect(TokenKind::RightParen, "expected ')'");
            Result->Children.push_back(ParseBlock());
            if (Match(TokenKind::Else)) Result->Children.push_back(ParseBlock());
            return Result;
        }
        if (Match(TokenKind::While)) {
            auto Result = Make(NodeKind::While, Previous());
            Expect(TokenKind::LeftParen, "expected '('");
            Result->Children.push_back(ParseExpression());
            Expect(TokenKind::RightParen, "expected ')'");
            ++LoopDepth;
            Result->Children.push_back(ParseBlock());
            --LoopDepth;
            return Result;
        }
        if (Match(TokenKind::Break) || Match(TokenKind::Continue)) {
            auto At = Previous();
            if (LoopDepth == 0)
                Fail(At, At.Kind == TokenKind::Break
                    ? "break outside loop" : "continue outside loop");
            Expect(TokenKind::Semicolon, "expected ';'");
            return Make(At.Kind == TokenKind::Break ? NodeKind::Break : NodeKind::Continue, At);
        }
        auto Result = Make(NodeKind::Expression, Peek());
        Result->Children.push_back(ParseExpression());
        Expect(TokenKind::Semicolon, "expected ';'"); return Result;
    }
    NodePtr ParseQuickLine(const Token& At) {
        const char* Function = nullptr;
        switch (At.Kind) {
        case TokenKind::QuickHash: Function = "__quick_operator_hash"; break;
        case TokenKind::QuickDollar: Function = "__quick_operator_dollar"; break;
        case TokenKind::QuickAmpersand: Function = "__quick_operator_ampersand"; break;
        case TokenKind::QuickRightAngle: Function = "__quick_operator_right_angle_bucket"; break;
        default: Fail(At, "internal invalid quick operator");
        }
        auto Statement = Make(NodeKind::Expression, At);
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
    NodePtr ParseExpression() { DepthGuard Guard(Depth, Peek()); return ParseAssignment(); }
    NodePtr ParseAssignment() {
        DepthGuard Guard(Depth, Peek());
        auto Left = ParseEquality();
        if (!Match(TokenKind::Assign)) return Left;
        auto At = Previous();
        if (Left->Kind != NodeKind::Name && Left->Kind != NodeKind::Member)
            Fail(At, "invalid assignment target");
        auto Result = Make(NodeKind::Assign, At);
        Result->Children.push_back(std::move(Left));
        Result->Children.push_back(ParseAssignment()); return Result;
    }
    NodePtr ParseEquality() {
        return ParseBinary(&Parser::ParseComparison, {TokenKind::Equal, TokenKind::NotEqual});
    }
    NodePtr ParseComparison() { return ParseBinary(&Parser::ParseTerm, {TokenKind::Less}); }
    NodePtr ParseTerm() { return ParseBinary(&Parser::ParseFactor, {TokenKind::Plus, TokenKind::Minus}); }
    NodePtr ParseFactor() { return ParseBinary(&Parser::ParseUnary, {TokenKind::Star, TokenKind::Slash}); }
    NodePtr ParseBinary(NodePtr (Parser::*Operand)(), std::initializer_list<TokenKind> Operators) {
        auto Left = (this->*Operand)();
        while (true) {
            bool Found = false;
            for (auto Kind : Operators) if (Match(Kind)) { Found = true; break; }
            if (!Found) return Left;
            auto At = Previous();
            auto Result = Make(NodeKind::Binary, At); Result->Operator = At.Kind;
            Result->Children.push_back(std::move(Left));
            Result->Children.push_back((this->*Operand)());
            Left = std::move(Result);
        }
    }
    NodePtr ParseUnary() {
        if (!Match(TokenKind::Minus)) return ParsePostfix();
        DepthGuard Guard(Depth, Previous());
        auto Result = Make(NodeKind::Unary, Previous());
        Result->Children.push_back(ParseUnary()); return Result;
    }
    NodePtr ParsePostfix() {
        auto Left = ParsePrimary();
        while (true) {
            if (Match(TokenKind::LeftParen)) {
                auto Result = Make(NodeKind::Call, Previous());
                Result->Children.push_back(std::move(Left));
                if (!Check(TokenKind::RightParen)) do {
                    bool Ref = Match(TokenKind::ByRef);
                    auto Argument = ParseExpression();
                    if (Ref && Argument->Kind != NodeKind::Name) Fail(Argument->At, "byref requires a local variable");
                    Argument->ByRef = Ref;
                    Result->Children.push_back(std::move(Argument));
                } while (Match(TokenKind::Comma));
                Expect(TokenKind::RightParen, "expected ')'"); Left = std::move(Result);
            } else if (Match(TokenKind::Dot)) {
                auto Result = Make(NodeKind::Member, Previous());
                auto Name = Expect(TokenKind::Name, "expected member name");
                auto Key = Make(NodeKind::Literal, Name); Key->Literal = Value::String(Name.Text);
                Result->Children.push_back(std::move(Left)); Result->Children.push_back(std::move(Key));
                Left = std::move(Result);
            } else if (Match(TokenKind::LeftBracket)) {
                auto Result = Make(NodeKind::Member, Previous());
                Result->Children.push_back(std::move(Left));
                Result->Children.push_back(ParseExpression());
                Expect(TokenKind::RightBracket, "expected ']'"); Left = std::move(Result);
            } else if (Match(TokenKind::As)) {
                auto Cast = Make(NodeKind::Cast, Previous());
                Cast->Type = TypeName(); Cast->Children.push_back(std::move(Left)); Left = std::move(Cast);
            } else return Left;
        }
    }
    NodePtr ParsePrimary() {
        Token At = Peek();
        if (Match(TokenKind::Null) || Match(TokenKind::True) || Match(TokenKind::False) ||
            Match(TokenKind::Number) || Match(TokenKind::String)) {
            --Position;
            auto Result = Make(NodeKind::Literal, At); Result->Literal = ParseLiteral(); return Result;
        }
        if (Match(TokenKind::At)) {
            DepthGuard Guard(Depth, At);
            auto SavedLoopDepth = LoopDepth;
            LoopDepth = 0;
            auto Result = Make(NodeKind::AnonymousFunction, At);
            Result->Function = std::make_unique<FunctionAst>(ParseFunction(At, ""));
            LoopDepth = SavedLoopDepth;
            return Result;
        }
        if (Match(TokenKind::Name) || Match(TokenKind::This)) {
            auto Result = Make(NodeKind::Name, At); Result->Name = At.Text; return Result;
        }
        if (Match(TokenKind::Byte)) {
            Expect(TokenKind::LeftParen, "expected '(' after byte");
            auto Result = Make(NodeKind::Byte, At);
            Result->Children.push_back(ParseExpression());
            Expect(TokenKind::RightParen, "byte() takes exactly one argument");
            return Result;
        }
        if (Match(TokenKind::Object)) {
            Expect(TokenKind::LeftParen, "expected '(' after object");
            Expect(TokenKind::RightParen, "object() takes no arguments");
            return Make(NodeKind::Object, At);
        }
        if (Match(TokenKind::LeftParen)) {
            auto Result = ParseExpression(); Expect(TokenKind::RightParen, "expected ')'"); return Result;
        }
        Fail(At, "expected expression");
    }
    std::vector<Token> Tokens, QualifiedTypeReferences;
    std::size_t Position = 0;
    std::size_t Depth = 0;
    std::size_t LoopDepth = 0;
};

struct ConstantIndices {
    std::unordered_map<std::string, std::uint32_t> Strings;
    std::unordered_map<std::uint64_t, std::uint32_t> Numbers;
    std::unordered_map<std::uint8_t, std::uint32_t> Bytes;
};

class Emitter {
public:
    Emitter(Module& Program, ConstantIndices& Indices, const Token& At)
        : Program(Program), Indices(Indices), At(At), CurrentAt(&this->At) {
        Scopes.emplace_back();
        ScopeSymbols.emplace_back();
    }
    static void CompileFunction(Module& Program, ConstantIndices& Indices, const FunctionAst& Function,
                                FunctionPrototype& Prototype) {
        Emitter Output(Program, Indices, Function.At);
        Output.AddParameters(Function);
        Output.EmitFunctionBody(Function);
        Prototype.DebugName = Function.Name.empty() ? "<anonymous>" : Function.Name;
        Prototype.ParameterCount = static_cast<std::uint32_t>(Function.Parameters.size());
        Prototype.Defaults = Function.Defaults;
        Prototype.ParameterTypes = Function.ParameterTypes;
        for (std::size_t I = 0; I < Function.AbiParameters.size(); ++I)
            Prototype.ParameterTypes[I] = "ffi " + Function.AbiParameters[I];
        for (std::size_t I = 0; I < Function.Parameters.size(); ++I)
            if (Function.ReferenceParameters.contains(Function.Parameters[I])) Prototype.ParameterTypes[I] = "byref " + Function.ParameterTypes[I];
        Prototype.ReturnType = Function.ReturnType;
        Prototype.RestType = Function.RestType;
        Prototype.LocalCount = Output.GetLocalCount();
        Prototype.LocalVariables = Output.FinishLocalVariables();
        Prototype.Code = Output.Finish();
        Prototype.Locations = Output.FinishLocations();
    }
    void AddParameters(const FunctionAst& Function) {
        if (Function.Parameters.size() > 65'536) Fail(Function.At, "too many parameters");
        for (const auto& Name : Function.Parameters) {
            auto Slot = LocalCount++;
            if (Function.ReferenceParameters.contains(Name)) RefSlots.insert(Slot);
            Scopes.back()[Name] = Slot;
            ScopeSymbols.back().push_back(LocalVariables.size());
            LocalVariables.push_back({Name, Slot, 0, std::numeric_limits<std::size_t>::max()});
        }
    }
    void EmitFunctionBody(const FunctionAst& Function) {
#ifdef FEATHER_ENABLE_FFI
        if (!Function.ForeignSignature.empty()) {
            if (Function.Parameters.size() > UINT16_MAX) Fail(Function.At, "too many foreign parameters");
            EmitU32(Op::FfiBind, StringConstant(Function.ForeignSignature));
            for (std::uint32_t I = 0; I < Function.Parameters.size(); ++I) EmitU32(Op::GetLocal, I);
            EmitU16(Op::Call, static_cast<std::uint16_t>(Function.Parameters.size()));
            Emit(Op::Return);
            return;
        }
#endif
        ReturnType = Function.ReturnType;
        for (std::size_t I = 0; I < Function.ParameterTypes.size(); ++I) {
            const auto& Type = Function.ParameterTypes[I];
            if ((Type.empty() || Type == "dynamic") && !RefSlots.contains(static_cast<std::uint32_t>(I))) continue;
            ReadLocal(static_cast<std::uint32_t>(I));
            EmitU32(Op::RequireType, StringConstant(Type));
            if (Type.starts_with("callback(") && !RefSlots.contains(static_cast<std::uint32_t>(I)))
                EmitU32(Op::StoreLocal, static_cast<std::uint32_t>(I));
            else Emit(Op::Pop);
        }
        for (const auto& Statement : Function.Body->Children) EmitStatement(*Statement, false);
        BreakableGuard Synthetic(CurrentBreakable, false);
        EmitReturn(nullptr);
    }
    void EmitReturn(const Node* Expression) {
        if (Expression) EmitExpression(*Expression);
        else Emit(Op::Null);
        if (!ReturnType.empty() && ReturnType != "dynamic") {
            const bool CheckedCast = Expression && Expression->Kind == NodeKind::Cast && Expression->Type == ReturnType;
            const bool KnownLiteral = (!Expression || Expression->Kind == NodeKind::Literal) &&
                Program.Accepts(ReturnType, Expression ? Expression->Literal : Value{});
            if (!CheckedCast && !KnownLiteral) EmitU32(Op::RequireType, StringConstant(ReturnType));
        }
        Emit(Op::Return);
    }
    void EmitInitializer(const ProgramAst& Ast,
                         const std::unordered_map<std::string, std::uint32_t>& Functions) {
        for (const auto& Function : Ast.Functions) {
            SourceGuard Source(CurrentAt, Function.At);
            BreakableGuard Synthetic(CurrentBreakable, false);
            EmitU32(Op::Const, Functions.at(Function.Name));
            EmitU32(Op::SetGlobal, StringConstant(Function.Name));
            Emit(Op::Pop);
        }
        for (std::uint32_t I = 0; I < Ast.Classes.size(); ++I) {
            if (!Ast.Classes[I].Alias.empty()) continue;
            SourceGuard Source(CurrentAt, Ast.Classes[I].At);
            EmitU32(Op::ClassValue, I);
            EmitU32(Op::SetGlobal, StringConstant(Ast.Classes[I].At.Text)); Emit(Op::Pop);
        }
        for (const auto& Statement : Ast.Statements) EmitStatement(*Statement, true);
        BreakableGuard Synthetic(CurrentBreakable, false);
        Emit(Op::Null); Emit(Op::Return);
    }
    std::vector<std::uint8_t> Finish() { return std::move(Code).Finish(); }
    std::vector<InstructionLocation> FinishLocations() { return std::move(Locations); }
    std::vector<LocalVariableInfo> FinishLocalVariables() {
        auto End = Code.Offset();
        for (auto& Variable : LocalVariables)
            if (Variable.EndPc == std::numeric_limits<std::size_t>::max()) Variable.EndPc = End;
        return std::move(LocalVariables);
    }
    std::uint32_t GetLocalCount() const { return LocalCount; }
private:
    struct LoopContext {
        std::size_t ContinueTarget;
        std::vector<std::size_t> BreakJumps;
    };
    struct SourceGuard {
        SourceGuard(const Token*& Current, const Token& At) : Current(Current), Previous(Current) { Current = &At; }
        ~SourceGuard() { Current = Previous; }
        const Token*& Current;
        const Token* Previous;
    };
    struct BreakableGuard {
        BreakableGuard(bool& Current, bool Value) : Current(Current), Previous(Current) {
            Current = Value;
        }
        ~BreakableGuard() { Current = Previous; }
        bool& Current;
        bool Previous;
    };
    void RecordLocation() {
        Locations.push_back({Code.Offset(),
            {CurrentAt->Offset, CurrentAt->Line, CurrentAt->Column}, CurrentBreakable});
    }
    template<class Map, class Key, class Add>
    std::uint32_t Intern(Map& Table, const Key& Input, const Token& Location, Add Append) {
        auto [Slot, Inserted] = Table.try_emplace(Input);
        if (Inserted) {
            if (Program.Constants.size() >= 65'536) Fail(Location, "too many constants");
            Slot->second = Append();
        }
        return Slot->second;
    }
    std::uint32_t ConstantFor(const Value& Input, const Token& At) {
        if (Input.GetType() == ValueType::Number)
            return Intern(Indices.Numbers, std::bit_cast<std::uint64_t>(Input.AsNumber()), At,
                          [&] { return Program.AddNumber(Input.AsNumber()); });
        if (Input.GetType() == ValueType::Byte)
            return Intern(Indices.Bytes, Input.AsByte(), At, [&] { return Program.AddByte(Input.AsByte()); });
        if (Input.GetType() == ValueType::String) return StringConstant(Input.AsString());
        Fail(At, "internal nonconstant literal");
    }
    std::uint32_t StringConstant(const std::string& Input) {
        return Intern(Indices.Strings, Input, *CurrentAt, [&] { return Program.AddString(Input); });
    }
    std::optional<std::uint32_t> FindLocal(const std::string& Name) const {
        for (auto Scope = Scopes.rbegin(); Scope != Scopes.rend(); ++Scope) {
            auto Found = Scope->find(Name);
            if (Found != Scope->end()) return Found->second;
        }
        return std::nullopt;
    }
    void Emit(Op Instruction) { RecordLocation(); Code.Emit(Instruction); }
    void EmitU16(Op Instruction, std::uint16_t Operand) { RecordLocation(); Code.EmitU16(Instruction, Operand); }
    void EmitU32(Op Instruction, std::uint32_t Operand) { RecordLocation(); Code.EmitU32(Instruction, Operand); }
    std::size_t EmitJump(Op Instruction) { RecordLocation(); return Code.EmitJump(Instruction); }
    void EmitBlock(const Node& Block, bool NewScope) {
        DepthGuard Guard(Depth, Block.At);
        if (NewScope) {
            Scopes.emplace_back();
            ScopeSymbols.emplace_back();
        }
        for (const auto& Statement : Block.Children) EmitStatement(*Statement, false);
        if (NewScope) {
            for (auto Index : ScopeSymbols.back()) LocalVariables[Index].EndPc = Code.Offset();
            ScopeSymbols.pop_back();
            Scopes.pop_back();
        }
    }
    bool EmitLocalAddition(const Node& Assignment) {
        if (Assignment.Kind != NodeKind::Assign) return false;
        const auto& Target = *Assignment.Children[0];
        const auto& Sum = *Assignment.Children[1];
        if (Target.Kind != NodeKind::Name || Sum.Kind != NodeKind::Binary ||
            Sum.Operator != TokenKind::Plus) return false;
        const auto& Left = *Sum.Children[0];
        const auto& Right = *Sum.Children[1];
        if (Left.Kind != NodeKind::Name || Left.Name != Target.Name ||
            Target.At.Line != Sum.At.Line || Left.At.Line != Sum.At.Line ||
            Assignment.At.Line != Sum.At.Line || Right.At.Line != Sum.At.Line) return false;
        auto Destination = FindLocal(Target.Name);
        if (!Destination || RefSlots.contains(*Destination)) return false;
        SourceGuard Source(CurrentAt, Sum.At);
        if (Right.Kind == NodeKind::Literal && Right.Literal.GetType() == ValueType::Number) {
            auto Index = ConstantFor(Right.Literal, Right.At);
            EmitU32(Op::AddConstToLocal, *Destination | (Index << 16));
            return true;
        }
        if (Right.Kind == NodeKind::Name) {
            if (auto Slot = FindLocal(Right.Name)) {
                if (RefSlots.contains(*Slot)) return false;
                EmitU32(Op::AddToLocal, *Destination | (*Slot << 16));
                return true;
            }
        }
        return false;
    }
    void EmitStatement(const Node& Statement, bool TopLevel) {
        DepthGuard Guard(Depth, Statement.At);
        SourceGuard Source(CurrentAt, Statement.At);
        switch (Statement.Kind) {
        case NodeKind::Var: {
            if (!TopLevel && Scopes.back().contains(Statement.Name))
                Fail(Statement.At, "duplicate local declaration");
            if (Statement.Children.empty()) Emit(Op::Null);
            else EmitExpression(*Statement.Children[0]);
            if (TopLevel) {
                EmitU32(Op::SetGlobal, StringConstant(Statement.Name));
                Emit(Op::Pop);
            } else {
                if (LocalCount >= 65'536) Fail(Statement.At, "too many local slots");
                auto Slot = LocalCount++;
                Scopes.back()[Statement.Name] = Slot;
                EmitU32(Op::StoreLocal, Slot);
                ScopeSymbols.back().push_back(LocalVariables.size());
                LocalVariables.push_back({Statement.Name, Slot, Code.Offset(),
                    std::numeric_limits<std::size_t>::max()});
            }
            break;
        }
        case NodeKind::Throw:
            EmitExpression(*Statement.Children.front());
            Emit(Op::Throw);
            break;
        case NodeKind::Try: {
            auto Handler = EmitJump(Op::Try);
            EmitBlock(*Statement.Children[0], true);
            auto End = EmitJump(Op::Jump);
            Code.PatchJump(Handler, Code.Offset());
            if (LocalCount >= 65'536) Fail(Statement.At, "too many local slots");
            auto Slot = LocalCount++;
            Scopes.emplace_back();
            ScopeSymbols.emplace_back();
            Scopes.back()[Statement.Name] = Slot;
            EmitU32(Op::StoreLocal, Slot);
            auto Symbol = LocalVariables.size();
            LocalVariables.push_back({Statement.Name, Slot, Code.Offset(), 0});
            EmitBlock(*Statement.Children[1], false);
            LocalVariables[Symbol].EndPc = Code.Offset();
            for (auto Index : ScopeSymbols.back()) LocalVariables[Index].EndPc = Code.Offset();
            ScopeSymbols.pop_back();
            Scopes.pop_back();
            Code.PatchJump(End, Code.Offset());
            break;
        }
        case NodeKind::Return:
            EmitReturn(Statement.Children.empty() ? nullptr : Statement.Children[0].get());
            break;
        case NodeKind::Expression: {
            const auto& Expression = *Statement.Children[0];
            if (EmitLocalAddition(Expression)) break;
            if (Expression.Kind == NodeKind::Assign && Expression.Children[0]->Kind == NodeKind::Name) {
                if (const auto Local = FindLocal(Expression.Children[0]->Name)) {
                    EmitExpression(*Expression.Children[1]);
                    SourceGuard Source(CurrentAt, Expression.At);
                    if (RefSlots.contains(*Local)) { EmitU32(Op::WriteRef, *Local); Emit(Op::Pop); }
                    else EmitU32(Op::StoreLocal, *Local);
                    break;
                }
            }
            EmitExpression(Expression); Emit(Op::Pop); break;
        }
        case NodeKind::Block:
            EmitBlock(Statement, true); break;
        case NodeKind::If: {
            EmitExpression(*Statement.Children[0]);
            auto True = EmitJump(Op::JumpIf);
            auto False = EmitJump(Op::Jump);
            Code.PatchJump(True, Code.Offset());
            EmitBlock(*Statement.Children[1], true);
            if (Statement.Children.size() == 3) {
                auto End = EmitJump(Op::Jump);
                Code.PatchJump(False, Code.Offset());
                EmitBlock(*Statement.Children[2], true);
                Code.PatchJump(End, Code.Offset());
            } else Code.PatchJump(False, Code.Offset());
            break;
        }
        case NodeKind::While: {
            auto Start = Code.Offset();
            EmitExpression(*Statement.Children[0]);
            auto Body = EmitJump(Op::JumpIf);
            auto Exit = EmitJump(Op::Jump);
            Code.PatchJump(Body, Code.Offset());
            Loops.push_back({Start, {}});
            EmitBlock(*Statement.Children[1], true);
            auto Back = EmitJump(Op::Jump);
            Code.PatchJump(Back, Start);
            auto Loop = std::move(Loops.back());
            Loops.pop_back();
            auto End = Code.Offset();
            Code.PatchJump(Exit, End);
            for (auto Jump : Loop.BreakJumps) Code.PatchJump(Jump, End);
            break;
        }
        case NodeKind::Break:
            if (Loops.empty()) Fail(Statement.At, "internal break outside loop");
            Loops.back().BreakJumps.push_back(EmitJump(Op::Jump));
            break;
        case NodeKind::Continue: {
            if (Loops.empty()) Fail(Statement.At, "internal continue outside loop");
            auto Jump = EmitJump(Op::Jump);
            Code.PatchJump(Jump, Loops.back().ContinueTarget);
            break;
        }
        default: Fail(Statement.At, "internal invalid statement");
        }
    }
    void ReadLocal(std::uint32_t Slot) {
        EmitU32(RefSlots.contains(Slot) ? Op::ReadRef : Op::GetLocal, Slot);
    }
    void EmitArgument(const Node& Arg) {
        if (!Arg.ByRef) { EmitExpression(Arg); return; }
        auto Local = FindLocal(Arg.Name);
        if (!Arg.CheckedRef || !Local || Arg.Name == "this")
            Fail(Arg.At, "byref requires a writable local and a declared byref parameter");
        EmitU32(RefSlots.contains(*Local) ? Op::GetLocal : Op::LocalRef, *Local);
    }
    void EmitExpression(const Node& Expression) {
        EmitValue(Expression);
        if (!Expression.RequiredType.empty()) EmitU32(Op::RequireType, StringConstant(Expression.RequiredType));
    }
    void EmitValue(const Node& Expression) {
        DepthGuard Guard(Depth, Expression.At);
        SourceGuard Source(CurrentAt, Expression.At);
        switch (Expression.Kind) {
        case NodeKind::MakeError: EmitExpression(*Expression.Children[1]); Emit(Op::MakeError); break;
        case NodeKind::Import:
            EmitU32(Op::GetGlobal, StringConstant("#"));
            EmitU32(Op::Const, StringConstant(Expression.Name));
            EmitU16(Op::Call, 1);
            break;
        case NodeKind::Construct: EmitU32(Op::NewInstance, Expression.Index); break;
        case NodeKind::Cast:
            EmitExpression(*Expression.Children[0]); EmitU32(Op::CheckType, StringConstant(Expression.Type)); break;
        case NodeKind::ForeignFunction: EmitU32(Op::ForeignFunction, Expression.Index); break;
        case NodeKind::FunctionRef: EmitU32(Op::Const, Expression.Index); break;
        case NodeKind::MethodRef: EmitU32(Op::MethodRef, Expression.Index); break;
        case NodeKind::VirtualCall:
            EmitExpression(*Expression.Children[0]);
            EmitU32(Op::ResolveMethod, StringConstant(Expression.Name));
            if (Expression.Children.size() > UINT16_MAX) Fail(Expression.At, "too many method arguments");
            for (std::size_t I = 1; I < Expression.Children.size(); ++I) EmitArgument(*Expression.Children[I]);
            EmitU16(Op::Call, static_cast<std::uint16_t>(Expression.Children.size()));
            break;
        case NodeKind::AnonymousFunction: {
            auto Prototype = std::make_shared<FunctionPrototype>();
            CompileFunction(Program, Indices, *Expression.Function, *Prototype);
            if (Program.Constants.size() >= 65'536) Fail(Expression.At, "too many constants");
            EmitU32(Op::Const, Program.AddFunction(std::move(Prototype)));
            break;
        }
        case NodeKind::Literal:
            switch (Expression.Literal.GetType()) {
            case ValueType::Null: Emit(Op::Null); break;
            case ValueType::Bool: Emit(Expression.Literal.AsBool() ? Op::True : Op::False); break;
            case ValueType::Byte: case ValueType::Number: case ValueType::String:
                EmitU32(Op::Const, ConstantFor(Expression.Literal, Expression.At)); break;
            default: Fail(Expression.At, "invalid literal");
            }
            break;
        case NodeKind::Byte: {
            const auto& Input = *Expression.Children[0];
            if (Input.Kind == NodeKind::Literal && Input.Literal.IsNumeric()) {
                std::optional<Value> ConstantByte;
                try { ConstantByte = Value::Byte(Input.Literal.AsNumber()); }
                catch (const std::invalid_argument&) {} // Invalid conversions remain runtime Error values.
                if (ConstantByte) {
                    EmitU32(Op::Const, ConstantFor(*ConstantByte, Expression.At));
                    break;
                }
            }
            EmitExpression(Input); Emit(Op::ToByte); break;
        }
        case NodeKind::Name: {
            auto Local = FindLocal(Expression.Name);
            if (Local) ReadLocal(*Local);
            else EmitU32(Op::GetGlobal, StringConstant(Expression.Name));
            break;
        }
        case NodeKind::Object: Emit(Op::NewObject); break;
        case NodeKind::Member: {
            EmitExpression(*Expression.Children[0]);
            const auto& Key = *Expression.Children[1];
            if (Key.Kind == NodeKind::Literal && Key.Literal.GetType() == ValueType::String &&
                Key.At.Line == Expression.At.Line) {
                EmitU32(Op::GetField, ConstantFor(Key.Literal, Key.At)); break;
            }
            EmitExpression(Key);
            Emit(Op::GetMember); break;
        }
        case NodeKind::Call: {
            if (Expression.Children.size() - 1 > std::numeric_limits<std::uint16_t>::max())
                Fail(Expression.At, "too many call arguments");
            const auto& Target = *Expression.Children.front();
            const bool DotCall = Target.Kind == NodeKind::Member && Target.At.Kind == TokenKind::Dot;
            // The prepared target needs one more stack slot than a bound callable.
            const bool Direct = DotCall && Target.RequiredType.empty() &&
                Expression.Children.size() <= std::numeric_limits<std::uint16_t>::max();
            if (DotCall) {
                EmitExpression(*Target.Children[0]);
                SourceGuard Source(CurrentAt, Target.At);
                EmitU32(Direct ? Op::PrepareCallField : Op::GetCallField, ConstantFor(Target.Children[1]->Literal, Target.At));
                if (!Target.RequiredType.empty()) EmitU32(Op::RequireType, StringConstant(Target.RequiredType));
            } else EmitExpression(Target);
            for (std::size_t I = 1; I < Expression.Children.size(); ++I) EmitArgument(*Expression.Children[I]);
            EmitU16(Direct ? Op::CallField : Op::Call, static_cast<std::uint16_t>(Expression.Children.size() - 1));
            break;
        }
        case NodeKind::Unary:
            EmitExpression(*Expression.Children[0]); Emit(Op::Negate); break;
        case NodeKind::Binary: {
            EmitExpression(*Expression.Children[0]);
            const auto& Right = *Expression.Children[1];
            if (Right.Kind == NodeKind::Literal && Right.Literal.GetType() == ValueType::Number &&
                Right.At.Line == Expression.At.Line) {
                std::optional<Op> WithConstant;
                switch (Expression.Operator) {
                case TokenKind::Plus: WithConstant = Op::AddConst; break;
                case TokenKind::Minus: WithConstant = Op::SubConst; break;
                case TokenKind::Star: WithConstant = Op::MulConst; break;
                default: break;
                }
                if (WithConstant) {
                    EmitU32(*WithConstant, ConstantFor(Right.Literal, Right.At)); break;
                }
            }
            EmitExpression(Right);
            switch (Expression.Operator) {
            case TokenKind::Plus: Emit(Op::Add); break;
            case TokenKind::Minus: Emit(Op::Sub); break;
            case TokenKind::Star: Emit(Op::Mul); break;
            case TokenKind::Slash: Emit(Op::Div); break;
            case TokenKind::Equal: Emit(Op::Equal); break;
            case TokenKind::NotEqual:
                Emit(Op::NotEqual); break;
            case TokenKind::Less: Emit(Op::Less); break;
            default: Fail(Expression.At, "internal invalid binary operator");
            }
            break;
        }
        case NodeKind::Assign: {
            const auto& Target = *Expression.Children[0];
            if (Target.Kind == NodeKind::Name) {
                EmitExpression(*Expression.Children[1]);
                auto Local = FindLocal(Target.Name);
                if (Local) EmitU32(RefSlots.contains(*Local) ? Op::WriteRef : Op::SetLocal, *Local);
                else EmitU32(Op::SetGlobal, StringConstant(Target.Name));
            } else {
                EmitExpression(*Target.Children[0]);
                EmitExpression(*Target.Children[1]);
                EmitExpression(*Expression.Children[1]);
                Emit(Op::SetMember);
            }
            break;
        }
        default: Fail(Expression.At, "internal invalid expression");
        }
    }
    Module& Program;
    ConstantIndices& Indices;
    Token At;
    std::string ReturnType;
    const Token* CurrentAt;
    bool CurrentBreakable = true;
    Builder Code;
    std::vector<InstructionLocation> Locations;
    std::unordered_set<std::uint32_t> RefSlots;
    std::uint32_t LocalCount = 0;
    std::size_t Depth = 0;
    std::vector<std::unordered_map<std::string, std::uint32_t>> Scopes;
    std::vector<std::vector<std::size_t>> ScopeSymbols;
    std::vector<LocalVariableInfo> LocalVariables;
    std::vector<LoopContext> Loops;
};

#include "ClassAnalysis.inc"

} // namespace

static CompiledProgram CompileUnit(std::string_view Source, const DeclarationResolver& Resolve, std::optional<NativeModuleGuid> Native, const GlobalDeclarations& HostGlobals) {
    auto Tokens = Lexer(Source).Scan();
    // A script may provide its own shortcut handlers. Only unresolved handlers
    // require host injection; preserve the existing CLI rejection otherwise.
    std::vector<std::string> QuickHandlers;
    for (const auto& Token : Tokens) {
        switch (Token.Kind) {
        case TokenKind::QuickHash: QuickHandlers.emplace_back("__quick_operator_hash"); break;
        case TokenKind::QuickDollar: QuickHandlers.emplace_back("__quick_operator_dollar"); break;
        case TokenKind::QuickAmpersand: QuickHandlers.emplace_back("__quick_operator_ampersand"); break;
        case TokenKind::QuickRightAngle: QuickHandlers.emplace_back("__quick_operator_right_angle_bucket"); break;
        default: break;
        }
    }
    auto Ast = Parser(std::move(Tokens), Native.has_value()).Parse();
    if (Native) for (auto& C : Ast.Classes) { C.NativeModule = Native; C.DefinitionName = C.At.Text; }
    bool UsesQuickOperators = false;
    for (const auto& Handler : QuickHandlers) {
        bool Defined = false;
        for (const auto& Function : Ast.Functions)
            if (Function.Name == Handler) Defined = true;
        if (!Defined) UsesQuickOperators = true;
    }
    CompiledProgram Result;
    Result.UsesQuickOperators = UsesQuickOperators;
    Result.Exports = std::move(Ast.Exports);
    Result.NativeDeclaration = Native.has_value();
    if (Native) {
        for (const auto& Statement : Ast.Statements)
            if (Statement->Kind == NodeKind::Var && std::find(Result.Exports.begin(), Result.Exports.end(), Statement->Name) != Result.Exports.end())
                Result.NativeValueTypes.emplace(Statement->Name, Statement->Type);
    }
    Result.Program = std::make_shared<Module>();
    for (const auto& Function : Ast.Functions) {
        auto Prototype = std::make_shared<FunctionPrototype>();
        Result.Functions.emplace(Function.Name, Result.Program->AddFunction(std::move(Prototype)));
    }
    auto Initializer = std::make_shared<FunctionPrototype>();
    Result.Initializer = Result.Program->AddFunction(Initializer);
    ConstantIndices Indices;
    ClassAnalysis Analyzer(Ast, *Result.Program, Native.has_value());
    if (Resolve) Analyzer.Import(Resolve);
    Analyzer.Run(Indices, HostGlobals);
    for (const auto& Function : Ast.Functions) {
        auto Prototype = Result.Program->Constants[Result.Functions.at(Function.Name)].Function;
        Emitter::CompileFunction(*Result.Program, Indices, Function, *Prototype);
    }
    Token Start{TokenKind::End, {}, 0, 1, 1};
    Emitter Output(*Result.Program, Indices, Start);
    Output.EmitInitializer(Ast, Result.Functions);
    Initializer->DebugName = "<initializer>";
    Initializer->LocalCount = Output.GetLocalCount();
    Initializer->LocalVariables = Output.FinishLocalVariables();
    Initializer->Code = Output.Finish();
    Initializer->Locations = Output.FinishLocations();
    try { Result.Program->Validate(); }
    catch (const std::exception& Error) { Fail(Start, std::string("generated bytecode invalid: ") + Error.what()); }
    if (!Result.Program->Classes.empty()) Result.Program->SourceIdentity = Module::Fingerprint(SerializeProgram(Result));
    return Result;
}

CompiledProgram Compile(std::string_view Source, const DeclarationResolver& Resolve, const GlobalDeclarations& HostGlobals) {
    return CompileUnit(Source, Resolve, {}, HostGlobals);
}
CompiledProgram CompileNativeDeclarations(std::string_view Source) {
    constexpr std::string_view Prefix = "// Feather native ";
    if (!Source.starts_with(Prefix)) throw std::invalid_argument("missing native declaration header");
    const auto Line = Source.substr(Prefix.size(), Source.find_first_of("\r\n") - Prefix.size());
    NativeModuleGuid Guid{};
    if (Line.size() != Guid.Bytes.size() * 2) throw std::invalid_argument("invalid native module GUID");
    for (std::size_t I = 0; I < Guid.Bytes.size(); ++I) {
        const char* Begin = Line.data() + I * 2;
        auto End = std::from_chars(Begin, Begin + 2, Guid.Bytes[I], 16);
        if (End.ec != std::errc{} || End.ptr != Begin + 2) throw std::invalid_argument("invalid native module GUID");
    }
    return CompileUnit(Source, {}, Guid, {});
}
} // namespace Feather
