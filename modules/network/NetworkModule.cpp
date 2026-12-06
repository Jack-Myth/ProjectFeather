#include <Feather/NativeModule.h>
#include "Network.h"
namespace {
Feather::Value Create(const Feather::NativeModuleContext& Context) {
    Feather::InitNetwork(Context.Machine, {});
    return {};
}
}
extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModule() {
    static const Feather::NativeModuleDescriptor Descriptor{
        Feather::NetworkModuleGuid, "network", &Create};
    return &Descriptor;
}

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypes(Feather::NativeRegistry& Registry) { Feather::ExportNetwork(Registry); }
