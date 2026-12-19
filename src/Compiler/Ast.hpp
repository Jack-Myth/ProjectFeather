#pragma once
// Feather 编译器前端共享 AST 与词法标记定义，供原生递归下降前端与可配置语法前端共同构造 ProgramAst。

#include "../Bytecode/Instruction.h"
#include <Feather/Program.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Feather::CompilerDetail
{

enum class TokenKind
{
    End,
    Name,
    Number,
    String,
    Def,
    Var,
    Export,
    Return,
    If,
    Else,
    While,
    For,
    Select,
    Out,
    Case,
    Default,
    Break,
    Class,
    Interface,
    Extend,
    Implement,
    Static,
    Override,
    Super,
    Public,
    Protected,
    Private,
    Colon,
    As,
    Dynamic,
    This,
    Import,
    Try,
    Catch,
    Finally,
    Throw,
    Declare,
    ByRef,
    Continue,
    Null,
    True,
    False,
    Byte,
    Object,
    LeftParen,
    RightParen,
    LeftBrace,
    RightBrace,
    LeftBracket,
    RightBracket,
    Comma,
    Dot,
    Semicolon,
    Assign,
    Equal,
    NotEqual,
    And,
    Or,
    Not,
    Mod,
    BitAnd,
    BitXor,
    BitOr,
    BitNot,
    ShiftLeft,
    ShiftRight,
    Compound,
    Arrow,
    Is,
    Enum,
    TypeAlias,
    Less,
    LessEqual,
    Greater,
    GreaterEqual,
    Plus,
    Minus,
    Star,
    Slash,
    QuickHash,
    QuickDollar,
    QuickAmpersand,
    QuickRightAngle,
    At
};

struct Token
{
    TokenKind Kind = TokenKind::End;
    std::string Text;
    std::size_t Offset = 0;
    std::size_t Line = 1;
    std::size_t Column = 1;
    TokenKind CompoundOperator = TokenKind::End;
};

[[noreturn]] inline void Fail(const Token& At, const std::string& Message)
{
    throw std::runtime_error("source byte " + std::to_string(At.Offset) + " (" + std::to_string(At.Line) + ":" +
                             std::to_string(At.Column) + "): " + Message);
}

// 递归深度保护守卫：限制语法与表达式嵌套不超过 256 层，防止栈溢出。
class DepthGuard
{
public:
    DepthGuard(std::size_t& Depth, const Token& At) : Depth(Depth)
    {
        if (++Depth > 256)
            Fail(At, "source nesting limit exceeded");
    }

    ~DepthGuard()
    {
        --Depth;
    }

private:
    std::size_t& Depth;
};

struct FunctionAst;

// AST 节点种类（涵盖声明、语句、控制流与各类表达式）。
enum class NodeKind
{
    Import,
    AnonymousFunction,
    Literal,
    Name,
    Byte,
    Object,
    ArrayLiteral,
    Member,
    Call,
    Construct,
    VirtualCall,
    Cast,
    FunctionRef,
    MethodRef,
    Unary,
    Binary,
    Assign,
    Try,
    Throw,
    MakeError,
    Var,
    Return,
    If,
    While,
    For,
    Select,
    SelectValue,
    Out,
    Case,
    Break,
    Continue,
    Block,
    QuickLine,
    Expression
};

// 通用 AST 节点：同时承载语法树结构以及 ClassAnalysis 阶段回填的类型契约与目标绑定元数据。
struct Node
{
    NodeKind Kind;
    Token At;
    std::string Name;
    std::unique_ptr<FunctionAst> Function;
    Value Literal;
    const Node* Target = nullptr;
    std::optional<Op> Builtin;
    uint16_t BuiltinMethod = 0;
    uint16_t ScalarAbi = 0;
    bool PromoteLeft = false, PromoteRight = false;
    bool HasFinally = false;
    bool BareCapture = false;
    std::vector<std::string> Keys;
    bool Exhaustive = false;
    bool ByRef = false, CheckedRef = false;
    std::optional<TypeId> AppliedType, FactoryType, CallContract, RefContract, ArrayReceiver, ReadContract;
    std::optional<std::uint16_t> FixedOwner, DirectTarget, ImportRef;
    std::optional<TypeId> ReceiverApplication;
    bool StringAddition = false;
    std::string Type, CallbackType, TypeArguments;
    std::uint32_t Index = 0;
    TokenKind Operator = TokenKind::End;
    std::vector<std::unique_ptr<Node>> Children;
};

using NodePtr = std::unique_ptr<Node>;

inline NodePtr Make(NodeKind Kind, const Token& At)
{
    auto Result = std::make_unique<Node>();
    Result->Kind = Kind;
    Result->At = At;
    return Result;
}

// 函数/方法/匿名闭包的 AST 表示（含参数、捕获列表、默认参数与 FFI 外部签名）。
struct FunctionAst
{
    std::optional<TypeId> DeclaredType, DeclaredRest;
    Token At;
    std::string Name;
    std::vector<std::string> Parameters;
    std::vector<std::string> Captures;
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

// 类与接口声明的 AST 表示（含继承关系、泛型参数、成员访问控制与跨模块导入元数据）。
struct ClassAst
{
    ClassAst() = default;
    ClassAst(ClassAst&&) = default;
    ClassAst& operator=(ClassAst&&) = default;
    ClassAst(const ClassAst&) = delete;
    Token At;
    bool Interface = false;
    std::optional<NativeModuleGuid> NativeModule;
    std::string Alias, ImportedName;
    std::string DefinitionPath, DefinitionName;
    std::uint64_t Fingerprint = 0;
    std::uint64_t DefinitionFingerprint = 0;
    std::vector<std::string> ImportedSupers;
    std::vector<ClassField> ImportedFields;
    std::string ImportedParent;
    unsigned ImportedPrefix = 0;
    std::vector<MethodDeclaration> ImportedMethodOrder;
    std::map<std::string, MemberAccess> Access;
    std::string Parent;
    std::vector<std::string> Interfaces, TypeParameters, ColonBases;
    std::vector<FunctionAst> Methods;
    std::vector<NodePtr> Fields;
    std::vector<NodePtr> FieldInitializers;
};

// 单个编译单元的顶层 AST 根节点。
struct ProgramAst
{
    std::vector<std::pair<Token, std::string>> Aliases;
    std::vector<Token> QualifiedTypeReferences;
    std::vector<std::pair<Token, EnumLayout>> Enums;
    std::vector<ClassAst> Classes;
    std::vector<FunctionAst> Functions;
    std::vector<NodePtr> Statements;
    std::vector<std::string> Exports;
};

// 前端解析结果：统一交由后端语义分析与字节码生成管线处理。
struct ParsedUnit
{
    ProgramAst Ast;
    std::vector<std::string> QuickHandlers;
};

// 扫描源码开头连续的 `// <!key value>` 指令，返回已解析指令列表以及头部指令占用的字节前缀长度。
std::pair<std::vector<std::pair<std::string, std::string>>, std::size_t> ScanLeadingDirectives(std::string_view Source);

// 将源码开头已匹配的 `// <!key value>` 指令行替换为等长空格（保留换行符以维持精确行列与字节偏移）。
std::string StripLeadingDirectives(std::string_view Source);

} // namespace Feather::CompilerDetail
