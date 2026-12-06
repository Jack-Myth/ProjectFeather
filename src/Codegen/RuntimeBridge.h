#pragma once
#include "RuntimeAbi.h"
#include <Feather/Runtime.h>
namespace Feather {
struct RuntimeBridge {
    static uint32_t AcceptsArrayElement(ScriptObject*, uint64_t) noexcept;
    static uint64_t TryConcat(FeatherNativeActivation*, uint64_t, uint64_t) noexcept;
    static uint64_t* LookupStringSlot(FeatherNativeActivation*, uint64_t, uint64_t) noexcept;
    static uint64_t TryNewInstance(FeatherNativeActivation*, uint32_t, uint32_t) noexcept;
    static uint64_t* BeginDirectExit(FeatherNativeActivation*, uint32_t, uint32_t, uint32_t, uint32_t) noexcept;
    static uint32_t ResumeDirect(FeatherNativeActivation*, uint32_t) noexcept;
    static void* RestoreInline(FeatherNativeActivation*, uint32_t, uint32_t, const uint64_t*, uint32_t) noexcept;
    static void* ReleaseInline(FeatherNativeActivation*, uint32_t) noexcept;
    static uint32_t UnwindAt(FeatherNativeActivation*, uint32_t) noexcept;
    static uint32_t ResumeAt(FeatherNativeActivation*, uint32_t) noexcept;
    static void* StepState(FeatherNativeActivation*, uint32_t, const uint64_t*, uint32_t, uint32_t, uint32_t*) noexcept;
};
}
