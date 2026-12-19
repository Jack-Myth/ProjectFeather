#pragma once
// 可配置语法前端入口：根据 .fgrammar 配置文本将源码解析为统一的 CompilerDetail::ParsedUnit。

#include "Ast.hpp"
#include <Feather/Compiler.h>

#include <string_view>
#include <vector>

namespace Feather::CompilerDetail
{

ParsedUnit ParseWithSyntaxConfig(std::string_view Source, std::string_view GrammarConfig);

// 容错词法着色扫描：即使源码不完整也能按 .fgrammar 配置输出语义 Token、关键字表与类型表。
void ScanCustomSemanticTokens(std::string_view Source, std::string_view GrammarConfig,
                              std::vector<SemanticToken>& OutTokens, std::vector<std::string>& OutKeywords,
                              std::vector<std::string>& OutTypes);

} // namespace Feather::CompilerDetail
