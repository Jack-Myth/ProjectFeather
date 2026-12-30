#pragma once
// 声明 featherc 按需动态加载 feather_llvm 插件的包装接口；插件不存在时抛出明确的 AOT 不可用错误。
#include "Compiler.h"

namespace Feather::Aot
{

void CompileViaLlvm(const CompiledProgram& Program, std::string_view ModuleName, const std::filesystem::path& Output,
                    const std::filesystem::path& CompilerDir, const EmitOptions& Options = {});

void CompileStandaloneViaLlvm(std::span<const BundleUnit> Modules, const std::filesystem::path& Output,
                              const std::filesystem::path& RuntimeDir, const std::filesystem::path& CompilerDir,
                              const EmitOptions& Options = {});

} // namespace Feather::Aot
