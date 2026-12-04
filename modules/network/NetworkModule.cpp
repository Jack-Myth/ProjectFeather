#include <Feather/NativeModule.h>
#include "Network.h"
namespace {
Feather::Value Create(const Feather::NativeModuleContext& Context) {
    Feather::InitNetwork(Context.Machine, {});
    return {};
}
}
extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModuleV2() {
    static const Feather::NativeModuleDescriptor Descriptor{
        Feather::NetworkModuleGuid, "network", &Create};
    return &Descriptor;
}

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypesV2(Feather::NativeRegistry& Registry) { Feather::ExportNetwork(Registry); }
