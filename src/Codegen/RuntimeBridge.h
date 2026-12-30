// 声明 C++ 运行时桥接类 RuntimeBridge，将 VM 内部能力包装为 noexcept 静态接口，
// 供 FeatherRuntimeAbi 跳转表绑定给 JIT / AOT 本地代码调用。
#pragma once
#include "RuntimeAbi.h"
#include <Feather/Runtime.h>

namespace Feather
{
namespace Jit
{
struct CallbackDirect;
}
class ClosureObject;

// VM 与本地生成代码之间的静态桥接集合，封装安全点、分配、去优化帧重建与容器操作。
struct RuntimeBridge
{
#if FEATHER_ENABLE_JIT
    static FEATHER_API void BindCallback(Vm&, const FunctionRuntime&, Jit::CallbackDirect&);
#endif
    static uint64_t WorkerOp(FeatherNativeActivation*, uint32_t, uint32_t, const void*, const uint64_t*,
                             uint32_t) noexcept;
    static uint32_t Poll(FeatherNativeActivation*) noexcept;
    static uint64_t MaterializeClosure(FeatherNativeActivation*, uint32_t, const uint64_t*, const void*) noexcept;
    static uint64_t ClosurePrototype(FeatherNativeActivation*, uint32_t, uint32_t, uint32_t, const void*,
                                     uint64_t) noexcept;
    static uint64_t LookupVirtual(FeatherNativeActivation*, uint32_t, uint32_t, uint64_t) noexcept;
    static uint64_t LoadGlobalSlow(FeatherNativeActivation*, uint32_t, uint32_t, uint32_t) noexcept;
    static uint64_t ResolveMethodSlow(FeatherNativeActivation*, uint32_t, uint32_t, uint64_t, uint64_t*) noexcept;
    static uint64_t GetMemberSlow(FeatherNativeActivation*, uint32_t, uint32_t, uint64_t) noexcept;
    static uint64_t CallAny(FeatherNativeActivation*, uint32_t, uint32_t, const uint64_t*, uint32_t, uint32_t) noexcept;
    static uint64_t PrepareThrow(FeatherNativeActivation*, uint32_t, uint32_t, uint64_t) noexcept;
    static uint32_t WarmShapeCache(FeatherNativeActivation*, uint32_t, uint32_t, uint64_t) noexcept;
    static uint64_t ResolveExportSlow(FeatherNativeActivation*, uint32_t, uint32_t, uint64_t, uint32_t) noexcept;
    static uint64_t CastSlow(FeatherNativeActivation*, uint32_t, uint32_t, uint64_t, const void*, uint64_t) noexcept;
    static void RaiseRuntimeError(FeatherNativeActivation*, uint32_t, uint32_t, uint32_t) noexcept;
    static uint64_t CheckFieldStoreSlow(FeatherNativeActivation*, uint32_t, uint32_t, uint32_t, uint64_t,
                                        uint64_t) noexcept;
    static uint64_t CallVirtualSlow(FeatherNativeActivation*, uint32_t, uint32_t, const uint64_t*, uint32_t) noexcept;
    static uint64_t CallForeignSlow(FeatherNativeActivation*, uint32_t, uint32_t, uint64_t*, uint32_t) noexcept;
    static void RaiseParamError(FeatherNativeActivation*, uint32_t, uint32_t, uint32_t, uint32_t, uint64_t,
                                const void*) noexcept;
    static uint32_t PrepareTailCall(FeatherNativeActivation*, uint32_t, uint32_t, const uint64_t*, uint32_t,
                                    uint32_t) noexcept;
    static void RecordErrorOrigin(Vm&, const FunctionRuntime&, uint32_t, VmValue);
    static void SetStorageHint(ScriptObject&, uint32_t);
    static void CacheSlot(const FunctionRuntime&, unsigned, ScriptObject&, unsigned, VmValue);
    static uint32_t AcceptsArrayElement(ScriptObject*, uint64_t) noexcept;
    static uint64_t ConcatStrings(FeatherNativeActivation*, const uint64_t*, uint32_t) noexcept;
    static uint64_t Substring(FeatherNativeActivation*, uint64_t, uint64_t, uint64_t, uint32_t) noexcept;
    static uint64_t TryConcat(FeatherNativeActivation*, uint64_t, uint64_t) noexcept;
    static uint64_t* LookupStringSlot(FeatherNativeActivation*, uint64_t, uint64_t) noexcept;
    static uint64_t TryNativeMember(FeatherNativeActivation*, uint32_t, uint32_t, uint64_t, uint64_t*) noexcept;
    static uint64_t TryCallNative(FeatherNativeActivation*, const uint64_t*, uint32_t, uint32_t) noexcept;
    static uint64_t TryNewInstance(FeatherNativeActivation*, uint32_t, uint32_t) noexcept;
    static uint64_t ArrayOp(uint32_t, uint64_t, uint64_t, uint64_t) noexcept;
    static uint32_t TryGrowArray(FeatherNativeActivation*, uint64_t) noexcept;
    static uint64_t TryNewTyped(FeatherNativeActivation*, uint32_t, uint32_t, const void*, uint64_t, uint32_t) noexcept;
    static uint32_t AcceptsParameter(FeatherNativeActivation*, uint32_t, uint32_t, uint64_t, uint64_t,
                                     const void*) noexcept;
    static uint64_t* BeginDirectExit(FeatherNativeActivation*, uint32_t, uint32_t, const void*) noexcept;
    static uint32_t ResumeDirect(FeatherNativeActivation*, uint32_t) noexcept;
#if FEATHER_ENABLE_INTERPRETER
    static void* RestoreFrame(FeatherNativeActivation*, uint32_t, const FunctionRuntime*, const uint64_t*, uint32_t,
                              const ClosureObject*) noexcept;
#endif
    static void* RestoreInline(FeatherNativeActivation*, uint32_t, uint32_t, const uint64_t*, uint32_t) noexcept;
    static void* ReleaseInline(FeatherNativeActivation*, uint32_t) noexcept;
    static uint32_t UnwindAt(FeatherNativeActivation*, uint32_t) noexcept;
    static uint32_t ResumeAt(FeatherNativeActivation*, uint32_t) noexcept;
    static void* StepState(FeatherNativeActivation*, uint32_t, const uint64_t*, uint32_t, uint32_t, uint32_t*) noexcept;
};
} // namespace Feather
