// 实现 JIT 引擎的热度判定、编译预算控制与原生入口绑定逻辑。
#include "JitEngine.h"
#include "../Codegen/Ir.h"
#include "../TypeParameters.hpp"

namespace Feather::Jit
{
const NativeFunction* Engine::Warm(const FunctionRuntime& Runtime, const bool* CollectionPending)
{
    if (Runtime.Sites.Native || Runtime.CompileAttempted || Mode == JitMode::Off || !Runtime.Rooted)
        return Runtime.Sites.Native;
    if (Mode == JitMode::Auto && ++Runtime.Heat < HotThreshold)
        return nullptr;
    // 无论编译成功与否，每个函数仅尝试编译一次，避免热点路径反复失败开销
    Runtime.CompileAttempted = true;
    if (Runtime.Body->Code.empty() || Runtime.Body->Code.size() > MaxInstructions || CodeBytes >= MaxCodeBytes)
        return nullptr;
    try
    {
        // 延迟初始化 x64 后端，避免未触发 JIT 时分配编译资源
        if (!Emitter)
            Emitter = CreateX64Backend();
        auto Compiled = Emitter->Compile(Runtime, CollectionPending, MaxCodeBytes - CodeBytes);
        if (Compiled)
        {
            Compiled->Constants = Runtime.Constants;
            if (auto Id = EntrySignature(*Runtime.Function->GetOwner(), *Runtime.Body))
                Compiled->EntrySignature = *Id;
            Functions.push_back(std::move(Compiled));
            CodeBytes += Functions.back()->Bytes;
            Runtime.Sites.Native = Functions.back().get();
            // 仅当函数满足可重放条件时，才将 DirectEntry 暴露给 FFI 直接回调快速路径
            if (Runtime.Sites.Native->Replayable)
                Runtime.CallbackEntry = Runtime.Sites.Native->DirectEntry;
        }
    }
    catch (const std::bad_alloc&)
    {
        // JIT 编译属于可选优化；内存不足时可安全降级回字节码解释执行与已预热的 IC。
    }
    return Runtime.Sites.Native;
}
} // namespace Feather::Jit
