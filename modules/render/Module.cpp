#include "Render.hpp"

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModuleV3() {
    static const Feather::NativeModuleDescriptor Descriptor{Feather::Render::Guid, "render", nullptr};
    return &Descriptor;
}
extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypesV3(Feather::NativeRegistry& R) {
    using namespace Feather::Render;
    ExportDevice(R);
    ExportBuffers(R);
    ExportPipeline(R);
    ExportImage(R);
    ExportFont(R);
    ExportMesh(R);
    ExportTextures(R);
}
