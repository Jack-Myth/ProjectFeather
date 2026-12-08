#include "Render.hpp"

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModule() {
    static const Feather::NativeModuleDescriptor Descriptor{Feather::Render::Guid, "render", nullptr};
    return &Descriptor;
}
extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypes(Feather::NativeRegistry& R) {
    using namespace Feather::Render;
    ExportDevice(R);
    ExportBuffers(R);
    ExportPipeline(R);
    ExportImage(R);
    ExportFont(R);
    ExportMesh(R);
    ExportTextures(R);
    ExportCanvas2D(R);
}
