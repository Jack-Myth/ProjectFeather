#pragma once
// Feather 语言服务（LSP）入口：通过 stdio JSON-RPC 为编辑器提供诊断、语义高亮、补全、悬停、跳转、签名与内联提示。

#include <filesystem>
#include <optional>

namespace Feather::Cli
{

int RunLspServer(std::optional<std::filesystem::path> ModulePathOverride = {});

} // namespace Feather::Cli
