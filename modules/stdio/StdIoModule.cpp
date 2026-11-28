#include <Feather/NativeModule.hpp>
#include "StdIo.hpp"

namespace {
Feather::Value Create(const Feather::NativeModuleContext& Context) {
    if (!Context.Input || !Context.Output)
        return Feather::Value::Error("stdio requires input and output streams");
    Feather::InitStdIo(Context.Machine, *Context.Input, *Context.Output);
    return {};
}
}

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModuleV2() {
    static const Feather::NativeModuleDescriptor Descriptor{
        Feather::StdIoModuleGuid,
        "stdio", &Create};
    return &Descriptor;
}

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypesV2(Feather::NativeRegistry& Registry) { Feather::ExportStdIo(Registry); }
