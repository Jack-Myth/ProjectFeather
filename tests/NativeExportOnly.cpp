#include <Feather/NativeModule.hpp>

namespace {
using namespace Feather;

constexpr NativeModuleGuid Guid{{0x39}};
Value Create(const NativeModuleContext&) {
    throw std::logic_error("declaration export executed runtime initialization");
}
}

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypesV2(Feather::NativeRegistry& Registry) {
    Registry.Function("Read", {NativeValueType::Number, {}}, [](NativeCallFrame&) { return Value::Number(1); });
}

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModuleV2() {
    static const NativeModuleDescriptor Descriptor{Guid, "exportonly", &Create};
    return &Descriptor;
}
