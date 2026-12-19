// time 动态原生模块入口：导出模块描述符并在初始化时绑定默认系统时钟宿主。
#include <Feather/NativeModule.h>
#include "Time.h"

namespace
{
Feather::Value Create(const Feather::NativeModuleContext& Context)
{
    Context.Machine.ModuleState(Feather::TimeModuleGuid) = Feather::CreateSystemTimeHost();
    return {};
}
} // namespace

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModule()
{
    static const Feather::NativeModuleDescriptor Descriptor{Feather::TimeModuleGuid, "time", &Create};
    return &Descriptor;
}

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypes(Feather::NativeRegistry& Registry)
{
    Feather::ExportTime(Registry);
}
