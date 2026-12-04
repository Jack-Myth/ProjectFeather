#pragma once
#include <filesystem>
// Versioned shared-module entry point. Both the argument storage and strings belong to featherc.
using FeatherAotCompile = int(int Count, const std::filesystem::path::value_type* const* Arguments) noexcept;
