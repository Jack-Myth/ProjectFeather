#include "Window.hpp"

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModule() {
    static const Feather::NativeModuleDescriptor Descriptor{Feather::WindowModuleGuid, "window", nullptr};
    return &Descriptor;
}

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypes(Feather::NativeRegistry& Registry) {
    Feather::ExportWindow(Registry, Feather::CreateSdlWindowHost());
}
