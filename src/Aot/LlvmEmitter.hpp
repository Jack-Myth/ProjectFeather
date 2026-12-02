#pragma once
#include <Feather/Compiler.hpp>
#include <filesystem>
namespace Feather::Aot {
struct Script {
    std::string Path;
    CompiledProgram Program;
    std::string ImportName;
};
void EmitObject(std::span<const Script>, const std::filesystem::path&, bool Standalone);
}
