#pragma once
// .fgrammar 配置文件的数据模型与加载器声明。

#include "Ast.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Feather::CompilerDetail
{

struct LexerConfig
{
    bool KeywordCaseSensitive = true;
    bool IdentifierCaseSensitive = true;
    bool UnicodeIdent = false;
    bool NewlineTerminates = false; // statement_terminator == "newline"
    bool IndentationBlocks = false;
    bool ParenIgnoresNewline = false;
    std::string LineContinuation;
    std::vector<std::string> LineComments = {"//"};
    std::vector<std::pair<std::string, std::string>> BlockComments;
    std::vector<std::string> StringQuotes = {"\""};
    bool DoubledStringEscape = false; // string_escape == "doubled"

    std::string LiteralTrue = "true";
    std::string LiteralFalse = "false";
    std::string LiteralNull = "null";

    bool EnableQuickLines = false;
    std::string QuickHash, QuickDollar, QuickAmpersand, QuickRightAngle;
};

struct OperatorRule
{
    std::string Symbol;
    std::vector<std::string> Parts; // 支持空格分隔的多词运算符
    TokenKind Op = TokenKind::End;
    TokenKind CompoundOp = TokenKind::End;
    int Precedence = 0;
    bool RightAssoc = false;
    bool IsTypeInfix = false;
};

// PEG 模式 AST
enum class PatKind
{
    Sequence,
    Choice,
    Literal,      // 'kw'
    Builtin,      // Ident / Number / String / NL / INDENT / DEDENT / expr
    RuleRef,      // rule_name
    Bind,         // $var:pat
    Optional,     // pat?
    ZeroOrMore,   // pat*
    OneOrMore,    // pat+
    SepList,      // sep(pat, ',') / sep_trail(pat, ',')
    LookAhead,    // &(pat)
    NotAhead      // !(pat)
};

struct PatternNode
{
    PatKind Kind = PatKind::Sequence;
    std::string Text;     // Literal / Builtin / RuleRef / Bind var name
    std::string SepText;  // SepList 分隔符字面量
    bool AllowTrailing = false;
    std::vector<std::unique_ptr<PatternNode>> Children;
};

// Emit 构造表达式 AST
enum class EmitKind
{
    Null,
    Bool,
    Number,
    String,
    VarRef,       // $x
    Call,         // Func(k=v, ...) 或 Func(v0, v1)
    List,         // [e0, e1]
    Coalesce,     // a ?? b
    NotNull,      // a != null
    Index,        // a[0]
    SliceFrom     // a[1..]
};

struct EmitNode
{
    EmitKind Kind = EmitKind::Null;
    bool BoolValue = false;
    double NumberValue = 0;
    std::string Text; // String / VarRef / Call name
    std::vector<std::pair<std::string, std::unique_ptr<EmitNode>>> Args; // Call: key可为空表示位置参数
    std::vector<std::unique_ptr<EmitNode>> Items;                        // List / Coalesce / NotNull / Index / SliceFrom
    std::size_t IndexValue = 0;
};

struct RuleAlternative
{
    std::unique_ptr<PatternNode> Pattern;
    std::unique_ptr<EmitNode> Emit;
};

struct PostfixRule
{
    std::string Name;
    std::unique_ptr<PatternNode> Pattern;
    std::unique_ptr<EmitNode> Emit;
};

struct SyntaxConfig
{
    std::string Name;
    int Version = 1;
    std::vector<std::string> Extensions;

    LexerConfig Lexer;
    std::unordered_map<std::string, std::string> TypeMap;
    std::unordered_map<std::string, std::string> FfiTypeMap;

    std::vector<OperatorRule> PrefixOps;
    std::vector<OperatorRule> InfixOps;
    std::vector<PostfixRule> PostfixRules;

    std::unordered_map<std::string, std::vector<RuleAlternative>> Rules;

    // 供 Lexer 自动提取的符号集合（按长度降序）与关键字集合（查表用折叠键 + 补全展示用原始大小写）
    std::vector<std::string> Symbols;
    std::unordered_set<std::string> Keywords;
    std::vector<std::string> DisplayKeywords;
    std::vector<std::string> DisplayTypes;
};

// 规范化关键字/类型查表键（当不区分大小写时转 ASCII 小写）
std::string FoldAscii(std::string_view Text);

// 将配置中的运算符名称（如 Plus / Minus / Is / As）解析为 Feather TokenKind
std::pair<TokenKind, TokenKind> ParseOperatorKind(std::string_view Name);

// 解析 .fgrammar 文本（极简 TOML 子集）并预编译全部 pattern / emit 规则。
SyntaxConfig LoadSyntaxConfig(std::string_view ConfigText);

} // namespace Feather::CompilerDetail
