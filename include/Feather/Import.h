#pragma once
// 提供 VM 模块导入解析器的注册入口。

#include <Feather/Runtime.h>

namespace Feather
{

// 为指定 VM 安装唯一的模块导入解析器；每次导入都会传入调用方模块 ID 与目标标识符。
FEATHER_API void RegisterModuleImport(Vm& Machine, ModuleImportCallback Callback);

} // namespace Feather
