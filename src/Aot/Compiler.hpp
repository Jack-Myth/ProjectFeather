#pragma once
#include <filesystem>
#include <span>
namespace Feather::Aot {
int CompileCommand(std::span<const std::filesystem::path> Arguments);
}
