#pragma once
#include <Feather/Program.h>
#include <filesystem>
namespace Feather::Aot {
void EmitObject(const CompiledProgram&, std::string_view ModuleName, const std::filesystem::path&);
}
