#pragma once
#include "../Codegen/RuntimeAbi.hpp"

namespace Feather::Codegen { struct SiteView; }

// Fixed-width C ABI. The loader owns the mapped image for every live binding.
using FeatherAotEntry = uint32_t (*)(const FeatherRuntimeAbi*, const Feather::Codegen::SiteView*, void* Registers,
                                    const bool* CollectFlag, FeatherNativeActivation* Activation, const void* Constants, uint32_t Pc);
using FeatherAotReplay = uint64_t (*)(const FeatherRuntimeAbi*, const Feather::Codegen::SiteView*, void* Arguments,
                                      const bool* CollectionPending, uint32_t DepthBudget);
struct FeatherAotFunction {
    uint32_t Constant;
    uint32_t Instructions;
    FeatherAotEntry Entry;
    FeatherAotReplay Replay;
};
struct FeatherAotModule {
    const char* Path;
    const char* ImportName;
    const uint8_t* Image;
    const uint8_t* Symbols;
    const FeatherAotFunction* Functions;
    uint32_t ImageSize, SymbolSize, FunctionCount;
};
struct FeatherAotBundle {
    uint32_t Magic, Version, Target, AbiVersion, AbiSize, ModuleCount;
    const FeatherAotModule* Modules;
};
namespace Feather::Aot {
inline constexpr uint32_t Magic = 0x31434e46;
inline constexpr uint32_t FormatVersion = 8;
inline constexpr uint32_t WindowsX64 = 1;
inline constexpr uint32_t LinuxX64 = 2;
inline constexpr uint32_t CurrentTarget() {
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
    return WindowsX64;
#elif defined(__linux__) && defined(__x86_64__)
    return LinuxX64;
#else
    return 0;
#endif
}
}
