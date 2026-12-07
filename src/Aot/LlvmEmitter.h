#pragma once
#include "Compiler.h"
namespace Feather::Aot {
void EmitObject(const CompiledProgram&, std::string_view ModuleName, const std::filesystem::path&, const EmitOptions&);
}
