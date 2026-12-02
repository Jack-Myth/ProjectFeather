#pragma once
#include "../Codegen/RuntimeAbi.hpp"

// Fixed-width C ABI. The loader owns the mapped image for every live binding.
struct FeatherAotSites {
    const void* Entry;
    const void* Globals;
    const void* Fields;
    const void* Methods;
    const void* ArrayReceiver;
};
struct FeatherFieldSite {
    const void* Shape;
    uint32_t Slot;
    uint8_t Types;
};
struct FeatherMethodEntry { const void* Shape; uint64_t Target; };
using FeatherAotEntry = uint32_t (*)(const FeatherRuntimeAbi*, FeatherFrame*, void* Registers,
                                    const void* Constants, const bool* CollectionPending, uint32_t Pc,
                                    uint32_t Depth, const FeatherAotSites*);
struct FeatherAotFunction {
    uint32_t Constant;
    uint32_t Instructions;
    FeatherAotEntry Entry;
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
inline constexpr uint32_t FormatVersion = 1;
inline constexpr uint32_t WindowsX64 = 1;
}
