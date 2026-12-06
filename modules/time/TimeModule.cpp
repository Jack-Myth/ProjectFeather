#include <Feather/NativeModule.h>
#include "Time.h"

namespace {
Feather::Value Create(const Feather::NativeModuleContext& Context) {
    Context.Machine.ModuleState(Feather::TimeModuleGuid) = Feather::CreateSystemTimeHost();
    return {};
}
}

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModuleV3() {
    static const Feather::NativeModuleDescriptor Descriptor{
        Feather::TimeModuleGuid,
        "time", &Create};
    return &Descriptor;
}

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypesV3(Feather::NativeRegistry& Registry) {
    Feather::ExportTime(Registry);
}
