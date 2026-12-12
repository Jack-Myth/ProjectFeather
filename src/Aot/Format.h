#pragma once
#include "../Codegen/RuntimeAbi.h"

namespace Feather::Codegen { struct SiteView; }

// Fixed-width C ABI. The loader owns the mapped image for every live binding.
using FeatherAotEntry = uint32_t (*)(const FeatherRuntimeAbi*, const Feather::Codegen::SiteView*, void* Registers,
                                    const bool* CollectFlag, FeatherNativeActivation* Activation, const void* Constants, uint32_t Pc);
struct FeatherAotFunction {
    uint32_t Constant;
    uint32_t Instructions;
    FeatherAotEntry Entry;
    const void* CallbackEntry;
    const void* CallableEntry;
    uint32_t MayCollect;
};
struct FeatherAotModule {
    const char* Path;
    const char* Reserved;
    const uint8_t* Image;
    const uint8_t* Symbols;
    const FeatherAotFunction* Functions;
    uint32_t ImageSize, SymbolSize, FunctionCount;
};
struct FeatherAotHeader {
    uint32_t Magic, Version, Target, AbiVersion, AbiSize, ModuleCount;
    uint32_t IsaLevel; // Cumulative x86-64 psABI level (1 = baseline).
    const FeatherAotModule* Modules;
    uint64_t Layout;
};
namespace Feather::Aot {
inline constexpr uint32_t Magic = 0x31434e46;
inline constexpr uint32_t FormatVersion = 18;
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
