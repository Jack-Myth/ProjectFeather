#pragma once
#include "RuntimeAbi.h"
#include <Feather/Runtime.h>
namespace Feather {
namespace Jit { struct CallbackDirect; }
class ClosureObject;
struct RuntimeBridge {
#if FEATHER_ENABLE_JIT
    static FEATHER_API void BindCallback(Vm&, const FunctionRuntime&, Jit::CallbackDirect&);
#endif
    static uint32_t AcceptsArrayElement(ScriptObject*, uint64_t) noexcept;
    static uint64_t ConcatStrings(FeatherNativeActivation*, const uint64_t*, uint32_t) noexcept;
    static uint64_t Substring(FeatherNativeActivation*, uint64_t, uint64_t, uint64_t, uint32_t) noexcept;
    static uint64_t TryConcat(FeatherNativeActivation*, uint64_t, uint64_t) noexcept;
    static uint64_t* LookupStringSlot(FeatherNativeActivation*, uint64_t, uint64_t) noexcept;
    static uint64_t TryNativeMember(FeatherNativeActivation*, uint32_t, uint32_t, uint64_t, uint64_t*) noexcept;
    static uint64_t TryCallNative(FeatherNativeActivation*, const uint64_t*, uint32_t, uint32_t) noexcept;
    static uint64_t TryNewInstance(FeatherNativeActivation*, uint32_t, uint32_t) noexcept;
    static uint32_t TryGrowArray(FeatherNativeActivation*, uint64_t) noexcept;
    static uint64_t TryNewTyped(FeatherNativeActivation*, uint32_t, uint32_t, const void*, uint64_t, uint32_t) noexcept;
    static uint32_t AcceptsParameter(FeatherNativeActivation*, uint32_t, uint32_t, uint64_t) noexcept;
    static uint64_t* BeginDirectExit(FeatherNativeActivation*, uint32_t, uint32_t, const void*) noexcept;
    static uint32_t ResumeDirect(FeatherNativeActivation*, uint32_t) noexcept;
    static void* RestoreFrame(FeatherNativeActivation*, uint32_t, uint32_t, const uint64_t*, uint32_t, const ClosureObject*) noexcept;
    static void* RestoreInline(FeatherNativeActivation*, uint32_t, uint32_t, const uint64_t*, uint32_t) noexcept;
    static void* ReleaseInline(FeatherNativeActivation*, uint32_t) noexcept;
    static uint32_t UnwindAt(FeatherNativeActivation*, uint32_t) noexcept;
    static uint32_t ResumeAt(FeatherNativeActivation*, uint32_t) noexcept;
    static void* StepState(FeatherNativeActivation*, uint32_t, const uint64_t*, uint32_t, uint32_t, uint32_t*) noexcept;
};
}
