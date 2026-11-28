#include <Feather/NativeModule.hpp>
#include "Render2D.hpp"

namespace {
Feather::Value Create(const Feather::NativeModuleContext& Context) {
    Feather::InitRender2D(Context.Machine, Feather::CreateBgfxRender2DHost());
    return {};
}
}

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModuleV2() {
    static const Feather::NativeModuleDescriptor Descriptor{
        Feather::Render2DModuleGuid,
        "render2d", &Create};
    return &Descriptor;
}

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypesV2(Feather::NativeRegistry& Registry) { Feather::ExportRender2D(Registry); }
