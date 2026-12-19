// stdio 动态原生模块入口：导出模块描述符并在初始化时将宿主提供的流绑定到 VM。
#include <Feather/NativeModule.h>
#include "StdIo.h"

namespace
{
Feather::Value Create(const Feather::NativeModuleContext& Context)
{
    if (!Context.Input || !Context.Output)
        return Feather::Value::Error("stdio requires input and output streams");
    Feather::InitStdIo(Context.Machine, *Context.Input, *Context.Output);
    return {};
}
} // namespace

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModule()
{
    static const Feather::NativeModuleDescriptor Descriptor{Feather::StdIoModuleGuid, "stdio", &Create};
    return &Descriptor;
}

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypes(Feather::NativeRegistry& Registry)
{
    Feather::ExportStdIo(Registry);
}
