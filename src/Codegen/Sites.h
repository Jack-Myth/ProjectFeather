#pragma once
#include "BoxedType.hpp"
#include <array>
#include <cstddef>

namespace Feather {
struct ObjectShape;
struct TypeDescriptor;
struct TypeBindings;
class Module;
class Vm;
namespace Jit { struct NativeFunction; }

namespace Codegen {
// Native code probes the VM-owned method cache in most-recent-first order.
inline constexpr unsigned PicEntries = 4;
struct ShapeSite {
    const ObjectShape* Shape = nullptr;
    uint32_t Index = UINT32_MAX; // Byte offset for named field accesses.
    // Nullable class fields admit null via the mask and script objects via AcceptedInstance.
    uint8_t AcceptedTypes = 0;
    StorageKind FieldKind = StorageKind::Boxed;
    const TypeDescriptor* AcceptedInstance = nullptr; // Stable, validated field value type.
};
struct MethodEntry {
    // Script shape, native class, or the VM's shared array-method key.
    const void* Receiver = nullptr;
    VmValue Target;
};
struct MethodSite {
    std::array<MethodEntry, PicEntries> Entries{};
};
// One entry per expression in a frozen VM module. Expected and the positive
// proofs below it describe a single substitution of that expression.
struct TypeGuard {
    const TypeDescriptor* Expected = nullptr;
    const TypeDescriptor* AcceptedInstance = nullptr;
    BoxedTypeRange Scalars{};
    const TypeDescriptor* Environment = nullptr;
    const ObjectShape* InstanceShape = nullptr;
    const TypeDescriptor* ArrayApplication = nullptr; // Array<Expected>, populated on first allocation.
    uint16_t Id = 0;
    bool Open = false;
    Vm* Machine = nullptr;
    const Module* Owner = nullptr;
    TypeBindings* Bindings = nullptr;
};

struct ForeignSite {
    void* Entry = nullptr;
    void* Binding = nullptr;
    uint32_t* Depth = nullptr;
};
struct ExportSite {
    VmValue Namespace, Callable;
};
struct SiteView {
    const VmValue* Constants = nullptr;
    const VmValue* Imports = nullptr;
    const ExportSite* ExportSites = nullptr;
    uint32_t* NativeDepth = nullptr;
    const ForeignSite* Foreign = nullptr;
    const SiteView* const* Functions = nullptr; // VM-local AOT function bindings for this module.
    const void* CallableEntry = nullptr; // fastcc boxed adapter, scoped to Functions.
    uint32_t ParameterCount = 0;
    bool MayCollect = false;
    bool SimpleArity = false;
    bool CheckReturn = false;
    VmValue* const* Globals = nullptr;
    const ShapeSite* Shapes = nullptr;
    const MethodSite* Methods = nullptr;
    TypeGuard* Types = nullptr;
    const void* ArrayReceiver = nullptr;
    const VmValue* StringDefaults = nullptr;
    const Jit::NativeFunction* Native = nullptr; // Published when the JIT finishes compiling this target.
};
static_assert(offsetof(MethodEntry, Receiver) == 0 && offsetof(MethodEntry, Target) == 8);
static_assert(offsetof(MethodSite, Entries) == 0 && sizeof(MethodSite) == 16 * PicEntries);
static_assert(std::is_standard_layout_v<TypeGuard>);
static_assert(std::is_standard_layout_v<SiteView>);
}
}
