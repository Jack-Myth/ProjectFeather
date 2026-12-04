#pragma once
#include "RuntimeAbi.hpp"
#include <Feather/Runtime.hpp>
namespace Feather {
struct RuntimeBridge {
    template<FeatherSiteOperation Operation>
    static void* Site(FeatherNativeActivation*, uint32_t) noexcept;
    template<FeatherStringOperation Operation>
    static uint64_t String(FeatherNativeActivation*, uint64_t, uint64_t, uint64_t) noexcept;
    static void WriteBarrier(Vm* Machine, ScriptObject* Owner) noexcept;
    static uint32_t Safepoint(Vm&, ExecutionState&, Frame&, uint32_t);
    static void Step(Vm&, ExecutionState&, Frame&, uint32_t, FeatherStepResult&);
};
}
