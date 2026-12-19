// network 动态原生模块入口：导出模块描述符并在模块初始化时安装默认网络限额。
#include <Feather/NativeModule.h>
#include "Network.h"

namespace
{
Feather::Value Create(const Feather::NativeModuleContext& Context)
{
    Feather::InitNetwork(Context.Machine, {});
    return {};
}
} // namespace

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModule()
{
    static const Feather::NativeModuleDescriptor Descriptor{Feather::NetworkModuleGuid, "network", &Create};
    return &Descriptor;
}

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypes(Feather::NativeRegistry& Registry)
{
    Feather::ExportNetwork(Registry);
}
