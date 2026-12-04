#pragma once

#include <Feather/Program.h>
#include <functional>

namespace Feather {

// Compile a complete UTF-8 source unit. Throws std::runtime_error on a source error.
using DeclarationResolver = std::function<std::optional<CompiledProgram>(std::string_view)>;
// Compiler-visible VM globals, e.g. {{"Scale", "(number)->number"}, {"Count", "number"}}.
using GlobalDeclarations = std::unordered_map<std::string, std::string>;
FEATHER_API CompiledProgram Compile(std::string_view Source, const DeclarationResolver& Resolve = {},
                                    const GlobalDeclarations& HostGlobals = {});

FEATHER_API CompiledProgram CompileNativeDeclarations(std::string_view Source);

} // namespace Feather
