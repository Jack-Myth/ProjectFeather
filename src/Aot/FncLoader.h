// 声明 AOT 原生镜像加载器辅助类（ImageLoader），用于校验 FeatherAotHeader 并构造 NativeImage。
#pragma once
#include <Feather/Aot.h>
#include "Format.h"

namespace Feather::Aot
{
// AOT 镜像加载与描述符访问辅助类
struct ImageLoader
{
    // 校验 .fnc 模块头部元数据与 ABI/ISA 兼容性，反序列化内嵌字节码并返回只读 NativeImage
    static FEATHER_API std::shared_ptr<const NativeImage> Open(const FeatherAotHeader* Info,
                                                               std::shared_ptr<void> Owner);

    static const FeatherAotModule& Descriptor(const NativeImage& Image)
    {
        return *Image.Descriptor;
    }
};
} // namespace Feather::Aot
