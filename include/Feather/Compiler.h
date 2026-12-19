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
FEATHER_API std::vector<SourceDirective> ParseSourceDirectives(std::string_view Source);

// 编译期模块声明解析回调，按模块标识符返回已编译程序（若无法解析则返回空）。
using DeclarationResolver = std::function<std::optional<CompiledProgram>(std::string_view)>;
// 对编译器可见的宿主 VM 全局变量声明表，例如 {{"Scale", "(number)->number"}, {"Count", "number"}}。
using GlobalDeclarations = std::unordered_map<std::string, std::string>;
// 编译完整的 UTF-8 源码单元；若存在语法或语义错误则抛出 std::runtime_error。
FEATHER_API CompiledProgram Compile(std::string_view Source, const DeclarationResolver& Resolve = {},
                                    const GlobalDeclarations& HostGlobals = {});

// 使用 .fgrammar 语法配置编译 UTF-8 源码单元；配置为空时回退到原生 Feather 语法。
FEATHER_API CompiledProgram CompileWithSyntax(std::string_view Source, std::string_view GrammarConfig,
                                              const DeclarationResolver& Resolve = {},
                                              const GlobalDeclarations& HostGlobals = {});

// 编译仅包含原生类型与函数签名的声明单元，供导入类型检查使用。
FEATHER_API CompiledProgram CompileNativeDeclarations(std::string_view Source);

} // namespace Feather
