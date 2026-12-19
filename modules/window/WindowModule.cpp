// Feather 原生窗口模块的动态库导出入口，向运行时提供模块描述符并注册窗口类型。
#include "Window.hpp"

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModule()
{
    static const Feather::NativeModuleDescriptor Descriptor{Feather::WindowModuleGuid, "window", nullptr};
    return &Descriptor;
}

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypes(Feather::NativeRegistry& Registry)
{
    Feather::ExportWindow(Registry, Feather::CreateSdlWindowHost());
}
