// 注册宿主提供的模块导入回调，供 VM 在执行 import 语句时按需加载外部模块。
#include <Feather/Import.h>

#include <stdexcept>
#include <utility>

namespace Feather
{

// 为指定 VM 绑定模块导入解析器，空回调将直接抛出异常。
void RegisterModuleImport(Vm& Machine, ModuleImportCallback Callback)
{
    if (!Callback)
        throw std::invalid_argument("module import callback is empty");
    Machine.ImportCallback = std::make_shared<ModuleImportCallback>(std::move(Callback));
}

} // namespace Feather
