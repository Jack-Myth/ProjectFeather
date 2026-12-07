#pragma once

#include <Feather/Program.h>
#include <filesystem>

namespace Feather::Aot {
struct EmitOptions {
    std::string DumpFunction;
    // Native selects the host ISA level and tunes instruction scheduling for the host CPU.
    std::string Cpu = "generic";
};

void Compile(const CompiledProgram& Program, std::string_view ModuleName, const std::filesystem::path& Output,
             const EmitOptions& Options = {});
}
