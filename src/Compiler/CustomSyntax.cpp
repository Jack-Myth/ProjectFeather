// 可配置语法前端实现：可配置词法器、Packrat/Pratt 通用语法引擎、Feather AST 原语构造器与后处理校验。
#include "CustomSyntax.h"
#include "SyntaxConfig.hpp"

#include "../FunctionType.hpp"
#ifdef FEATHER_ENABLE_FFI
#include "../ForeignAbi.hpp"
#endif
#include <Feather/Utf8.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace Feather::CompilerDetail
{
namespace
{

// ============================================================================
// 1. 可配置结构化词法器（非正则，零依赖）
// ============================================================================

enum class LexKind
{
    End,
    Ident,
    Number,
    String,
    Symbol,
    Newline,
    Indent,
    Dedent
};

struct LexToken
{
    LexKind Kind = LexKind::End;
    std::string Text;
    std::string Folded; // KeywordCaseSensitive==false 时存 ASCII 小写，便于快速比较
    std::size_t Offset = 0;
    std::size_t Line = 1;
    std::size_t Column = 1;
};

Token ToAstToken(const LexToken& T, TokenKind Kind = TokenKind::Name)
{
    return Token{Kind, T.Text, T.Offset, T.Line, T.Column};
}

class ConfigurableLexer
{
public:
    ConfigurableLexer(std::string_view Input, const SyntaxConfig& Cfg) : Input(Input), Cfg(Cfg) {}

    std::vector<LexToken> Scan()
    {
        if (InvalidUtf8(Input).has_value())
            throw std::runtime_error("source is not valid UTF-8");

        std::vector<LexToken> Out;
        std::vector<std::size_t> IndentStack = {0};
        int ParenDepth = 0;
        bool AtLineStart = true;

        while (Pos < Input.size())
        {
            // 行首缩进处理（仅在括号外且开启 indentation_blocks 时生效）
            if (AtLineStart)
            {
                std::size_t LineStartPos = Pos;
                std::size_t IndentCols = 0;
                while (Pos < Input.size() && (Input[Pos] == ' ' || Input[Pos] == '\t'))
                {
                    IndentCols += (Input[Pos] == '\t') ? 4 : 1;
                    AdvanceChar();
                }
                // 跳过纯空行和纯注释行（不触发缩进变化）
                if (Pos < Input.size() && (Input[Pos] == '\r' || Input[Pos] == '\n'))
                {
                    ConsumeLineBreak();
                    continue;
                }
                if (MatchAnyLineComment())
                {
                    SkipToLineEnd();
                    if (Pos < Input.size())
                        ConsumeLineBreak();
                    continue;
                }
                if (Pos >= Input.size())
                    break;

                AtLineStart = false;
                if (Cfg.Lexer.IndentationBlocks && ParenDepth == 0)
                {
                    if (IndentCols > IndentStack.back())
                    {
                        IndentStack.push_back(IndentCols);
                        Out.push_back(LexToken{LexKind::Indent, "<INDENT>", "<INDENT>", LineStartPos, Line, 1});
                    }
                    else
                    {
                        while (IndentCols < IndentStack.back())
                        {
                            IndentStack.pop_back();
                            Out.push_back(LexToken{LexKind::Dedent, "<DEDENT>", "<DEDENT>", LineStartPos, Line, 1});
                        }
                        if (IndentCols != IndentStack.back())
                            FailAt(LineStartPos, Line, 1, "inconsistent indentation");
                    }
                }
            }

            // 行内空白
            if (Input[Pos] == ' ' || Input[Pos] == '\t')
            {
                AdvanceChar();
                continue;
            }

            // 续行符
            if (!Cfg.Lexer.LineContinuation.empty() && Input.substr(Pos).starts_with(Cfg.Lexer.LineContinuation))
            {
                std::size_t After = Pos + Cfg.Lexer.LineContinuation.size();
                while (After < Input.size() && (Input[After] == ' ' || Input[After] == '\t' || Input[After] == '\r'))
                    ++After;
                if (After < Input.size() && Input[After] == '\n')
                {
                    while (Pos < After)
                        AdvanceChar();
                    ConsumeLineBreak();
                    continue;
                }
            }

            // 换行符
            if (Input[Pos] == '\r' || Input[Pos] == '\n')
            {
                std::size_t NlOff = Pos, NlLine = Line, NlCol = Column;
                ConsumeLineBreak();
                AtLineStart = true;
                if (Cfg.Lexer.NewlineTerminates && (!Cfg.Lexer.ParenIgnoresNewline || ParenDepth == 0))
                {
                    // 折叠连续空行
                    if (!Out.empty() && Out.back().Kind != LexKind::Newline && Out.back().Kind != LexKind::Indent)
                        Out.push_back(LexToken{LexKind::Newline, "\n", "\n", NlOff, NlLine, NlCol});
                }
                continue;
            }

            // 行注释
            if (MatchAnyLineComment())
            {
                SkipToLineEnd();
                continue;
            }

            // 块注释
            if (TrySkipBlockComment())
                continue;

            // 字符串字面量
            if (TryScanString(Out))
                continue;

            // 数字字面量
            if (Input[Pos] >= '0' && Input[Pos] <= '9')
            {
                ScanNumber(Out);
                continue;
            }

            // 标识符 / 关键字
            unsigned char Ch = static_cast<unsigned char>(Input[Pos]);
            if (IsIdentStart(Ch))
            {
                ScanIdent(Out);
                continue;
            }

            // 符号（按最长前缀匹配）
            if (TryScanSymbol(Out, ParenDepth))
                continue;

            FailAt(Pos, Line, Column, std::string("unexpected character '") + Input[Pos] + "'");
        }

        // 文件末尾若启用了换行结束且最后不是 NL，补一个 NL 方便规则统一匹配
        if (Cfg.Lexer.NewlineTerminates && !Out.empty() && Out.back().Kind != LexKind::Newline &&
            Out.back().Kind != LexKind::Dedent)
        {
            Out.push_back(LexToken{LexKind::Newline, "\n", "\n", Pos, Line, Column});
        }
        // 文件末尾闭合剩余缩进
        while (IndentStack.size() > 1)
        {
            IndentStack.pop_back();
            Out.push_back(LexToken{LexKind::Dedent, "<DEDENT>", "<DEDENT>", Pos, Line, Column});
        }

        Out.push_back(LexToken{LexKind::End, "", "", Pos, Line, Column});
        return Out;
    }

private:
    std::string_view Input;
    const SyntaxConfig& Cfg;
    std::size_t Pos = 0;
    std::size_t Line = 1;
    std::size_t Column = 1;

    [[noreturn]] void FailAt(std::size_t Off, std::size_t Ln, std::size_t Col, const std::string& Msg) const
    {
        Fail(Token{TokenKind::End, {}, Off, Ln, Col}, Msg);
    }

    bool IsIdentStart(unsigned char C) const
    {
        return (C >= 'A' && C <= 'Z') || (C >= 'a' && C <= 'z') || C == '_' || (Cfg.Lexer.UnicodeIdent && C >= 0x80);
    }

    bool IsIdentContinue(unsigned char C) const
    {
        return IsIdentStart(C) || (C >= '0' && C <= '9');
    }

    void AdvanceChar()
    {
        if (Pos < Input.size())
        {
            ++Pos;
            ++Column;
        }
    }

    void ConsumeLineBreak()
    {
        if (Pos < Input.size() && Input[Pos] == '\r')
            ++Pos;
        if (Pos < Input.size() && Input[Pos] == '\n')
            ++Pos;
        ++Line;
        Column = 1;
    }

    bool MatchAnyLineComment() const
    {
        for (const auto& Prefix : Cfg.Lexer.LineComments)
            if (!Prefix.empty() && Input.substr(Pos).starts_with(Prefix))
                return true;
        return false;
    }

    void SkipToLineEnd()
    {
        while (Pos < Input.size() && Input[Pos] != '\r' && Input[Pos] != '\n')
            AdvanceChar();
    }

    bool TrySkipBlockComment()
    {
        for (const auto& [Open, Close] : Cfg.Lexer.BlockComments)
        {
            if (Open.empty() || !Input.substr(Pos).starts_with(Open))
                continue;
            std::size_t StartOff = Pos, StartLn = Line, StartCol = Column;
            for (std::size_t I = 0; I < Open.size(); ++I)
                AdvanceChar();
            while (Pos < Input.size())
            {
                if (Input.substr(Pos).starts_with(Close))
                {
                    for (std::size_t I = 0; I < Close.size(); ++I)
                        AdvanceChar();
                    return true;
                }
                if (Input[Pos] == '\r' || Input[Pos] == '\n')
                    ConsumeLineBreak();
                else
                    AdvanceChar();
            }
            FailAt(StartOff, StartLn, StartCol, "unterminated block comment");
        }
        return false;
    }

    bool TryScanString(std::vector<LexToken>& Out)
    {
        for (const auto& Q : Cfg.Lexer.StringQuotes)
        {
            if (Q.empty() || !Input.substr(Pos).starts_with(Q))
                continue;
            std::size_t StartOff = Pos, StartLn = Line, StartCol = Column;
            for (std::size_t I = 0; I < Q.size(); ++I)
                AdvanceChar();
            std::string Text;
            while (Pos < Input.size())
            {
                if (Input.substr(Pos).starts_with(Q))
                {
                    for (std::size_t I = 0; I < Q.size(); ++I)
                        AdvanceChar();
                    if (Cfg.Lexer.DoubledStringEscape && Input.substr(Pos).starts_with(Q))
                    {
                        for (std::size_t I = 0; I < Q.size(); ++I)
                            AdvanceChar();
                        Text += Q;
                        continue;
                    }
                    Out.push_back(LexToken{LexKind::String, Text, Text, StartOff, StartLn, StartCol});
                    return true;
                }
                char C = Input[Pos];
                if (C == '\r' || C == '\n')
                    FailAt(StartOff, StartLn, StartCol, "unterminated string literal");
                if (!Cfg.Lexer.DoubledStringEscape && C == '\\')
                {
                    AdvanceChar();
                    if (Pos >= Input.size())
                        FailAt(StartOff, StartLn, StartCol, "unterminated string escape");
                    char Esc = Input[Pos];
                    AdvanceChar();
                    switch (Esc)
                    {
                    case '\\': Text.push_back('\\'); break;
                    case '"':  Text.push_back('"'); break;
                    case '\'': Text.push_back('\''); break;
                    case 'n':  Text.push_back('\n'); break;
                    case 'r':  Text.push_back('\r'); break;
                    case 't':  Text.push_back('\t'); break;
                    default: FailAt(Pos - 1, Line, Column, std::string("invalid escape sequence \\") + Esc);
                    }
                }
                else
                {
                    Text.push_back(C);
                    AdvanceChar();
                }
            }
            FailAt(StartOff, StartLn, StartCol, "unterminated string literal");
        }
        return false;
    }

    void ScanNumber(std::vector<LexToken>& Out)
    {
        std::size_t StartOff = Pos, StartLn = Line, StartCol = Column;
        while (Pos < Input.size() && Input[Pos] >= '0' && Input[Pos] <= '9')
            AdvanceChar();
        if (Pos + 1 < Input.size() && Input[Pos] == '.' && Input[Pos + 1] >= '0' && Input[Pos + 1] <= '9')
        {
            AdvanceChar();
            while (Pos < Input.size() && Input[Pos] >= '0' && Input[Pos] <= '9')
                AdvanceChar();
        }
        if (Pos < Input.size() && (Input[Pos] == 'e' || Input[Pos] == 'E'))
        {
            std::size_t Saved = Pos, SavedCol = Column;
            AdvanceChar();
            if (Pos < Input.size() && (Input[Pos] == '+' || Input[Pos] == '-'))
                AdvanceChar();
            if (Pos < Input.size() && Input[Pos] >= '0' && Input[Pos] <= '9')
            {
                while (Pos < Input.size() && Input[Pos] >= '0' && Input[Pos] <= '9')
                    AdvanceChar();
            }
            else
            {
                Pos = Saved;
                Column = SavedCol;
            }
        }
        std::string Text(Input.substr(StartOff, Pos - StartOff));
        Out.push_back(LexToken{LexKind::Number, Text, Text, StartOff, StartLn, StartCol});
    }

    void ScanIdent(std::vector<LexToken>& Out)
    {
        std::size_t StartOff = Pos, StartLn = Line, StartCol = Column;
        while (Pos < Input.size() && IsIdentContinue(static_cast<unsigned char>(Input[Pos])))
            AdvanceChar();
        std::string Text(Input.substr(StartOff, Pos - StartOff));
        std::string Folded = Cfg.Lexer.KeywordCaseSensitive ? Text : FoldAscii(Text);
        Out.push_back(LexToken{LexKind::Ident, std::move(Text), std::move(Folded), StartOff, StartLn, StartCol});
    }

    bool TryScanSymbol(std::vector<LexToken>& Out, int& ParenDepth)
    {
        for (const auto& Sym : Cfg.Symbols)
        {
            if (Input.substr(Pos).starts_with(Sym))
            {
                std::size_t StartOff = Pos, StartLn = Line, StartCol = Column;
                for (std::size_t I = 0; I < Sym.size(); ++I)
                    AdvanceChar();
                if (Sym == "(" || Sym == "[" || Sym == "{")
                    ++ParenDepth;
                else if (Sym == ")" || Sym == "]" || Sym == "}")
                    ParenDepth = std::max(0, ParenDepth - 1);
                Out.push_back(LexToken{LexKind::Symbol, Sym, Sym, StartOff, StartLn, StartCol});
                return true;
            }
        }
        return false;
    }
};

// ============================================================================
// 2. 通用求值中间值（MatchValue：连接 PEG 匹配与 Feather AST 构造）
// ============================================================================

struct ParamData
{
    Token At;
    std::string Name;
    std::string Type;
    std::optional<Value> Default;
    bool ByRef = false;
};

struct ForeignParamData
{
    Token At;
    std::string Name; // 可为空
    std::string AbiType;
    bool ByRef = false;
};

struct CaseArmData
{
    Token At;
    std::vector<NodePtr> Labels; // 空表示 default
    NodePtr Body;
};

struct ElifData
{
    Token At;
    NodePtr Cond;
    NodePtr Body;
};

struct EnumMemberData
{
    Token At;
    std::string Name;
    NodePtr ValueExpr; // 可为空
};

struct ObjectEntryData
{
    Token At;
    std::string Key;
    NodePtr ValueExpr;
};

struct CaptureData
{
    Token At;
    std::string Name;
    NodePtr ValueExpr; // 为空表示裸捕获
    bool IsThis = false;
};

struct SuffixOpData
{
    Token At;
    bool IsIndex = false;
    std::string MemberName;
    NodePtr IndexExpr;
};

struct ClassMemberData
{
    enum class Kind
    {
        Field,
        Method,
        NestedClass,
        NestedEnum
    } MemberKind = Kind::Field;
    Visibility Access = Visibility::Public;
    NodePtr FieldNode;
    FunctionAst MethodAst;
    std::shared_ptr<ClassAst> NestedClass;
    Token EnumAt;
    std::vector<EnumMemberData> EnumMembers;
};

struct TopDeclData
{
    enum class Kind
    {
        Noop,
        Statement,
        Function,
        Class,
        Enum,
        TypeAlias,
        ForeignCallback,
        Export
    } DeclKind = Kind::Noop;
    Token At;
    NodePtr Stmt;
    FunctionAst Func;
    std::shared_ptr<ClassAst> Cls;
    std::string Name;
    std::string TypeText;
    std::vector<EnumMemberData> EnumMembers;
    std::vector<ForeignParamData> CallbackParams;
    std::string CallbackRet;
    std::shared_ptr<TopDeclData> Exported;
};

struct MatchVal;
using MatchValPtr = std::shared_ptr<MatchVal>;

struct MatchVal
{
    enum class Kind
    {
        Null,
        Bool,
        Number,
        String,
        TokenVal,
        List,
        AstNode,
        Param,
        ForeignParam,
        CaseArm,
        Elif,
        EnumMember,
        ObjectEntry,
        Capture,
        SuffixOp,
        ClassMember,
        TopDecl
    } Type = Kind::Null;

    Token At;
    bool BoolV = false;
    double NumV = 0;
    std::string StrV;
    std::vector<MatchValPtr> ListV;
    NodePtr NodeV;
    ParamData ParamV;
    ForeignParamData ForeignParamV;
    CaseArmData CaseArmV;
    ElifData ElifV;
    EnumMemberData EnumMemberV;
    ObjectEntryData ObjEntryV;
    CaptureData CaptureV;
    SuffixOpData SuffixV;
    ClassMemberData ClassMemberV;
    std::shared_ptr<TopDeclData> TopDeclV;

    static MatchValPtr Null(const Token& At = {})
    {
        auto V = std::make_shared<MatchVal>();
        V->Type = Kind::Null;
        V->At = At;
        return V;
    }
    static MatchValPtr Bool(bool B, const Token& At = {})
    {
        auto V = std::make_shared<MatchVal>();
        V->Type = Kind::Bool;
        V->BoolV = B;
        V->At = At;
        return V;
    }
    static MatchValPtr Number(double N, const Token& At = {})
    {
        auto V = std::make_shared<MatchVal>();
        V->Type = Kind::Number;
        V->NumV = N;
        V->At = At;
        return V;
    }
    static MatchValPtr String(std::string S, const Token& At = {})
    {
        auto V = std::make_shared<MatchVal>();
        V->Type = Kind::String;
        V->StrV = std::move(S);
        V->At = At;
        return V;
    }
    static MatchValPtr FromToken(const LexToken& T)
    {
        auto V = std::make_shared<MatchVal>();
        V->Type = Kind::TokenVal;
        TokenKind K = TokenKind::Name;
        if (T.Kind == LexKind::Number) K = TokenKind::Number;
        else if (T.Kind == LexKind::String) K = TokenKind::String;
        V->At = ToAstToken(T, K);
        V->StrV = T.Text;
        return V;
    }
    static MatchValPtr List(std::vector<MatchValPtr> Items, const Token& At = {})
    {
        auto V = std::make_shared<MatchVal>();
        V->Type = Kind::List;
        V->ListV = std::move(Items);
        V->At = At;
        return V;
    }
    static MatchValPtr Node(NodePtr N)
    {
        auto V = std::make_shared<MatchVal>();
        V->Type = Kind::AstNode;
        if (N)
            V->At = N->At;
        V->NodeV = std::move(N);
        return V;
    }
};

// 深拷贝 AST 节点（Packrat 记忆化命中或重用时安全）
// 为避免复杂拷贝，Packrat 仅缓存规则是否成功及消耗区间 + 语法匹配树；
// 这里采用“规则匹配成功记录 (endPos, altIndex) + 按需重建”或在解析时对纯值缓存。
// 最简高可靠方案：Packrat 缓存仅存储匹配失败（Negative Memoization）+ 匹配成功区间与命中的候选分支索引，
// 既保证 O(n) 线性时间避免指数回溯，又保证 std::unique_ptr<Node> 所有权 100% 唯一、零拷贝开销！

// ============================================================================
// 3. Packrat + Pratt 通用语法解析器与 AST 原语构造器
// ============================================================================

class GrammarEngine
{
public:
    GrammarEngine(const SyntaxConfig& Cfg, std::vector<LexToken> Tokens)
        : Cfg(Cfg), Tokens(std::move(Tokens))
    {
    }

    ParsedUnit ParseProgram()
    {
        std::size_t Pos = 0;
        auto RootVal = ParseRule("program", Pos);
        if (!RootVal)
            ReportFurthestFailure();
        if (Pos < Tokens.size() && Tokens[Pos].Kind != LexKind::End)
        {
            // 允许尾部多余换行
            while (Pos < Tokens.size() && Tokens[Pos].Kind == LexKind::Newline)
                ++Pos;
            if (Pos < Tokens.size() && Tokens[Pos].Kind != LexKind::End)
            {
                RecordFailure(Pos, "unexpected token '" + Tokens[Pos].Text + "'");
                ReportFurthestFailure();
            }
        }
        return FinalizeProgram();
    }

private:
    const SyntaxConfig& Cfg;
    std::vector<LexToken> Tokens;
    std::size_t Depth = 0;

    // 失败记忆化表：key = (rule_name, pos) -> true 表示此位置确定匹配失败
    struct MemoKey
    {
        std::string Rule;
        std::size_t Pos = 0;
        bool operator==(const MemoKey&) const = default;
    };
    struct MemoKeyHash
    {
        std::size_t operator()(const MemoKey& K) const noexcept
        {
            return std::hash<std::string>{}(K.Rule) ^ (std::hash<std::size_t>{}(K.Pos) * 1315423911u);
        }
    };
    std::unordered_set<MemoKey, MemoKeyHash> FailedRules;

    // 最远失败位置追踪
    std::size_t FurthestPos = 0;
    std::string FurthestMsg;

    // 最终收集的顶层声明列表
    std::vector<std::shared_ptr<TopDeclData>> TopDecls;

    void RecordFailure(std::size_t Pos, std::string Msg)
    {
        if (Pos >= FurthestPos)
        {
            FurthestPos = Pos;
            FurthestMsg = std::move(Msg);
        }
    }

    [[noreturn]] void ReportFurthestFailure() const
    {
        const auto& Tok = Tokens[std::min(FurthestPos, Tokens.size() - 1)];
        Fail(ToAstToken(Tok), FurthestMsg.empty() ? ("unexpected token '" + Tok.Text + "'") : FurthestMsg);
    }

    bool MatchLiteralAt(std::size_t Pos, const std::string& Lit) const
    {
        if (Pos >= Tokens.size())
            return false;
        const auto& T = Tokens[Pos];
        if (T.Kind == LexKind::End || T.Kind == LexKind::Number || T.Kind == LexKind::String ||
            T.Kind == LexKind::Newline || T.Kind == LexKind::Indent || T.Kind == LexKind::Dedent)
            return false;
        if (T.Kind == LexKind::Symbol)
            return T.Text == Lit;
        if (Cfg.Lexer.KeywordCaseSensitive)
            return T.Text == Lit;
        return T.Folded == FoldAscii(Lit);
    }

    bool IsKeywordToken(const LexToken& T) const
    {
        if (T.Kind != LexKind::Ident)
            return false;
        return Cfg.Keywords.contains(Cfg.Lexer.KeywordCaseSensitive ? T.Text : T.Folded);
    }

    bool MatchOpParts(std::size_t Pos, const std::vector<std::string>& Parts) const
    {
        if (Pos + Parts.size() > Tokens.size())
            return false;
        for (std::size_t I = 0; I < Parts.size(); ++I)
            if (!MatchLiteralAt(Pos + I, Parts[I]))
                return false;
        return true;
    }

    std::string MapTypeName(const std::string& Raw) const
    {
        std::string Key = Cfg.Lexer.KeywordCaseSensitive ? Raw : FoldAscii(Raw);
        if (auto It = Cfg.TypeMap.find(Key); It != Cfg.TypeMap.end())
            return It->second;
        return Raw;
    }

    std::string MapFfiTypeName(const std::string& Raw) const
    {
        std::string Key = Cfg.Lexer.KeywordCaseSensitive ? Raw : FoldAscii(Raw);
        if (auto It = Cfg.FfiTypeMap.find(Key); It != Cfg.FfiTypeMap.end())
            return It->second;
        return Raw;
    }

    using Bindings = std::unordered_map<std::string, MatchValPtr>;

    MatchValPtr ParseRule(const std::string& RuleName, std::size_t& Pos)
    {
        MemoKey Key{RuleName, Pos};
        if (FailedRules.contains(Key))
            return nullptr;
        auto It = Cfg.Rules.find(RuleName);
        if (It == Cfg.Rules.end())
            throw std::runtime_error("fgrammar: undefined rule '" + RuleName + "'");
        DepthGuard Guard(Depth, ToAstToken(Tokens[std::min(Pos, Tokens.size() - 1)]));

        std::size_t Start = Pos;
        for (const auto& Alt : It->second)
        {
            std::size_t TryPos = Start;
            Bindings Env;
            if (MatchPattern(*Alt.Pattern, TryPos, Env))
            {
                Token Anchor = ToAstToken(Tokens[std::min(Start, Tokens.size() - 1)]);
                auto Val = EvalEmit(*Alt.Emit, Env, Anchor);
                Pos = TryPos;
                return Val;
            }
        }
        FailedRules.insert(std::move(Key));
        RecordFailure(Start, "expected " + RuleName);
        return nullptr;
    }

    // 匹配 PEG 模式，返回是否成功；若输出主值则写入 OutVal（供 $var:pat 绑定）
    bool MatchPattern(const PatternNode& Pat, std::size_t& Pos, Bindings& Env, MatchValPtr* OutVal = nullptr)
    {
        switch (Pat.Kind)
        {
        case PatKind::Sequence:
        {
            std::size_t Saved = Pos;
            Bindings Local = Env;
            MatchValPtr LastVal;
            for (const auto& Child : Pat.Children)
            {
                MatchValPtr ChildVal;
                if (!MatchPattern(*Child, Pos, Local, &ChildVal))
                {
                    Pos = Saved;
                    return false;
                }
                if (ChildVal)
                    LastVal = std::move(ChildVal);
            }
            Env = std::move(Local);
            if (OutVal)
                *OutVal = LastVal ? LastVal : MatchVal::Bool(true, ToAstToken(Tokens[std::min(Saved, Tokens.size() - 1)]));
            return true;
        }
        case PatKind::Choice:
        {
            for (const auto& Child : Pat.Children)
            {
                std::size_t TryPos = Pos;
                Bindings Local = Env;
                MatchValPtr ChildVal;
                if (MatchPattern(*Child, TryPos, Local, &ChildVal))
                {
                    Pos = TryPos;
                    Env = std::move(Local);
                    if (OutVal)
                        *OutVal = std::move(ChildVal);
                    return true;
                }
            }
            return false;
        }
        case PatKind::Literal:
        {
            if (!MatchLiteralAt(Pos, Pat.Text))
            {
                RecordFailure(Pos, "expected '" + Pat.Text + "'");
                return false;
            }
            if (OutVal)
                *OutVal = MatchVal::FromToken(Tokens[Pos]);
            ++Pos;
            return true;
        }
        case PatKind::Builtin:
        {
            if (Pat.Text == "expr")
            {
                auto Expr = ParseExpression(Pos, 1);
                if (!Expr)
                    return false;
                if (OutVal)
                    *OutVal = MatchVal::Node(std::move(Expr));
                return true;
            }
            if (Pos >= Tokens.size())
                return false;
            const auto& T = Tokens[Pos];
            bool Ok = false;
            if (Pat.Text == "Ident")
            {
                const auto& Key = Cfg.Lexer.KeywordCaseSensitive ? T.Text : T.Folded;
                Ok = (T.Kind == LexKind::Ident &&
                      (!IsKeywordToken(T) || Cfg.TypeMap.contains(Key) || Cfg.FfiTypeMap.contains(Key)));
            }
            else if (Pat.Text == "Number")
                Ok = (T.Kind == LexKind::Number);
            else if (Pat.Text == "String")
                Ok = (T.Kind == LexKind::String);
            else if (Pat.Text == "NL")
                Ok = (T.Kind == LexKind::Newline);
            else if (Pat.Text == "INDENT")
                Ok = (T.Kind == LexKind::Indent);
            else if (Pat.Text == "DEDENT")
                Ok = (T.Kind == LexKind::Dedent);
            if (!Ok)
            {
                RecordFailure(Pos, "expected " + Pat.Text);
                return false;
            }
            if (OutVal)
                *OutVal = MatchVal::FromToken(T);
            ++Pos;
            return true;
        }
        case PatKind::RuleRef:
        {
            auto Val = ParseRule(Pat.Text, Pos);
            if (!Val)
                return false;
            if (OutVal)
                *OutVal = std::move(Val);
            return true;
        }
        case PatKind::Bind:
        {
            MatchValPtr Val;
            if (!MatchPattern(*Pat.Children[0], Pos, Env, &Val))
                return false;
            Env[Pat.Text] = Val ? Val : MatchVal::Null();
            if (OutVal)
                *OutVal = Env[Pat.Text];
            return true;
        }
        case PatKind::Optional:
        {
            std::size_t Saved = Pos;
            Bindings Local = Env;
            MatchValPtr Val;
            if (MatchPattern(*Pat.Children[0], Pos, Local, &Val))
            {
                Env = std::move(Local);
                if (OutVal)
                    *OutVal = Val ? Val : MatchVal::Bool(true);
            }
            else
            {
                Pos = Saved;
                if (OutVal)
                    *OutVal = MatchVal::Null();
            }
            return true;
        }
        case PatKind::ZeroOrMore:
        case PatKind::OneOrMore:
        {
            std::vector<MatchValPtr> Items;
            Token At = ToAstToken(Tokens[std::min(Pos, Tokens.size() - 1)]);
            while (true)
            {
                std::size_t Before = Pos;
                Bindings Local = Env;
                MatchValPtr Val;
                if (!MatchPattern(*Pat.Children[0], Pos, Local, &Val))
                {
                    Pos = Before;
                    break;
                }
                if (Pos == Before)
                    break; // 防止空匹配死循环
                Env = std::move(Local);
                Items.push_back(Val ? Val : MatchVal::Null());
            }
            if (Pat.Kind == PatKind::OneOrMore && Items.empty())
                return false;
            if (OutVal)
                *OutVal = MatchVal::List(std::move(Items), At);
            return true;
        }
        case PatKind::SepList:
        {
            std::vector<MatchValPtr> Items;
            Token At = ToAstToken(Tokens[std::min(Pos, Tokens.size() - 1)]);
            std::size_t FirstPos = Pos;
            Bindings Local = Env;
            MatchValPtr FirstVal;
            if (!MatchPattern(*Pat.Children[0], Pos, Local, &FirstVal))
            {
                Pos = FirstPos;
                return false;
            }
            Env = std::move(Local);
            Items.push_back(FirstVal ? FirstVal : MatchVal::Null());
            while (MatchLiteralAt(Pos, Pat.SepText))
            {
                std::size_t SepPos = Pos;
                ++Pos;
                Bindings NextEnv = Env;
                MatchValPtr NextVal;
                if (MatchPattern(*Pat.Children[0], Pos, NextEnv, &NextVal))
                {
                    Env = std::move(NextEnv);
                    Items.push_back(NextVal ? NextVal : MatchVal::Null());
                }
                else
                {
                    if (!Pat.AllowTrailing)
                        Pos = SepPos;
                    break;
                }
            }
            if (OutVal)
                *OutVal = MatchVal::List(std::move(Items), At);
            return true;
        }
        case PatKind::LookAhead:
        case PatKind::NotAhead:
        {
            std::size_t Saved = Pos;
            Bindings Local = Env;
            bool Matched = MatchPattern(*Pat.Children[0], Pos, Local);
            Pos = Saved;
            return Pat.Kind == PatKind::LookAhead ? Matched : !Matched;
        }
        }
        return false;
    }

    // ========================================================================
    // Pratt 表达式解析器（支持 prefix / infix / type_infix / postfix）
    // ========================================================================

    NodePtr ParseExpression(std::size_t& Pos, int MinPrec)
    {
        DepthGuard Guard(Depth, ToAstToken(Tokens[std::min(Pos, Tokens.size() - 1)]));
        auto Left = ParsePrefix(Pos);
        if (!Left)
            return nullptr;

        while (Pos < Tokens.size())
        {
            const OperatorRule* Matched = nullptr;
            for (const auto& Op : Cfg.InfixOps)
            {
                if (Op.Precedence >= MinPrec && MatchOpParts(Pos, Op.Parts))
                {
                    Matched = &Op;
                    break;
                }
            }
            if (!Matched)
                break;

            Token OpTok = ToAstToken(Tokens[Pos], Matched->Op);
            OpTok.CompoundOperator = Matched->CompoundOp;
            Pos += Matched->Parts.size();

            if (Matched->IsTypeInfix)
            {
                auto TypeVal = ParseRule("type_ref", Pos);
                if (!TypeVal)
                    return nullptr;
                auto Cast = Make(NodeKind::Cast, OpTok);
                Cast->Type = AsString(TypeVal);
                Cast->Children.push_back(std::move(Left));
                Left = ParsePostfixChain(Pos, std::move(Cast));
                continue;
            }

            int NextMin = Matched->RightAssoc ? Matched->Precedence : (Matched->Precedence + 1);
            auto Right = ParseExpression(Pos, NextMin);
            if (!Right)
                return nullptr;

            if (Matched->Op == TokenKind::Assign || Matched->Op == TokenKind::Compound)
            {
                if (Left->Kind != NodeKind::Name && Left->Kind != NodeKind::Member)
                    Fail(OpTok, "invalid assignment target");
                auto Assign = Make(NodeKind::Assign, OpTok);
                Assign->Operator = Matched->Op == TokenKind::Compound ? Matched->CompoundOp : TokenKind::Assign;
                Assign->Children.push_back(std::move(Left));
                Assign->Children.push_back(std::move(Right));
                Left = std::move(Assign);
            }
            else
            {
                auto Bin = Make(NodeKind::Binary, OpTok);
                Bin->Operator = Matched->Op;
                Bin->Children.push_back(std::move(Left));
                Bin->Children.push_back(std::move(Right));
                Left = std::move(Bin);
            }
        }
        return Left;
    }

    NodePtr ParsePrefix(std::size_t& Pos)
    {
        for (const auto& Op : Cfg.PrefixOps)
        {
            if (MatchOpParts(Pos, Op.Parts))
            {
                Token OpTok = ToAstToken(Tokens[Pos], Op.Op);
                Pos += Op.Parts.size();
                auto Operand = ParseExpression(Pos, Op.Precedence);
                if (!Operand)
                    return nullptr;
                auto Un = Make(NodeKind::Unary, OpTok);
                Un->Operator = Op.Op;
                Un->Children.push_back(std::move(Operand));
                return Un;
            }
        }
        auto AtomVal = ParseRule("atom", Pos);
        if (!AtomVal || AtomVal->Type != MatchVal::Kind::AstNode)
            return nullptr;
        return ParsePostfixChain(Pos, std::move(AtomVal->NodeV));
    }

    NodePtr ParsePostfixChain(std::size_t& Pos, NodePtr Left)
    {
        while (Left && Pos < Tokens.size())
        {
            bool MatchedAny = false;
            for (const auto& Post : Cfg.PostfixRules)
            {
                std::size_t TryPos = Pos;
                Bindings Env;
                Token Anchor = Left->At;
                if (MatchPattern(*Post.Pattern, TryPos, Env))
                {
                    Env["lhs"] = MatchVal::Node(std::move(Left));
                    auto Res = EvalEmit(*Post.Emit, Env, Anchor);
                    if (!Res || Res->Type != MatchVal::Kind::AstNode)
                        Fail(Anchor, "postfix rule '" + Post.Name + "' must emit an AST node");
                    Left = std::move(Res->NodeV);
                    Pos = TryPos;
                    MatchedAny = true;
                    break;
                }
            }
            if (!MatchedAny)
                break;
        }
        return Left;
    }

    // ========================================================================
    // Emit 求值器（白名单 AST 原语 -> Feather AST）
    // ========================================================================

    static std::string AsString(const MatchValPtr& V)
    {
        if (!V || V->Type == MatchVal::Kind::Null)
            return {};
        if (V->Type == MatchVal::Kind::String || V->Type == MatchVal::Kind::TokenVal)
            return V->StrV;
        return {};
    }

    static bool AsBool(const MatchValPtr& V, bool Default = false)
    {
        if (!V || V->Type == MatchVal::Kind::Null)
            return Default;
        if (V->Type == MatchVal::Kind::Bool)
            return V->BoolV;
        return true;
    }

    static Visibility ParseVisibility(const std::string& S)
    {
        if (S == "private") return Visibility::Private;
        if (S == "protected") return Visibility::Protected;
        return Visibility::Public;
    }

    static Value ParseNumberValue(const Token& At, std::string_view Text)
    {
        double Num = 0;
        auto Res = std::from_chars(Text.data(), Text.data() + Text.size(), Num);
        if (Res.ec != std::errc{} || Res.ptr != Text.data() + Text.size() || !std::isfinite(Num))
            Fail(At, "number out of range");
        return Value::Number(Num);
    }

    static std::optional<Value> ExtractLiteralValue(const MatchValPtr& V)
    {
        if (!V || V->Type == MatchVal::Kind::Null)
            return std::nullopt;
        if (V->Type == MatchVal::Kind::AstNode && V->NodeV && V->NodeV->Kind == NodeKind::Literal)
            return V->NodeV->Literal;
        if (V->Type == MatchVal::Kind::Bool)
            return Value::Bool(V->BoolV);
        if (V->Type == MatchVal::Kind::Number)
            return Value::Number(V->NumV);
        if (V->Type == MatchVal::Kind::String)
            return Value::String(V->StrV);
        return std::nullopt;
    }

    NodePtr EnsureBlock(MatchValPtr V, const Token& Anchor)
    {
        if (!V || V->Type == MatchVal::Kind::Null)
            return nullptr;
        if (V->Type == MatchVal::Kind::AstNode && V->NodeV)
        {
            if (V->NodeV->Kind == NodeKind::Block)
                return std::move(V->NodeV);
            auto B = Make(NodeKind::Block, V->NodeV->At);
            B->Children.push_back(std::move(V->NodeV));
            return B;
        }
        if (V->Type == MatchVal::Kind::List)
        {
            auto B = Make(NodeKind::Block, Anchor);
            for (const auto& Item : V->ListV)
            {
                if (!Item || Item->Type == MatchVal::Kind::Null)
                    continue;
                if (Item->Type == MatchVal::Kind::AstNode && Item->NodeV)
                    B->Children.push_back(std::move(Item->NodeV));
            }
            return B;
        }
        return nullptr;
    }

    MatchValPtr EvalEmit(const EmitNode& E, const Bindings& Env, const Token& Anchor)
    {
        switch (E.Kind)
        {
        case EmitKind::Null:
            return MatchVal::Null(Anchor);
        case EmitKind::Bool:
            return MatchVal::Bool(E.BoolValue, Anchor);
        case EmitKind::Number:
            return MatchVal::Number(E.NumberValue, Anchor);
        case EmitKind::String:
            return MatchVal::String(E.Text, Anchor);
        case EmitKind::VarRef:
        {
            auto It = Env.find(E.Text);
            return It != Env.end() ? It->second : MatchVal::Null(Anchor);
        }
        case EmitKind::List:
        {
            std::vector<MatchValPtr> Items;
            for (const auto& Sub : E.Items)
                Items.push_back(EvalEmit(*Sub, Env, Anchor));
            return MatchVal::List(std::move(Items), Anchor);
        }
        case EmitKind::Coalesce:
        {
            auto L = EvalEmit(*E.Items[0], Env, Anchor);
            if (L && L->Type != MatchVal::Kind::Null)
                return L;
            return EvalEmit(*E.Items[1], Env, Anchor);
        }
        case EmitKind::NotNull:
        {
            auto L = EvalEmit(*E.Items[0], Env, Anchor);
            return MatchVal::Bool(L && L->Type != MatchVal::Kind::Null, Anchor);
        }
        case EmitKind::Index:
        {
            auto L = EvalEmit(*E.Items[0], Env, Anchor);
            if (L && L->Type == MatchVal::Kind::List && E.IndexValue < L->ListV.size())
                return L->ListV[E.IndexValue];
            return MatchVal::Null(Anchor);
        }
        case EmitKind::SliceFrom:
        {
            auto L = EvalEmit(*E.Items[0], Env, Anchor);
            std::vector<MatchValPtr> Out;
            if (L && L->Type == MatchVal::Kind::List && E.IndexValue < L->ListV.size())
                for (std::size_t I = E.IndexValue; I < L->ListV.size(); ++I)
                    Out.push_back(L->ListV[I]);
            return MatchVal::List(std::move(Out), Anchor);
        }
        case EmitKind::Call:
            return EvalPrimitive(E, Env, Anchor);
        }
        return MatchVal::Null(Anchor);
    }

    MatchValPtr EvalPrimitive(const EmitNode& E, const Bindings& Env, const Token& Anchor)
    {
        std::vector<MatchValPtr> PosArgs;
        std::unordered_map<std::string, MatchValPtr> KwArgs;
        for (const auto& [K, Expr] : E.Args)
        {
            auto Val = EvalEmit(*Expr, Env, Anchor);
            if (K.empty())
                PosArgs.push_back(std::move(Val));
            else
                KwArgs[K] = std::move(Val);
        }
        auto GetArg = [&](std::string_view Name, std::size_t PosIdx) -> MatchValPtr
        {
            if (auto It = KwArgs.find(std::string(Name)); It != KwArgs.end())
                return It->second;
            if (PosIdx < PosArgs.size())
                return PosArgs[PosIdx];
            return MatchVal::Null(Anchor);
        };

        const auto& Fn = E.Text;

        // ---- 顶层程序与空操作 ----
        if (Fn == "Noop")
            return MatchVal::Null(Anchor);

        if (Fn == "Program")
        {
            auto Items = GetArg("items", 0);
            if (Items && Items->Type == MatchVal::Kind::List)
            {
                for (const auto& Item : Items->ListV)
                {
                    if (!Item || Item->Type == MatchVal::Kind::Null)
                        continue;
                    if (Item->Type == MatchVal::Kind::TopDecl && Item->TopDeclV)
                    {
                        TopDecls.push_back(Item->TopDeclV);
                    }
                    else if (Item->Type == MatchVal::Kind::AstNode && Item->NodeV)
                    {
                        auto D = std::make_shared<TopDeclData>();
                        D->DeclKind = TopDeclData::Kind::Statement;
                        D->At = Item->NodeV->At;
                        D->Stmt = std::move(Item->NodeV);
                        TopDecls.push_back(std::move(D));
                    }
                }
            }
            return MatchVal::Bool(true, Anchor);
        }

        if (Fn == "Import")
        {
            auto AliasV = GetArg("alias", 0);
            auto PathV = GetArg("path", 1);
            std::string Alias = AsString(AliasV);
            std::string Path = AsString(PathV);
            if (Path.empty())
                Path = Alias;
            Token AliasTok = AliasV && AliasV->Type != MatchVal::Kind::Null ? AliasV->At : Anchor;
            AliasTok.Kind = TokenKind::Name;
            AliasTok.Text = Alias;
            auto Binding = Make(NodeKind::Var, AliasTok);
            Binding->Name = Alias;
            auto Imp = Make(NodeKind::Import, Anchor);
            Imp->Name = Path;
            Binding->Children.push_back(std::move(Imp));
            auto D = std::make_shared<TopDeclData>();
            D->DeclKind = TopDeclData::Kind::Statement;
            D->At = AliasTok;
            D->Stmt = std::move(Binding);
            auto V = std::make_shared<MatchVal>();
            V->Type = MatchVal::Kind::TopDecl;
            V->At = AliasTok;
            V->TopDeclV = std::move(D);
            return V;
        }

        if (Fn == "Export")
        {
            auto Inner = GetArg("decl", 0);
            auto D = std::make_shared<TopDeclData>();
            D->DeclKind = TopDeclData::Kind::Export;
            D->At = Anchor;
            if (Inner && Inner->Type == MatchVal::Kind::TopDecl)
                D->Exported = Inner->TopDeclV;
            else if (Inner && Inner->Type == MatchVal::Kind::AstNode && Inner->NodeV)
            {
                auto Sub = std::make_shared<TopDeclData>();
                Sub->DeclKind = TopDeclData::Kind::Statement;
                Sub->At = Inner->NodeV->At;
                Sub->Stmt = std::move(Inner->NodeV);
                D->Exported = std::move(Sub);
            }
            auto V = std::make_shared<MatchVal>();
            V->Type = MatchVal::Kind::TopDecl;
            V->At = Anchor;
            V->TopDeclV = std::move(D);
            return V;
        }

        if (Fn == "TypeAlias")
        {
            auto NameV = GetArg("name", 0);
            auto TypeV = GetArg("type", 1);
            auto D = std::make_shared<TopDeclData>();
            D->DeclKind = TopDeclData::Kind::TypeAlias;
            D->At = NameV ? NameV->At : Anchor;
            D->Name = AsString(NameV);
            D->At.Text = D->Name;
            D->TypeText = AsString(TypeV);
            auto V = std::make_shared<MatchVal>();
            V->Type = MatchVal::Kind::TopDecl;
            V->At = D->At;
            V->TopDeclV = std::move(D);
            return V;
        }

        // ---- 参数与函数 ----
        if (Fn == "Param")
        {
            auto NameV = GetArg("name", 0);
            auto TypeV = GetArg("type", 1);
            auto DefV = GetArg("default", 2);
            auto RefV = GetArg("byref", 3);
            auto V = std::make_shared<MatchVal>();
            V->Type = MatchVal::Kind::Param;
            V->At = NameV ? NameV->At : Anchor;
            V->ParamV.At = V->At;
            V->ParamV.Name = AsString(NameV);
            V->ParamV.Type = AsString(TypeV);
            V->ParamV.Default = ExtractLiteralValue(DefV);
            V->ParamV.ByRef = AsBool(RefV, false);
            return V;
        }

        if (Fn == "Function")
        {
            auto NameV = GetArg("name", 0);
            auto ParamsV = GetArg("params", 1);
            auto RetV = GetArg("return_type", 2);
            auto BodyV = GetArg("body", 3);
            FunctionAst F;
            F.At = NameV ? NameV->At : Anchor;
            F.Name = AsString(NameV);
            F.ReturnType = AsString(RetV);
            PopulateParams(F, ParamsV);
            F.Body = EnsureBlock(BodyV, Anchor);
            if (!F.Body)
                F.Body = Make(NodeKind::Block, Anchor);
            auto D = std::make_shared<TopDeclData>();
            D->DeclKind = TopDeclData::Kind::Function;
            D->At = F.At;
            D->Name = F.Name;
            D->Func = std::move(F);
            auto V = std::make_shared<MatchVal>();
            V->Type = MatchVal::Kind::TopDecl;
            V->At = D->At;
            V->TopDeclV = std::move(D);
            return V;
        }

        // ---- FFI 声明 ----
        if (Fn == "ForeignParam")
        {
            auto NameV = GetArg("name", 0);
            auto TypeV = GetArg("type", 1);
            auto RefV = GetArg("byref", 2);
            auto V = std::make_shared<MatchVal>();
            V->Type = MatchVal::Kind::ForeignParam;
            V->At = TypeV ? TypeV->At : Anchor;
            V->ForeignParamV.At = V->At;
            V->ForeignParamV.Name = AsString(NameV);
            V->ForeignParamV.AbiType = AsString(TypeV);
            V->ForeignParamV.ByRef = AsBool(RefV, false);
            return V;
        }

        if (Fn == "ForeignFunction")
        {
            auto NameV = GetArg("name", 0);
            auto LibV = GetArg("lib", 1);
            auto SymV = GetArg("symbol", 2);
            auto ParamsV = GetArg("params", 3);
            auto RetV = GetArg("return_type", 4);
            auto D = std::make_shared<TopDeclData>();
            D->DeclKind = TopDeclData::Kind::Function;
            D->At = NameV ? NameV->At : Anchor;
            D->Name = AsString(NameV);
            D->Func.At = D->At;
            D->Func.Name = D->Name;
            // 暂存原始 lib/symbol/abi 信息在 ForeignSignature 前缀中，FinalizeProgram 时等 CallbackTypes 就绪后统一校验组装
            D->TypeText = AsString(LibV) + '\0' + AsString(SymV);
            D->CallbackRet = AsString(RetV);
            if (ParamsV && ParamsV->Type == MatchVal::Kind::List)
                for (const auto& P : ParamsV->ListV)
                    if (P && P->Type == MatchVal::Kind::ForeignParam)
                        D->CallbackParams.push_back(P->ForeignParamV);
            D->Func.Body = Make(NodeKind::Block, D->At);
            auto V = std::make_shared<MatchVal>();
            V->Type = MatchVal::Kind::TopDecl;
            V->At = D->At;
            V->TopDeclV = std::move(D);
            return V;
        }

        if (Fn == "ForeignCallback")
        {
            auto NameV = GetArg("name", 0);
            auto ParamsV = GetArg("params", 1);
            auto RetV = GetArg("return_type", 2);
            auto D = std::make_shared<TopDeclData>();
            D->DeclKind = TopDeclData::Kind::ForeignCallback;
            D->At = NameV ? NameV->At : Anchor;
            D->Name = AsString(NameV);
            D->At.Text = D->Name;
            D->CallbackRet = AsString(RetV);
            if (ParamsV && ParamsV->Type == MatchVal::Kind::List)
                for (const auto& P : ParamsV->ListV)
                    if (P && P->Type == MatchVal::Kind::ForeignParam)
                        D->CallbackParams.push_back(P->ForeignParamV);
            auto V = std::make_shared<MatchVal>();
            V->Type = MatchVal::Kind::TopDecl;
            V->At = D->At;
            V->TopDeclV = std::move(D);
            return V;
        }

        // ---- 类、接口、枚举 ----
        if (Fn == "EnumMember")
        {
            auto NameV = GetArg("name", 0);
            auto ValV = GetArg("value", 1);
            auto V = std::make_shared<MatchVal>();
            V->Type = MatchVal::Kind::EnumMember;
            V->At = NameV ? NameV->At : Anchor;
            V->EnumMemberV.At = V->At;
            V->EnumMemberV.Name = AsString(NameV);
            if (ValV && ValV->Type == MatchVal::Kind::AstNode)
                V->EnumMemberV.ValueExpr = std::move(ValV->NodeV);
            return V;
        }

        if (Fn == "Enum")
        {
            auto NameV = GetArg("name", 0);
            auto MembersV = GetArg("members", 1);
            auto D = std::make_shared<TopDeclData>();
            D->DeclKind = TopDeclData::Kind::Enum;
            D->At = NameV ? NameV->At : Anchor;
            D->Name = AsString(NameV);
            D->At.Text = D->Name;
            if (MembersV && MembersV->Type == MatchVal::Kind::List)
                for (const auto& M : MembersV->ListV)
                    if (M && M->Type == MatchVal::Kind::EnumMember)
                        D->EnumMembers.push_back(std::move(M->EnumMemberV));
            auto V = std::make_shared<MatchVal>();
            V->Type = MatchVal::Kind::TopDecl;
            V->At = D->At;
            V->TopDeclV = std::move(D);
            return V;
        }

        if (Fn == "Field")
        {
            auto NameV = GetArg("name", 0);
            auto TypeV = GetArg("type", 1);
            auto InitV = GetArg("init", 2);
            auto AccV = GetArg("access", 3);
            auto Field = Make(NodeKind::Var, NameV ? NameV->At : Anchor);
            Field->Name = AsString(NameV);
            Field->Type = AsString(TypeV);
            if (InitV && InitV->Type == MatchVal::Kind::AstNode && InitV->NodeV)
                Field->Children.push_back(std::move(InitV->NodeV));
            auto V = std::make_shared<MatchVal>();
            V->Type = MatchVal::Kind::ClassMember;
            V->At = Field->At;
            V->ClassMemberV.MemberKind = ClassMemberData::Kind::Field;
            V->ClassMemberV.Access = ParseVisibility(AsString(AccV));
            V->ClassMemberV.FieldNode = std::move(Field);
            return V;
        }

        if (Fn == "Method" || Fn == "Constructor" || Fn == "MetaMethod")
        {
            FunctionAst M;
            Visibility Acc = Visibility::Public;
            if (Fn == "Constructor")
            {
                M.At = Anchor;
                M.Name = "#ctor";
                M.ReturnType = "void";
                PopulateParams(M, GetArg("params", 0));
                M.Body = EnsureBlock(GetArg("body", 1), Anchor);
                Acc = ParseVisibility(AsString(GetArg("access", 2)));
            }
            else if (Fn == "MetaMethod")
            {
                auto KindS = AsString(GetArg("kind", 0));
                if (KindS != "index" && KindS != "index_set" && KindS != "call")
                    Fail(Anchor, "unknown metamethod kind: " + KindS);
                M.At = Anchor;
                M.Name = "meta:" + KindS;
                PopulateParams(M, GetArg("params", 1));
                M.ReturnType = AsString(GetArg("return_type", 2));
                M.Body = EnsureBlock(GetArg("body", 3), Anchor);
                M.Override = AsBool(GetArg("override", 4), false);
            }
            else
            {
                auto NameV = GetArg("name", 0);
                M.At = NameV ? NameV->At : Anchor;
                M.Name = AsString(NameV);
                PopulateParams(M, GetArg("params", 1));
                M.ReturnType = AsString(GetArg("return_type", 2));
                M.Body = EnsureBlock(GetArg("body", 3), Anchor);
                Acc = ParseVisibility(AsString(GetArg("access", 4)));
                M.Static = AsBool(GetArg("static", 5), false);
                M.Override = AsBool(GetArg("override", 6), false);
            }
            auto V = std::make_shared<MatchVal>();
            V->Type = MatchVal::Kind::ClassMember;
            V->At = M.At;
            V->ClassMemberV.MemberKind = ClassMemberData::Kind::Method;
            V->ClassMemberV.Access = Acc;
            V->ClassMemberV.MethodAst = std::move(M);
            return V;
        }

        if (Fn == "Class" || Fn == "Interface")
        {
            const bool IsIface = (Fn == "Interface");
            auto NameV = GetArg("name", 0);
            auto TpV = GetArg("type_params", 1);
            auto Cls = std::make_shared<ClassAst>();
            Cls->At = NameV ? NameV->At : Anchor;
            Cls->At.Text = AsString(NameV);
            Cls->Interface = IsIface;
            if (TpV && TpV->Type == MatchVal::Kind::List)
                for (const auto& Tp : TpV->ListV)
                    Cls->TypeParameters.push_back(AsString(Tp));
            if (IsIface)
            {
                auto BasesV = GetArg("bases", 2);
                if (BasesV && BasesV->Type == MatchVal::Kind::List)
                    for (const auto& B : BasesV->ListV)
                        Cls->Interfaces.push_back(AsString(B));
            }
            else
            {
                Cls->Parent = AsString(GetArg("parent", 2));
                auto IfacesV = GetArg("interfaces", 3);
                if (IfacesV && IfacesV->Type == MatchVal::Kind::List)
                    for (const auto& I : IfacesV->ListV)
                        if (auto S = AsString(I); !S.empty())
                            Cls->Interfaces.push_back(std::move(S));
            }
            auto MembersV = GetArg("members", IsIface ? 3 : 4);
            if (MembersV && MembersV->Type == MatchVal::Kind::List)
            {
                for (const auto& Item : MembersV->ListV)
                {
                    if (!Item || Item->Type == MatchVal::Kind::Null)
                        continue;
                    if (Item->Type == MatchVal::Kind::ClassMember)
                    {
                        auto& CM = Item->ClassMemberV;
                        if (CM.MemberKind == ClassMemberData::Kind::Field && CM.FieldNode)
                        {
                            if (CM.Access != Visibility::Public)
                                Cls->Access.emplace(CM.FieldNode->Name, MemberAccess{CM.Access, Cls->At.Text});
                            Cls->Fields.push_back(std::move(CM.FieldNode));
                        }
                        else if (CM.MemberKind == ClassMemberData::Kind::Method)
                        {
                            if (CM.Access != Visibility::Public)
                                Cls->Access.emplace(CM.MethodAst.Name, MemberAccess{CM.Access, Cls->At.Text});
                            Cls->Methods.push_back(std::move(CM.MethodAst));
                        }
                    }
                    else if (Item->Type == MatchVal::Kind::TopDecl && Item->TopDeclV)
                    {
                        // 嵌套类/枚举：附加到 TopDecls 中并带外层类名前缀
                        auto Nested = Item->TopDeclV;
                        if (Nested->DeclKind == TopDeclData::Kind::Class && Nested->Cls)
                        {
                            Nested->Name = Cls->At.Text + "." + Nested->Cls->At.Text;
                            Nested->Cls->At.Text = Nested->Name;
                            TopDecls.push_back(std::move(Nested));
                        }
                        else if (Nested->DeclKind == TopDeclData::Kind::Enum)
                        {
                            Nested->Name = Cls->At.Text + "." + Nested->Name;
                            Nested->At.Text = Nested->Name;
                            TopDecls.push_back(std::move(Nested));
                        }
                    }
                }
            }
            auto D = std::make_shared<TopDeclData>();
            D->DeclKind = TopDeclData::Kind::Class;
            D->At = Cls->At;
            D->Name = Cls->At.Text;
            D->Cls = std::move(Cls);
            auto V = std::make_shared<MatchVal>();
            V->Type = MatchVal::Kind::TopDecl;
            V->At = D->At;
            V->TopDeclV = std::move(D);
            return V;
        }

        // ---- 语句与控制流 ----
        if (Fn == "Block")
        {
            auto B = EnsureBlock(GetArg("stmts", 0), Anchor);
            if (!B)
                B = Make(NodeKind::Block, Anchor);
            return MatchVal::Node(std::move(B));
        }

        if (Fn == "Var")
        {
            auto NameV = GetArg("name", 0);
            auto TypeV = GetArg("type", 1);
            auto InitV = GetArg("init", 2);
            auto N = Make(NodeKind::Var, NameV ? NameV->At : Anchor);
            N->Name = AsString(NameV);
            N->Type = AsString(TypeV);
            if (InitV && InitV->Type == MatchVal::Kind::AstNode && InitV->NodeV)
                N->Children.push_back(std::move(InitV->NodeV));
            return MatchVal::Node(std::move(N));
        }

        if (Fn == "ExprStmt")
        {
            auto EV = GetArg("expr", 0);
            auto N = Make(NodeKind::Expression, EV ? EV->At : Anchor);
            if (EV && EV->Type == MatchVal::Kind::AstNode && EV->NodeV)
                N->Children.push_back(std::move(EV->NodeV));
            return MatchVal::Node(std::move(N));
        }

        if (Fn == "Assign")
        {
            auto TargetV = GetArg("target", 0);
            auto ValV = GetArg("value", 1);
            if (!TargetV || TargetV->Type != MatchVal::Kind::AstNode || !TargetV->NodeV)
                Fail(Anchor, "invalid assignment target");
            if (TargetV->NodeV->Kind != NodeKind::Name && TargetV->NodeV->Kind != NodeKind::Member)
                Fail(TargetV->NodeV->At, "invalid assignment target");
            auto Assign = Make(NodeKind::Assign, Anchor);
            Assign->Operator = TokenKind::Assign;
            Assign->Children.push_back(std::move(TargetV->NodeV));
            if (ValV && ValV->Type == MatchVal::Kind::AstNode && ValV->NodeV)
                Assign->Children.push_back(std::move(ValV->NodeV));
            auto Stmt = Make(NodeKind::Expression, Anchor);
            Stmt->Children.push_back(std::move(Assign));
            return MatchVal::Node(std::move(Stmt));
        }

        if (Fn == "Return")
        {
            auto ValV = GetArg("value", 0);
            auto N = Make(NodeKind::Return, Anchor);
            if (ValV && ValV->Type == MatchVal::Kind::AstNode && ValV->NodeV)
                N->Children.push_back(std::move(ValV->NodeV));
            return MatchVal::Node(std::move(N));
        }

        if (Fn == "Elif")
        {
            auto CondV = GetArg("cond", 0);
            auto BodyV = GetArg("body", 1);
            auto V = std::make_shared<MatchVal>();
            V->Type = MatchVal::Kind::Elif;
            V->At = Anchor;
            V->ElifV.At = Anchor;
            if (CondV && CondV->Type == MatchVal::Kind::AstNode)
                V->ElifV.Cond = std::move(CondV->NodeV);
            V->ElifV.Body = EnsureBlock(BodyV, Anchor);
            return V;
        }

        if (Fn == "If")
        {
            auto CondV = GetArg("cond", 0);
            auto ThenV = GetArg("then", 1);
            auto ElifsV = GetArg("elifs", 2);
            auto ElseV = GetArg("else", 3);
            NodePtr ElseNode = EnsureBlock(ElseV, Anchor);
            if (ElifsV && ElifsV->Type == MatchVal::Kind::List)
            {
                for (auto It = ElifsV->ListV.rbegin(); It != ElifsV->ListV.rend(); ++It)
                {
                    if (!*It || (*It)->Type != MatchVal::Kind::Elif)
                        continue;
                    auto EIf = Make(NodeKind::If, (*It)->ElifV.At);
                    EIf->Children.push_back(std::move((*It)->ElifV.Cond));
                    EIf->Children.push_back(std::move((*It)->ElifV.Body));
                    if (ElseNode)
                        EIf->Children.push_back(std::move(ElseNode));
                    ElseNode = std::move(EIf);
                }
            }
            auto RootIf = Make(NodeKind::If, Anchor);
            if (CondV && CondV->Type == MatchVal::Kind::AstNode && CondV->NodeV)
                RootIf->Children.push_back(std::move(CondV->NodeV));
            RootIf->Children.push_back(EnsureBlock(ThenV, Anchor));
            if (ElseNode)
                RootIf->Children.push_back(std::move(ElseNode));
            return MatchVal::Node(std::move(RootIf));
        }

        if (Fn == "While")
        {
            auto LabelV = GetArg("label", 0);
            auto CondV = GetArg("cond", 1);
            auto BodyV = GetArg("body", 2);
            auto N = Make(NodeKind::While, Anchor);
            N->Name = AsString(LabelV);
            if (CondV && CondV->Type == MatchVal::Kind::AstNode && CondV->NodeV)
                N->Children.push_back(std::move(CondV->NodeV));
            N->Children.push_back(EnsureBlock(BodyV, Anchor));
            return MatchVal::Node(std::move(N));
        }

        if (Fn == "ForRange")
        {
            // 脱糖为：Block([Var(var = start), For(var < stop, Block([Expr(var = var + step)]), body)])
            auto LabelV = GetArg("label", 0);
            auto VarV = GetArg("var", 1);
            auto StartV = GetArg("start", 2);
            auto StopV = GetArg("stop", 3);
            auto StepV = GetArg("step", 4);
            auto BodyV = GetArg("body", 5);
            std::string VarName = AsString(VarV);
            Token VarTok = VarV ? VarV->At : Anchor;
            VarTok.Kind = TokenKind::Name;
            VarTok.Text = VarName;

            auto MakeExprFromVal = [&](const MatchValPtr& Val, double DefaultNum) -> NodePtr
            {
                if (Val && Val->Type == MatchVal::Kind::AstNode && Val->NodeV)
                    return std::move(Val->NodeV);
                auto Lit = Make(NodeKind::Literal, Anchor);
                Lit->Literal = Value::Number(Val && Val->Type == MatchVal::Kind::Number ? Val->NumV : DefaultNum);
                return Lit;
            };

            auto Scope = Make(NodeKind::Block, Anchor);
            auto InitVar = Make(NodeKind::Var, VarTok);
            InitVar->Name = VarName;
            InitVar->Children.push_back(MakeExprFromVal(StartV, 0));
            Scope->Children.push_back(std::move(InitVar));

            auto Loop = Make(NodeKind::For, Anchor);
            Loop->Name = AsString(LabelV);

            // cond: var < stop (或 inclusive=true 时 var <= stop)
            auto Cond = Make(NodeKind::Binary, Anchor);
            Cond->Operator = AsBool(GetArg("inclusive", 6)) ? TokenKind::LessEqual : TokenKind::Less;
            auto LhsCond = Make(NodeKind::Name, VarTok);
            LhsCond->Name = VarName;
            Cond->Children.push_back(std::move(LhsCond));
            Cond->Children.push_back(MakeExprFromVal(StopV, 0));
            Loop->Children.push_back(std::move(Cond));

            // update: Block([Expr(Assign(var, var + step))])
            auto UpdateBlock = Make(NodeKind::Block, Anchor);
            auto UpdateStmt = Make(NodeKind::Expression, Anchor);
            auto Assign = Make(NodeKind::Assign, Anchor);
            Assign->Operator = TokenKind::Assign;
            auto TargetName = Make(NodeKind::Name, VarTok);
            TargetName->Name = VarName;
            auto Add = Make(NodeKind::Binary, Anchor);
            Add->Operator = TokenKind::Plus;
            auto ReadName = Make(NodeKind::Name, VarTok);
            ReadName->Name = VarName;
            Add->Children.push_back(std::move(ReadName));
            Add->Children.push_back(MakeExprFromVal(StepV, 1));
            Assign->Children.push_back(std::move(TargetName));
            Assign->Children.push_back(std::move(Add));
            UpdateStmt->Children.push_back(std::move(Assign));
            UpdateBlock->Children.push_back(std::move(UpdateStmt));
            Loop->Children.push_back(std::move(UpdateBlock));

            Loop->Children.push_back(EnsureBlock(BodyV, Anchor));
            Scope->Children.push_back(std::move(Loop));
            return MatchVal::Node(std::move(Scope));
        }

        if (Fn == "Break" || Fn == "Continue")
        {
            auto N = Make(Fn == "Break" ? NodeKind::Break : NodeKind::Continue, Anchor);
            N->Name = AsString(GetArg("label", 0));
            return MatchVal::Node(std::move(N));
        }

        if (Fn == "Throw")
        {
            auto EV = GetArg("expr", 0);
            auto N = Make(NodeKind::Throw, Anchor);
            if (EV && EV->Type == MatchVal::Kind::AstNode && EV->NodeV)
                N->Children.push_back(std::move(EV->NodeV));
            return MatchVal::Node(std::move(N));
        }

        if (Fn == "Try")
        {
            auto BodyV = GetArg("body", 0);
            auto CatchNameV = GetArg("catch_name", 1);
            auto CatchBodyV = GetArg("catch_body", 2);
            auto FinBodyV = GetArg("finally_body", 3);
            auto N = Make(NodeKind::Try, Anchor);
            N->Children.push_back(EnsureBlock(BodyV, Anchor));
            auto CatchName = AsString(CatchNameV);
            if (!CatchName.empty())
            {
                N->Name = CatchName;
                auto CB = EnsureBlock(CatchBodyV, Anchor);
                N->Children.push_back(CB ? std::move(CB) : Make(NodeKind::Block, Anchor));
            }
            if (auto FB = EnsureBlock(FinBodyV, Anchor))
            {
                N->HasFinally = true;
                N->Children.push_back(std::move(FB));
            }
            else if (N->Name.empty())
            {
                Fail(Anchor, "expected catch or finally after try block");
            }
            return MatchVal::Node(std::move(N));
        }

        if (Fn == "CaseArm")
        {
            auto LabelsV = GetArg("labels", 0);
            auto BodyV = GetArg("body", 1);
            auto V = std::make_shared<MatchVal>();
            V->Type = MatchVal::Kind::CaseArm;
            V->At = Anchor;
            V->CaseArmV.At = Anchor;
            if (LabelsV && LabelsV->Type == MatchVal::Kind::List)
                for (const auto& L : LabelsV->ListV)
                    if (L && L->Type == MatchVal::Kind::AstNode && L->NodeV)
                        V->CaseArmV.Labels.push_back(std::move(L->NodeV));
            V->CaseArmV.Body = EnsureBlock(BodyV, Anchor);
            return V;
        }

        if (Fn == "SelectStmt" || Fn == "SelectExpr")
        {
            bool ValueForm = (Fn == "SelectExpr");
            auto ValV = GetArg("value", 0);
            auto CasesV = GetArg("cases", 1);
            auto DefV = GetArg("default", 2);
            auto Sel = Make(ValueForm ? NodeKind::SelectValue : NodeKind::Select, Anchor);
            if (ValV && ValV->Type == MatchVal::Kind::AstNode && ValV->NodeV)
                Sel->Children.push_back(std::move(ValV->NodeV));
            if (CasesV && CasesV->Type == MatchVal::Kind::List)
            {
                for (const auto& C : CasesV->ListV)
                {
                    if (!C || C->Type != MatchVal::Kind::CaseArm)
                        continue;
                    auto Arm = Make(NodeKind::Case, C->CaseArmV.At);
                    for (auto& Lbl : C->CaseArmV.Labels)
                    {
                        auto LNode = Make(NodeKind::Case, Lbl->At);
                        LNode->Children.push_back(std::move(Lbl));
                        Arm->Children.push_back(std::move(LNode));
                    }
                    Arm->Children.push_back(C->CaseArmV.Body ? std::move(C->CaseArmV.Body)
                                                             : Make(NodeKind::Block, C->CaseArmV.At));
                    Sel->Children.push_back(std::move(Arm));
                }
            }
            if (auto DefBlock = EnsureBlock(DefV, Anchor))
            {
                Sel->Exhaustive = true;
                auto Arm = Make(NodeKind::Case, DefBlock->At);
                Arm->Children.push_back(Make(NodeKind::Case, DefBlock->At)); // 空 children 表示 default
                Arm->Children.push_back(std::move(DefBlock));
                Sel->Children.push_back(std::move(Arm));
            }
            return MatchVal::Node(std::move(Sel));
        }

        if (Fn == "Out")
        {
            auto ValV = GetArg("value", 0);
            auto N = Make(NodeKind::Out, Anchor);
            if (ValV && ValV->Type == MatchVal::Kind::AstNode && ValV->NodeV)
                N->Children.push_back(std::move(ValV->NodeV));
            return MatchVal::Node(std::move(N));
        }

        // ---- 表达式与字面量 ----
        if (Fn == "Literal")
        {
            auto TokV = GetArg("tok", 0);
            Token At = TokV ? TokV->At : Anchor;
            auto N = Make(NodeKind::Literal, At);
            if (TokV && TokV->Type == MatchVal::Kind::TokenVal)
            {
                if (At.Kind == TokenKind::Number)
                    N->Literal = ParseNumberValue(At, TokV->StrV);
                else
                    N->Literal = Value::String(TokV->StrV);
            }
            else if (TokV && TokV->Type == MatchVal::Kind::Number)
                N->Literal = Value::Number(TokV->NumV);
            else if (TokV && TokV->Type == MatchVal::Kind::String)
                N->Literal = Value::String(TokV->StrV);
            return MatchVal::Node(std::move(N));
        }

        if (Fn == "Bool")
        {
            auto N = Make(NodeKind::Literal, Anchor);
            N->Literal = Value::Bool(AsBool(GetArg("v", 0), false));
            return MatchVal::Node(std::move(N));
        }

        if (Fn == "Null")
        {
            auto N = Make(NodeKind::Literal, Anchor);
            N->Literal = {};
            return MatchVal::Node(std::move(N));
        }

        if (Fn == "Name")
        {
            auto IdV = GetArg("id", 0);
            Token At = IdV ? IdV->At : Anchor;
            At.Kind = TokenKind::Name;
            auto N = Make(NodeKind::Name, At);
            N->Name = AsString(IdV);
            return MatchVal::Node(std::move(N));
        }

        if (Fn == "This")
        {
            Token At = Anchor;
            At.Kind = TokenKind::This;
            At.Text = "this";
            auto N = Make(NodeKind::Name, At);
            N->Name = "this";
            return MatchVal::Node(std::move(N));
        }

        if (Fn == "Super")
        {
            Token At = Anchor;
            At.Kind = TokenKind::Super;
            At.Text = "super";
            auto N = Make(NodeKind::Name, At);
            N->Name = "super";
            return MatchVal::Node(std::move(N));
        }

        if (Fn == "Member")
        {
            auto TargetV = GetArg("target", 0);
            auto NameV = GetArg("name", 1);
            std::string MemberName = AsString(NameV);
            Token DotTok = Anchor;
            DotTok.Kind = TokenKind::Dot;
            if (!TargetV || TargetV->Type == MatchVal::Kind::Null)
            {
                // 用于 lvalue_suffix 延迟挂载
                auto V = std::make_shared<MatchVal>();
                V->Type = MatchVal::Kind::SuffixOp;
                V->At = DotTok;
                V->SuffixV.At = DotTok;
                V->SuffixV.IsIndex = false;
                V->SuffixV.MemberName = std::move(MemberName);
                return V;
            }
            auto N = Make(NodeKind::Member, DotTok);
            N->Children.push_back(std::move(TargetV->NodeV));
            Token KeyTok = NameV ? NameV->At : Anchor;
            KeyTok.Text = MemberName;
            auto Key = Make(NodeKind::Literal, KeyTok);
            Key->Literal = Value::String(MemberName);
            N->Children.push_back(std::move(Key));
            return MatchVal::Node(std::move(N));
        }

        if (Fn == "Index")
        {
            auto TargetV = GetArg("target", 0);
            auto IdxV = GetArg("index", 1);
            Token BrkTok = Anchor;
            BrkTok.Kind = TokenKind::LeftBracket;
            if (!TargetV || TargetV->Type == MatchVal::Kind::Null)
            {
                auto V = std::make_shared<MatchVal>();
                V->Type = MatchVal::Kind::SuffixOp;
                V->At = BrkTok;
                V->SuffixV.At = BrkTok;
                V->SuffixV.IsIndex = true;
                if (IdxV && IdxV->Type == MatchVal::Kind::AstNode)
                    V->SuffixV.IndexExpr = std::move(IdxV->NodeV);
                return V;
            }
            auto N = Make(NodeKind::Member, BrkTok);
            N->Children.push_back(std::move(TargetV->NodeV));
            if (IdxV && IdxV->Type == MatchVal::Kind::AstNode && IdxV->NodeV)
                N->Children.push_back(std::move(IdxV->NodeV));
            return MatchVal::Node(std::move(N));
        }

        if (Fn == "ApplyChain")
        {
            auto BaseV = GetArg("base", 0);
            auto ChainV = GetArg("chain", 1);
            if (!BaseV || BaseV->Type != MatchVal::Kind::AstNode)
                return MatchVal::Null(Anchor);
            NodePtr Cur = std::move(BaseV->NodeV);
            if (ChainV && ChainV->Type == MatchVal::Kind::List)
            {
                for (const auto& Step : ChainV->ListV)
                {
                    if (!Step || Step->Type != MatchVal::Kind::SuffixOp)
                        continue;
                    auto M = Make(NodeKind::Member, Step->SuffixV.At);
                    M->Children.push_back(std::move(Cur));
                    if (Step->SuffixV.IsIndex)
                    {
                        M->Children.push_back(std::move(Step->SuffixV.IndexExpr));
                    }
                    else
                    {
                        Token KTok = Step->SuffixV.At;
                        KTok.Text = Step->SuffixV.MemberName;
                        auto Key = Make(NodeKind::Literal, KTok);
                        Key->Literal = Value::String(Step->SuffixV.MemberName);
                        M->Children.push_back(std::move(Key));
                    }
                    Cur = std::move(M);
                }
            }
            return MatchVal::Node(std::move(Cur));
        }

        if (Fn == "Arg")
        {
            auto ValV = GetArg("value", 0);
            bool Ref = AsBool(GetArg("byref", 1), false);
            if (ValV && ValV->Type == MatchVal::Kind::AstNode && ValV->NodeV)
            {
                if (Ref && ValV->NodeV->Kind != NodeKind::Name)
                    Fail(ValV->NodeV->At, "byref requires a local variable");
                ValV->NodeV->ByRef = Ref;
            }
            return ValV;
        }

        if (Fn == "Call")
        {
            auto CalleeV = GetArg("callee", 0);
            auto ArgsV = GetArg("args", 1);
            auto N = Make(NodeKind::Call, Anchor);
            if (CalleeV && CalleeV->Type == MatchVal::Kind::AstNode && CalleeV->NodeV)
                N->Children.push_back(std::move(CalleeV->NodeV));
            if (ArgsV && ArgsV->Type == MatchVal::Kind::List)
                for (const auto& A : ArgsV->ListV)
                    if (A && A->Type == MatchVal::Kind::AstNode && A->NodeV)
                        N->Children.push_back(std::move(A->NodeV));
            return MatchVal::Node(std::move(N));
        }

        if (Fn == "TypeArgs")
        {
            auto TargetV = GetArg("target", 0);
            auto ArgsV = GetArg("args", 1);
            if (TargetV && TargetV->Type == MatchVal::Kind::AstNode && TargetV->NodeV)
            {
                std::string TArgs = "<";
                if (ArgsV && ArgsV->Type == MatchVal::Kind::List)
                {
                    for (std::size_t I = 0; I < ArgsV->ListV.size(); ++I)
                    {
                        if (I > 0) TArgs += ",";
                        TArgs += AsString(ArgsV->ListV[I]);
                    }
                }
                TArgs += ">";
                TargetV->NodeV->TypeArguments = std::move(TArgs);
            }
            return TargetV;
        }

        if (Fn == "Unary")
        {
            auto [Op, _] = ParseOperatorKind(AsString(GetArg("op", 0)));
            auto Val = GetArg("value", 1);
            Token OpTok = Anchor;
            OpTok.Kind = Op;
            auto Un = Make(NodeKind::Unary, OpTok);
            Un->Operator = Op;
            if (Val && Val->Type == MatchVal::Kind::AstNode && Val->NodeV)
                Un->Children.push_back(std::move(Val->NodeV));
            return MatchVal::Node(std::move(Un));
        }

        if (Fn == "Binary")
        {
            auto [Op, _] = ParseOperatorKind(AsString(GetArg("op", 0)));
            auto Left = GetArg("left", 1);
            auto Right = GetArg("right", 2);
            Token OpTok = Anchor;
            OpTok.Kind = Op;
            auto Bin = Make(NodeKind::Binary, OpTok);
            Bin->Operator = Op;
            if (Left && Left->Type == MatchVal::Kind::AstNode && Left->NodeV)
                Bin->Children.push_back(std::move(Left->NodeV));
            if (Right && Right->Type == MatchVal::Kind::AstNode && Right->NodeV)
                Bin->Children.push_back(std::move(Right->NodeV));
            return MatchVal::Node(std::move(Bin));
        }

        if (Fn == "TypeOp")
        {
            auto [Op, _] = ParseOperatorKind(AsString(GetArg("op", 0)));
            auto Left = GetArg("left", 1);
            Token OpTok = Anchor;
            OpTok.Kind = Op;
            auto Cast = Make(NodeKind::Cast, OpTok);
            Cast->Type = AsString(GetArg("type", 2));
            if (Left && Left->Type == MatchVal::Kind::AstNode && Left->NodeV)
                Cast->Children.push_back(std::move(Left->NodeV));
            return MatchVal::Node(std::move(Cast));
        }

        if (Fn == "ByteCast")
        {
            auto EV = GetArg("expr", 0);
            auto N = Make(NodeKind::Byte, Anchor);
            if (EV && EV->Type == MatchVal::Kind::AstNode && EV->NodeV)
                N->Children.push_back(std::move(EV->NodeV));
            return MatchVal::Node(std::move(N));
        }

        if (Fn == "NewObject")
            return MatchVal::Node(Make(NodeKind::Object, Anchor));

        if (Fn == "ArrayLiteral")
        {
            auto ItemsV = GetArg("items", 0);
            auto N = Make(NodeKind::ArrayLiteral, Anchor);
            if (ItemsV && ItemsV->Type == MatchVal::Kind::List)
                for (const auto& Item : ItemsV->ListV)
                    if (Item && Item->Type == MatchVal::Kind::AstNode && Item->NodeV)
                        N->Children.push_back(std::move(Item->NodeV));
            return MatchVal::Node(std::move(N));
        }

        if (Fn == "ObjectEntry")
        {
            auto KeyV = GetArg("key", 0);
            auto ValV = GetArg("value", 1);
            auto V = std::make_shared<MatchVal>();
            V->Type = MatchVal::Kind::ObjectEntry;
            V->At = KeyV ? KeyV->At : Anchor;
            V->ObjEntryV.At = V->At;
            V->ObjEntryV.Key = AsString(KeyV);
            if (ValV && ValV->Type == MatchVal::Kind::AstNode)
                V->ObjEntryV.ValueExpr = std::move(ValV->NodeV);
            return V;
        }

        if (Fn == "ObjectLiteral")
        {
            auto EntriesV = GetArg("entries", 0);
            auto N = Make(NodeKind::Object, Anchor);
            std::unordered_set<std::string> Seen;
            if (EntriesV && EntriesV->Type == MatchVal::Kind::List)
            {
                for (const auto& Item : EntriesV->ListV)
                {
                    if (!Item || Item->Type != MatchVal::Kind::ObjectEntry)
                        continue;
                    if (!Seen.insert(Item->ObjEntryV.Key).second)
                        Fail(Item->ObjEntryV.At, "duplicate object key: " + Item->ObjEntryV.Key);
                    N->Keys.push_back(Item->ObjEntryV.Key);
                    N->Children.push_back(std::move(Item->ObjEntryV.ValueExpr));
                }
            }
            return MatchVal::Node(std::move(N));
        }

        if (Fn == "Capture")
        {
            auto NameV = GetArg("name", 0);
            auto ValV = GetArg("value", 1);
            auto IsThisV = GetArg("is_this", 2);
            auto V = std::make_shared<MatchVal>();
            V->Type = MatchVal::Kind::Capture;
            V->At = NameV ? NameV->At : Anchor;
            V->CaptureV.At = V->At;
            V->CaptureV.IsThis = AsBool(IsThisV, false);
            V->CaptureV.Name = V->CaptureV.IsThis ? "this" : AsString(NameV);
            if (ValV && ValV->Type == MatchVal::Kind::AstNode)
                V->CaptureV.ValueExpr = std::move(ValV->NodeV);
            return V;
        }

        if (Fn == "Lambda")
        {
            auto CapsV = GetArg("captures", 0);
            auto ParamsV = GetArg("params", 1);
            auto RetV = GetArg("return_type", 2);
            auto BodyV = GetArg("body", 3);
            auto N = Make(NodeKind::AnonymousFunction, Anchor);
            auto F = std::make_unique<FunctionAst>();
            F->At = Anchor;
            F->ReturnType = AsString(RetV);
            PopulateParams(*F, ParamsV);
            F->Body = EnsureBlock(BodyV, Anchor);
            if (!F->Body)
                F->Body = Make(NodeKind::Block, Anchor);
            if (CapsV && CapsV->Type == MatchVal::Kind::List)
            {
                for (const auto& C : CapsV->ListV)
                {
                    if (!C || C->Type != MatchVal::Kind::Capture)
                        continue;
                    F->Captures.push_back(C->CaptureV.Name);
                    if (C->CaptureV.ValueExpr)
                    {
                        N->Children.push_back(std::move(C->CaptureV.ValueExpr));
                    }
                    else
                    {
                        auto Src = Make(NodeKind::Name, C->CaptureV.At);
                        Src->Name = C->CaptureV.Name;
                        Src->BareCapture = true;
                        N->Children.push_back(std::move(Src));
                    }
                }
            }
            N->Function = std::move(F);
            return MatchVal::Node(std::move(N));
        }

        // ---- 类型构造 ----
        if (Fn == "MapType")
        {
            auto IdV = GetArg("id", 0);
            if (IdV && IdV->Type == MatchVal::Kind::List)
            {
                std::string Joined;
                for (std::size_t I = 0; I < IdV->ListV.size(); ++I)
                {
                    if (I > 0) Joined += ".";
                    Joined += AsString(IdV->ListV[I]);
                }
                if (IdV->ListV.size() == 1)
                    Joined = MapTypeName(Joined);
                return MatchVal::String(std::move(Joined), IdV->At);
            }
            return MatchVal::String(MapTypeName(AsString(IdV)), IdV ? IdV->At : Anchor);
        }

        if (Fn == "MapFfiType")
        {
            auto IdV = GetArg("id", 0);
            return MatchVal::String(MapFfiTypeName(AsString(IdV)), IdV ? IdV->At : Anchor);
        }

        if (Fn == "ApplyType")
        {
            auto BaseV = GetArg("base", 0);
            auto ArgsV = GetArg("args", 1);
            std::string Base = AsString(BaseV);
            if (ArgsV && ArgsV->Type == MatchVal::Kind::List && !ArgsV->ListV.empty())
            {
                Base += "<";
                for (std::size_t I = 0; I < ArgsV->ListV.size(); ++I)
                {
                    if (I > 0) Base += ",";
                    Base += AsString(ArgsV->ListV[I]);
                }
                Base += ">";
            }
            return MatchVal::String(std::move(Base), BaseV ? BaseV->At : Anchor);
        }

        if (Fn == "FuncType")
        {
            auto ParamsV = GetArg("params", 0);
            auto RetV = GetArg("return_type", 1);
            FunctionType Ft;
            if (ParamsV && ParamsV->Type == MatchVal::Kind::List)
                for (const auto& P : ParamsV->ListV)
                    Ft.Parameters.push_back(AsString(P));
            Ft.Result = AsString(RetV);
            if (Ft.Result.empty())
                Ft.Result = "void";
            return MatchVal::String(Ft.Text(), Anchor);
        }

        throw std::runtime_error("fgrammar: unknown emit primitive '" + Fn + "'");
    }

    static void PopulateParams(FunctionAst& F, const MatchValPtr& ParamsV)
    {
        if (!ParamsV || ParamsV->Type != MatchVal::Kind::List)
            return;
        bool SeenDefault = false;
        for (const auto& Item : ParamsV->ListV)
        {
            if (!Item || Item->Type != MatchVal::Kind::Param)
                continue;
            const auto& P = Item->ParamV;
            if (P.ByRef)
            {
                if (P.Type.empty() || P.Default.has_value())
                    Fail(P.At, "byref requires an explicit type and no default");
                F.ReferenceParameters.insert(P.Name);
            }
            if (P.Default.has_value())
                SeenDefault = true;
            else if (SeenDefault)
                Fail(P.At, "default parameters must be trailing");
            std::string PType = P.Type;
            if (PType.empty() && P.Default.has_value())
            {
                switch (P.Default->GetType())
                {
                case ValueType::Number: PType = "number"; break;
                case ValueType::Bool:   PType = "bool"; break;
                case ValueType::String: PType = "string"; break;
                case ValueType::Byte:   PType = "byte"; break;
                default: break;
                }
            }
            F.Parameters.push_back(P.Name);
            F.ParameterTypes.push_back(std::move(PType));
            F.Defaults.push_back(P.Default);
        }
    }

    // ========================================================================
    // 4. ProgramAst 装配与后处理（FFI 回调/签名组装、枚举值计算、控制流目标回填）
    // ========================================================================

    static std::int64_t EvalEnumConst(const Node& N)
    {
        if (N.Kind == NodeKind::Literal && N.Literal.GetType() == ValueType::Number)
            return static_cast<std::int64_t>(N.Literal.AsNumber());
        if (N.Kind == NodeKind::Unary && N.Operator == TokenKind::Minus && !N.Children.empty())
            return -EvalEnumConst(*N.Children[0]);
        Fail(N.At, "enum value requires an integer literal");
    }

    static void BindControlFlow(Node& N, std::vector<const Node*>& ActiveLoops, const Node* ActiveSelect,
                                bool InFinally, std::size_t FinallyLoopDepth, const Node* FinallySelect)
    {
        switch (N.Kind)
        {
        case NodeKind::AnonymousFunction:
        {
            if (N.Function && N.Function->Body)
            {
                std::vector<const Node*> EmptyLoops;
                BindControlFlow(*N.Function->Body, EmptyLoops, nullptr, false, 0, nullptr);
            }
            return;
        }
        case NodeKind::While:
        {
            ActiveLoops.push_back(&N);
            if (N.Children.size() >= 2 && N.Children[1])
                BindControlFlow(*N.Children[1], ActiveLoops, ActiveSelect, InFinally, FinallyLoopDepth, FinallySelect);
            ActiveLoops.pop_back();
            return;
        }
        case NodeKind::For:
        {
            ActiveLoops.push_back(&N);
            if (N.Children.size() >= 3 && N.Children[2])
                BindControlFlow(*N.Children[2], ActiveLoops, ActiveSelect, InFinally, FinallyLoopDepth, FinallySelect);
            ActiveLoops.pop_back();
            return;
        }
        case NodeKind::Select:
        case NodeKind::SelectValue:
        {
            for (std::size_t I = 1; I < N.Children.size(); ++I)
                if (N.Children[I])
                    BindControlFlow(*N.Children[I], ActiveLoops, &N, InFinally, FinallyLoopDepth, FinallySelect);
            return;
        }
        case NodeKind::Try:
        {
            if (!N.Children.empty() && N.Children[0])
                BindControlFlow(*N.Children[0], ActiveLoops, ActiveSelect, InFinally, FinallyLoopDepth, FinallySelect);
            std::size_t Idx = 1;
            if (!N.Name.empty() && Idx < N.Children.size() && N.Children[Idx])
                BindControlFlow(*N.Children[Idx++], ActiveLoops, ActiveSelect, InFinally, FinallyLoopDepth, FinallySelect);
            if (N.HasFinally && Idx < N.Children.size() && N.Children[Idx])
                BindControlFlow(*N.Children[Idx], ActiveLoops, ActiveSelect, true, ActiveLoops.size(), ActiveSelect);
            return;
        }
        case NodeKind::Return:
        {
            if (InFinally)
                Fail(N.At, "return cannot leave finally");
            break;
        }
        case NodeKind::Out:
        {
            if (InFinally && ActiveSelect == FinallySelect)
                Fail(N.At, "out cannot leave finally");
            if (!ActiveSelect)
                Fail(N.At, "out outside select");
            N.Target = ActiveSelect;
            break;
        }
        case NodeKind::Break:
        case NodeKind::Continue:
        {
            if (!N.Name.empty())
            {
                auto It = std::ranges::find(ActiveLoops, N.Name, &Node::Name);
                if (It == ActiveLoops.end())
                    Fail(N.At, "unknown loop label: " + N.Name);
                if (InFinally && static_cast<std::size_t>(It - ActiveLoops.begin()) < FinallyLoopDepth)
                    Fail(N.At, "loop target outside finally");
                N.Target = *It;
            }
            else
            {
                if (InFinally && ActiveLoops.size() == FinallyLoopDepth)
                    Fail(N.At, "loop jump cannot leave finally");
                if (ActiveLoops.empty())
                    Fail(N.At, "break/continue outside loop");
                N.Target = ActiveLoops.back();
            }
            break;
        }
        default:
            break;
        }
        for (auto& Child : N.Children)
            if (Child)
                BindControlFlow(*Child, ActiveLoops, ActiveSelect, InFinally, FinallyLoopDepth, FinallySelect);
    }

    ParsedUnit FinalizeProgram()
    {
        ParsedUnit Unit;
        auto& Ast = Unit.Ast;
        std::unordered_map<std::string, std::string> CallbackTypes;

        // Pass 1: 注册所有 ForeignCallback，使其在 ForeignFunction 中前向可见
        for (const auto& RawDecl : TopDecls)
        {
            const auto& D = (RawDecl->DeclKind == TopDeclData::Kind::Export && RawDecl->Exported) ? *RawDecl->Exported : *RawDecl;
            if (D.DeclKind != TopDeclData::Kind::ForeignCallback)
                continue;
#ifndef FEATHER_ENABLE_FFI
            Fail(D.At, "FFI is disabled in this build");
#else
            std::vector<std::string> AbiParams;
            for (const auto& P : D.CallbackParams)
            {
                auto* Abi = Foreign::Lookup(P.AbiType);
                if (!Abi || Abi->Base == Foreign::Kind::Void || (P.ByRef && Abi->Script == "string"))
                    Fail(P.At, "invalid foreign callback parameter type: " + P.AbiType);
                AbiParams.push_back((P.ByRef ? "byref " : "") + P.AbiType);
            }
            auto* RetAbi = Foreign::Lookup(D.CallbackRet);
            if (!RetAbi || RetAbi->Script == "string")
                Fail(D.At, "invalid foreign callback return type: " + D.CallbackRet);
            std::string Sig = "callback" + FunctionType{AbiParams, D.CallbackRet}.Text();
            try
            {
                Foreign::CallbackAbi(Sig);
            }
            catch (const std::invalid_argument& E)
            {
                Fail(D.At, E.what());
            }
            CallbackTypes.emplace(D.Name, Sig);
            Ast.Aliases.emplace_back(D.At, std::move(Sig));
#endif
        }

        // Pass 2: 装配所有顶层声明
        std::unordered_set<std::string> Declared;
        auto EmitDecl = [&](TopDeclData& D, bool Exported)
        {
            switch (D.DeclKind)
            {
            case TopDeclData::Kind::Noop:
            case TopDeclData::Kind::ForeignCallback:
                break;
            case TopDeclData::Kind::TypeAlias:
            {
                if (Exported)
                    Fail(D.At, "type aliases are local to the module");
                if (!Declared.insert(D.Name).second)
                    Fail(D.At, "duplicate global declaration: " + D.Name);
                Ast.Aliases.emplace_back(D.At, D.TypeText);
                break;
            }
            case TopDeclData::Kind::Enum:
            {
                if (!Declared.insert(D.Name).second)
                    Fail(D.At, "duplicate global declaration: " + D.Name);
                if (Exported)
                    Ast.Exports.push_back(D.Name);
                EnumLayout Layout;
                Layout.Name = D.Name;
                std::int64_t NextVal = 0;
                for (const auto& M : D.EnumMembers)
                {
                    std::int64_t V = M.ValueExpr ? EvalEnumConst(*M.ValueExpr) : NextVal;
                    if (V < std::numeric_limits<std::int32_t>::min() || V > std::numeric_limits<std::int32_t>::max())
                        Fail(M.At, "enum value out of 32-bit range");
                    Layout.Entries.push_back(EnumEntry{M.Name, static_cast<std::int32_t>(V)});
                    NextVal = V + 1;
                }
                Ast.Enums.emplace_back(D.At, std::move(Layout));
                break;
            }
            case TopDeclData::Kind::Class:
            {
                if (!D.Cls)
                    break;
                if (!Declared.insert(D.Cls->At.Text).second)
                    Fail(D.Cls->At, "duplicate global declaration: " + D.Cls->At.Text);
                if (Exported)
                    Ast.Exports.push_back(D.Cls->At.Text);
                for (auto& M : D.Cls->Methods)
                {
                    if (M.Body)
                    {
                        std::vector<const Node*> Loops;
                        BindControlFlow(*M.Body, Loops, nullptr, false, 0, nullptr);
                    }
                }
                Ast.Classes.push_back(std::move(*D.Cls));
                break;
            }
            case TopDeclData::Kind::Function:
            {
                if (!Declared.insert(D.Func.Name).second)
                    Fail(D.Func.At, "duplicate global declaration: " + D.Func.Name);
                // 若是 ForeignFunction（TypeText 非空表示存了 lib\0symbol）
                if (!D.TypeText.empty())
                {
#ifndef FEATHER_ENABLE_FFI
                    Fail(D.At, "FFI is disabled in this build");
#else
                    std::size_t Sep = D.TypeText.find('\0');
                    std::string Lib = D.TypeText.substr(0, Sep);
                    std::string Sym = D.TypeText.substr(Sep + 1);
                    for (std::size_t I = 0; I < D.CallbackParams.size(); ++I)
                    {
                        const auto& P = D.CallbackParams[I];
                        auto* Abi = Foreign::Lookup(P.AbiType);
                        auto Cb = CallbackTypes.find(P.AbiType);
                        if (Abi && (Abi->Base == Foreign::Kind::Void || (P.ByRef && Abi->Script == "string")))
                            Fail(P.At, "invalid foreign parameter type: " + P.AbiType);
                        if (!Abi && (Cb == CallbackTypes.end() || P.ByRef))
                            Fail(P.At, "invalid foreign parameter type: " + P.AbiType);
                        std::string AbiType = Abi ? P.AbiType : Cb->second;
                        std::string PName = P.Name.empty() ? ("$" + std::to_string(I)) : P.Name;
                        D.Func.Parameters.push_back(std::move(PName));
                        D.Func.AbiParameters.push_back((P.ByRef ? "byref " : "") + AbiType);
                        D.Func.ParameterTypes.push_back(Abi ? std::string(Abi->Script) : AbiType);
                        D.Func.Defaults.emplace_back();
                    }
                    auto* RetAbi = Foreign::Lookup(D.CallbackRet);
                    if (!RetAbi || RetAbi->Script == "string")
                        Fail(D.At, "invalid foreign return type: " + D.CallbackRet);
                    D.Func.ReturnType = RetAbi->Script;
                    D.Func.ForeignSignature = Lib + '\0' + Sym + '\0' + D.CallbackRet;
                    for (const auto& P : D.Func.AbiParameters)
                        D.Func.ForeignSignature += '\0' + P;
#endif
                }
                else if (D.Func.Body)
                {
                    std::vector<const Node*> Loops;
                    BindControlFlow(*D.Func.Body, Loops, nullptr, false, 0, nullptr);
                }
                if (Exported)
                    Ast.Exports.push_back(D.Func.Name);
                Ast.Functions.push_back(std::move(D.Func));
                break;
            }
            case TopDeclData::Kind::Statement:
            {
                if (!D.Stmt)
                    break;
                if (D.Stmt->Kind == NodeKind::Var)
                {
                    if (!Declared.insert(D.Stmt->Name).second)
                        Fail(D.Stmt->At, "duplicate global declaration: " + D.Stmt->Name);
                    if (Exported)
                        Ast.Exports.push_back(D.Stmt->Name);
                }
                else if (Exported)
                {
                    Fail(D.Stmt->At, "export requires a top-level declaration");
                }
                std::vector<const Node*> Loops;
                BindControlFlow(*D.Stmt, Loops, nullptr, false, 0, nullptr);
                Ast.Statements.push_back(std::move(D.Stmt));
                break;
            }
            case TopDeclData::Kind::Export:
                break;
            }
        };

        for (auto& RawDecl : TopDecls)
        {
            if (RawDecl->DeclKind == TopDeclData::Kind::Export && RawDecl->Exported)
                EmitDecl(*RawDecl->Exported, true);
            else
                EmitDecl(*RawDecl, false);
        }

        // 记录带 '.' 的限定类型引用（供 ClassAnalysis 检查跨模块/嵌套类型）
        auto RecordQualified = [&](const std::string& Type, const Token& At)
        {
            auto Base = Type.substr(0, Type.find('<'));
            if (Base.find('.') != std::string::npos)
            {
                Token Ref = At;
                Ref.Text = Base;
                Ast.QualifiedTypeReferences.push_back(std::move(Ref));
            }
        };
        for (const auto& F : Ast.Functions)
        {
            for (const auto& Pt : F.ParameterTypes)
                RecordQualified(Pt, F.At);
            RecordQualified(F.ReturnType, F.At);
        }
        for (const auto& C : Ast.Classes)
        {
            RecordQualified(C.Parent, C.At);
            for (const auto& I : C.Interfaces)
                RecordQualified(I, C.At);
            for (const auto& Field : C.Fields)
                RecordQualified(Field->Type, Field->At);
            for (const auto& M : C.Methods)
            {
                for (const auto& Pt : M.ParameterTypes)
                    RecordQualified(Pt, M.At);
                RecordQualified(M.ReturnType, M.At);
            }
        }

        return Unit;
    }
};

} // namespace

ParsedUnit ParseWithSyntaxConfig(std::string_view Source, std::string_view GrammarConfig)
{
    SyntaxConfig Cfg = LoadSyntaxConfig(GrammarConfig);
    std::string Cleaned = StripLeadingDirectives(Source);
    auto Tokens = ConfigurableLexer(Cleaned, Cfg).Scan();
    return GrammarEngine(Cfg, std::move(Tokens)).ParseProgram();
}

void ScanCustomSemanticTokens(std::string_view Source, std::string_view GrammarConfig,
                              std::vector<SemanticToken>& OutTokens, std::vector<std::string>& OutKeywords,
                              std::vector<std::string>& OutTypes)
{
    SyntaxConfig Cfg = LoadSyntaxConfig(GrammarConfig);
    OutKeywords = Cfg.DisplayKeywords;
    std::sort(OutKeywords.begin(), OutKeywords.end());
    OutTypes = Cfg.DisplayTypes;
    std::sort(OutTypes.begin(), OutTypes.end());

    // 先把头部 `// <!key value>` 指令标为 Comment
    auto [Dirs, Consumed] = ScanLeadingDirectives(Source);
    std::size_t Pos = 0, Line = 1, Col = 1;
    auto Advance = [&](std::size_t N = 1)
    {
        for (std::size_t I = 0; I < N && Pos < Source.size(); ++I)
        {
            if (Source[Pos++] == '\n')
            {
                ++Line;
                Col = 1;
            }
            else
                ++Col;
        }
    };
    while (Pos < Consumed && Pos < Source.size())
    {
        std::size_t LineStart = Pos, Ln = Line, Cl = Col;
        std::size_t End = Source.find('\n', Pos);
        std::size_t Stop = (End == std::string_view::npos) ? std::min(Consumed, Source.size()) : std::min(Consumed, End);
        std::size_t Len = Stop - LineStart;
        if (Len > 0 && Source[Stop - 1] == '\r')
            --Len;
        if (Len > 0)
            OutTokens.push_back(SemanticToken{Ln, Cl, Len, SemanticTokenKind::Comment});
        Advance((End == std::string_view::npos ? Stop : (End + 1)) - Pos);
    }

    auto IsIdentStart = [&](unsigned char C)
    { return (C >= 'A' && C <= 'Z') || (C >= 'a' && C <= 'z') || C == '_' || (Cfg.Lexer.UnicodeIdent && C >= 0x80); };
    auto IsIdentCont = [&](unsigned char C) { return IsIdentStart(C) || (C >= '0' && C <= '9'); };

    bool PrevDot = false;
    while (Pos < Source.size())
    {
        char C = Source[Pos];
        if (C == ' ' || C == '\t' || C == '\r' || C == '\n')
        {
            Advance();
            continue;
        }
        // 行注释
        bool MatchedComment = false;
        for (const auto& Pfx : Cfg.Lexer.LineComments)
        {
            if (!Pfx.empty() && Source.substr(Pos).starts_with(Pfx))
            {
                std::size_t Ln = Line, Cl = Col, Start = Pos;
                while (Pos < Source.size() && Source[Pos] != '\r' && Source[Pos] != '\n')
                    Advance();
                OutTokens.push_back(SemanticToken{Ln, Cl, Pos - Start, SemanticTokenKind::Comment});
                MatchedComment = true;
                PrevDot = false;
                break;
            }
        }
        if (MatchedComment)
            continue;

        // 块注释（逐行拆分以满足 LSP 单行 SemanticToken 约束）
        for (const auto& [Open, Close] : Cfg.Lexer.BlockComments)
        {
            if (!Open.empty() && Source.substr(Pos).starts_with(Open))
            {
                std::size_t SegLn = Line, SegCl = Col, SegStart = Pos;
                Advance(Open.size());
                while (Pos < Source.size() && !Source.substr(Pos).starts_with(Close))
                {
                    if (Source[Pos] == '\n')
                    {
                        std::size_t Len = Pos - SegStart;
                        if (Len > 0 && Source[Pos - 1] == '\r') --Len;
                        if (Len > 0)
                            OutTokens.push_back(SemanticToken{SegLn, SegCl, Len, SemanticTokenKind::Comment});
                        Advance();
                        SegLn = Line;
                        SegCl = Col;
                        SegStart = Pos;
                    }
                    else
                        Advance();
                }
                if (Pos < Source.size() && Source.substr(Pos).starts_with(Close))
                    Advance(Close.size());
                if (Pos > SegStart)
                    OutTokens.push_back(SemanticToken{SegLn, SegCl, Pos - SegStart, SemanticTokenKind::Comment});
                MatchedComment = true;
                PrevDot = false;
                break;
            }
        }
        if (MatchedComment)
            continue;

        // 字符串
        bool MatchedStr = false;
        for (const auto& Q : Cfg.Lexer.StringQuotes)
        {
            if (!Q.empty() && Source.substr(Pos).starts_with(Q))
            {
                std::size_t Ln = Line, Cl = Col, Start = Pos;
                Advance(Q.size());
                while (Pos < Source.size() && Source[Pos] != '\r' && Source[Pos] != '\n')
                {
                    if (Source.substr(Pos).starts_with(Q))
                    {
                        Advance(Q.size());
                        if (Cfg.Lexer.DoubledStringEscape && Source.substr(Pos).starts_with(Q))
                        {
                            Advance(Q.size());
                            continue;
                        }
                        break;
                    }
                    if (!Cfg.Lexer.DoubledStringEscape && Source[Pos] == '\\' && Pos + 1 < Source.size())
                        Advance(2);
                    else
                        Advance();
                }
                OutTokens.push_back(SemanticToken{Ln, Cl, Pos - Start, SemanticTokenKind::String});
                MatchedStr = true;
                PrevDot = false;
                break;
            }
        }
        if (MatchedStr)
            continue;

        // 数字
        if (C >= '0' && C <= '9')
        {
            std::size_t Ln = Line, Cl = Col, Start = Pos;
            while (Pos < Source.size() && Source[Pos] >= '0' && Source[Pos] <= '9')
                Advance();
            if (Pos + 1 < Source.size() && Source[Pos] == '.' && Source[Pos + 1] >= '0' && Source[Pos + 1] <= '9')
            {
                Advance();
                while (Pos < Source.size() && Source[Pos] >= '0' && Source[Pos] <= '9')
                    Advance();
            }
            OutTokens.push_back(SemanticToken{Ln, Cl, Pos - Start, SemanticTokenKind::Number});
            PrevDot = false;
            continue;
        }

        // 标识符 / 关键字 / 类型
        if (IsIdentStart(static_cast<unsigned char>(C)))
        {
            std::size_t Ln = Line, Cl = Col, Start = Pos;
            while (Pos < Source.size() && IsIdentCont(static_cast<unsigned char>(Source[Pos])))
                Advance();
            std::string Text(Source.substr(Start, Pos - Start));
            std::string Key = Cfg.Lexer.KeywordCaseSensitive ? Text : FoldAscii(Text);
            SemanticTokenKind Kind = SemanticTokenKind::Variable;
            if (PrevDot)
                Kind = SemanticTokenKind::Property;
            else if (Cfg.TypeMap.contains(Key) || Cfg.FfiTypeMap.contains(Key))
                Kind = SemanticTokenKind::Type;
            else if (Cfg.Keywords.contains(Key))
                Kind = SemanticTokenKind::Keyword;
            else
            {
                // 若紧跟 '(' 则着色为函数调用/声明
                std::size_t Look = Pos;
                while (Look < Source.size() && (Source[Look] == ' ' || Source[Look] == '\t'))
                    ++Look;
                if (Look < Source.size() && Source[Look] == '(')
                    Kind = SemanticTokenKind::Function;
            }
            OutTokens.push_back(SemanticToken{Ln, Cl, Pos - Start, Kind});
            PrevDot = false;
            continue;
        }

        // 符号
        bool MatchedSym = false;
        for (const auto& Sym : Cfg.Symbols)
        {
            if (Source.substr(Pos).starts_with(Sym))
            {
                std::size_t Ln = Line, Cl = Col;
                Advance(Sym.size());
                PrevDot = (Sym == ".");
                if (Sym != "(" && Sym != ")" && Sym != "[" && Sym != "]" && Sym != "{" && Sym != "}" && Sym != "," &&
                    Sym != ".")
                    OutTokens.push_back(SemanticToken{Ln, Cl, Sym.size(), SemanticTokenKind::Operator});
                MatchedSym = true;
                break;
            }
        }
        if (!MatchedSym)
        {
            PrevDot = (C == '.');
            Advance();
        }
    }
}

} // namespace Feather::CompilerDetail
