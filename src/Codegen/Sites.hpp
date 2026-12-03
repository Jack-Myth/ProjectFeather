#pragma once
#include <Feather/Detail/VmValue.hpp>
#include <array>
#include <cstddef>

namespace Feather {
struct ObjectShape;

namespace Codegen {
// Layout shared by bound native code and the VM. Only the VM refills a site.
inline constexpr unsigned PicEntries = 4;
struct ShapeSite {
    const ObjectShape* Shape = nullptr;
    uint32_t Index = UINT32_MAX; // Field slot or index into the local cast table.
    uint8_t AcceptedTypes = 0;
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

struct SiteView {
    VmValue Self; // Rooted, VM-local callable identity.
    const void* Replay = nullptr;
    const SiteView* const* Functions = nullptr; // VM-local AOT function bindings for this module.
    uint32_t Arity = 0;
    bool Pure = false;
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
