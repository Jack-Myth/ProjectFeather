#pragma once
#include <Feather/Detail/VmValue.hpp>
#include <array>
#include <cstddef>

namespace Feather {
struct ObjectShape;

namespace Codegen {
// Native code probes the VM-owned four-entry method and local-cast PICs in order.
// The VM inserts new receiver keys and accepted shapes at entry zero.
inline constexpr unsigned PicEntries = 4;
struct ShapeSite {
    const ObjectShape* Shape = nullptr;
    uint32_t Index = UINT32_MAX; // Field slot or index into the local cast table.
    // Nullable class fields admit null via the mask and objects via AcceptedShape.
    uint8_t AcceptedTypes = 0;
    uint8_t ArrayMask = 0; // Closed primitive Array<T> contract at a cast site.
    const ObjectShape* AcceptedShape = nullptr; // VM-validated local class field value.
};
struct MethodEntry {
    // Script shape, native class, or the VM's shared array-method key.
    const void* Receiver = nullptr;
    VmValue Target;
};
struct MethodSite {
    std::array<MethodEntry, PicEntries> Entries{};
};
using LocalCastCache = std::array<const ObjectShape*, PicEntries>;

struct ForeignSite {
    void* Entry = nullptr;
    void* Binding = nullptr;
    uint32_t* Depth = nullptr;
};
struct SiteView {
    const ForeignSite* Foreign = nullptr;
    const SiteView* const* Functions = nullptr; // VM-local AOT function bindings for this module.
    bool SimpleArity = false;
    bool CheckReturn = false;
    const uint64_t* Initialized = nullptr;
    VmValue* const* Globals = nullptr;
    const ShapeSite* Shapes = nullptr;
    const MethodSite* Methods = nullptr;
    const LocalCastCache* Casts = nullptr; // Reload after VM refill can grow the sparse table.
    const void* ArrayReceiver = nullptr;
};
static_assert(offsetof(MethodEntry, Receiver) == 0 && offsetof(MethodEntry, Target) == 8);
static_assert(offsetof(MethodSite, Entries) == 0 && sizeof(MethodSite) == 16 * PicEntries);
static_assert(sizeof(LocalCastCache) == 8 * PicEntries);
static_assert(std::is_standard_layout_v<SiteView>);
}
}
