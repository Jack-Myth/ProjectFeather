#include "Window.hpp"

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModuleV3() {
    static const Feather::NativeModuleDescriptor Descriptor{Feather::WindowModuleGuid, "window", nullptr};
    return &Descriptor;
}

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypesV3(Feather::NativeRegistry& Registry) {
    Feather::ExportWindow(Registry, Feather::CreateSdlWindowHost());
}
