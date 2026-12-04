#pragma once
#include <Feather/Runtime.h>
namespace Feather::Jit {
inline constexpr unsigned HotThreshold = 32;
inline constexpr size_t MaxInstructions = 65536;
inline constexpr size_t MaxCodeBytes = 64u << 20;
}
