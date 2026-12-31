// 实现 CodegenHooks 全局注册表，供 libfeather 与 libfeather_runtime 共享。
#include "CodegenHooks.h"

namespace Feather::Codegen
{
namespace
{
CodegenHooks ActiveHooks{};
}

void RegisterCodegenHooks(const CodegenHooks& Hooks) noexcept
{
    ActiveHooks = Hooks;
}

const CodegenHooks& GetCodegenHooks() noexcept
{
    return ActiveHooks;
}
} // namespace Feather::Codegen
