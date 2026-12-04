#pragma once

#include <Feather/Program.h>
#include <filesystem>

namespace Feather::Aot {
void Compile(const CompiledProgram& Program, std::string_view ModuleName, const std::filesystem::path& Output);
}
