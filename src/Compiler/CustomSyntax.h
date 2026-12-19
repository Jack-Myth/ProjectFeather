#pragma once
// 可配置语法前端入口：根据 .fgrammar 配置文本将源码解析为统一的 CompilerDetail::ParsedUnit。

#include "Ast.hpp"

#include <string_view>

namespace Feather::CompilerDetail
{

ParsedUnit ParseWithSyntaxConfig(std::string_view Source, std::string_view GrammarConfig);

} // namespace Feather::CompilerDetail
