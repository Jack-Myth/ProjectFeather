// 定义原生枚举在 VM 类型注册表中的包装类型 NativeEnumType，供跨模块导入与反射共享枚举布局。
#pragma once

#include <Feather/Runtime.h>

namespace Feather
{
// 通过 VM 注册表为原生契约、导入字节码和反射提供同一份枚举定义（包括通过不同别名导入的场景）。
class NativeEnumType final : public NativeObjectType
{
public:
    NativeEnumType(Vm& Machine, NativeModuleGuid Id, const std::string& Name, std::shared_ptr<const Module> Owner)
        : NativeObjectType(Machine, Id, Name), Owner(std::move(Owner))
    {
    }

    const std::shared_ptr<const Module> Owner;
};
} // namespace Feather
