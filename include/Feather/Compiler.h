#pragma once
// 提供 Feather 源码编译器与原生声明单元编译器的公共入口。

#include <Feather/Program.h>
#include <functional>
#include <string>
#include <vector>

namespace Feather
{

// 源码开头连续的 `// <!key value>` 文件属性指令（遇到首行不符合格式即停止扫描）。
struct SourceDirective
{
    std::string Key;
    std::string Value;
};

// 解析源码开头连续的 `// <!key value>` 属性指令。
FEATHER_COMPILER_API std::vector<SourceDirective> ParseSourceDirectives(std::string_view Source);

// 编译期模块声明解析回调，按模块标识符返回已编译程序（若无法解析则返回空）。
using DeclarationResolver = std::function<std::optional<CompiledProgram>(std::string_view)>;
// 对编译器可见的宿主 VM 全局变量声明表，例如 {{"Scale", "(number)->number"}, {"Count", "number"}}。
using GlobalDeclarations = std::unordered_map<std::string, std::string>;
// 编译完整的 UTF-8 源码单元；若存在语法或语义错误则抛出 std::runtime_error。
FEATHER_COMPILER_API CompiledProgram Compile(std::string_view Source, const DeclarationResolver& Resolve = {},
                                    const GlobalDeclarations& HostGlobals = {});

// 使用 .fgrammar 语法配置编译 UTF-8 源码单元；配置为空时回退到原生 Feather 语法。
FEATHER_COMPILER_API CompiledProgram CompileWithSyntax(std::string_view Source, std::string_view GrammarConfig,
                                              const DeclarationResolver& Resolve = {},
                                              const GlobalDeclarations& HostGlobals = {});

// 编译仅包含原生类型与函数签名的声明单元，供导入类型检查使用。
FEATHER_COMPILER_API CompiledProgram CompileNativeDeclarations(std::string_view Source);

// 语义高亮 Token 类别（供 LSP semanticTokens 使用，覆盖原生与任意 .fgrammar 方言）。
enum class SemanticTokenKind : std::uint8_t
{
    Keyword = 0,
    Type = 1,
    Function = 2,
    Variable = 3,
    Property = 4,
    String = 5,
    Number = 6,
    Comment = 7,
    Operator = 8
};

struct SemanticToken
{
    std::size_t Line = 1;   // 1-based
    std::size_t Column = 1; // 1-based UTF-8 byte column
    std::size_t Length = 0; // UTF-8 byte length
    SemanticTokenKind Kind = SemanticTokenKind::Variable;
};

struct DiagnosticItem
{
    std::size_t Offset = 0;
    std::size_t Line = 1;
    std::size_t Column = 1;
    std::string Message;
};

struct SymbolParam
{
    std::string Name;
    std::string Type;
    bool ByRef = false;
    bool HasDefault = false;
};

struct SymbolEntry
{
    std::string Name;
    std::string Kind;       // function | class | interface | enum | field | method | variable | parameter | import | typealias
    std::string Type;       // 规范类型名或函数签名
    std::string Owner;      // 所属类/枚举名（顶层为空）
    std::string Detail;     // 悬停/补全详情签名
    std::string ImportSpec; // import 目标路径/模块名
    std::size_t Offset = 0;
    std::size_t Line = 1;
    std::size_t Column = 1;
    std::size_t Length = 0;
    std::size_t ScopeStart = 0;
    std::size_t ScopeEnd = 0;
    bool IsLocal = false;
    bool ExplicitType = true;
    bool Static = false;
    std::vector<SymbolParam> Params;
};

struct AnalysisResult
{
    bool Ok = false;
    std::vector<DiagnosticItem> Diagnostics;
    std::vector<SemanticToken> Tokens;
    std::vector<SymbolEntry> Symbols;
    std::vector<std::string> Keywords;
    std::vector<std::string> Types;
    std::optional<CompiledProgram> Program;
};

// 对源码执行词法着色、符号提取与语义类型分析（不抛出编译错误，错误收集到 Diagnostics 中）。
FEATHER_COMPILER_API AnalysisResult AnalyzeSource(std::string_view Source, std::string_view GrammarConfig = {},
                                         const DeclarationResolver& Resolve = {},
                                         const GlobalDeclarations& HostGlobals = {});

} // namespace Feather
