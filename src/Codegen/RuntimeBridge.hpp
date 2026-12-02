#pragma once
#include "RuntimeAbi.hpp"
#include <Feather/Runtime.hpp>
namespace Feather {
struct RuntimeBridge {
    static uint32_t Safepoint(Vm&, ExecutionState&, Frame&, uint32_t);
    enum class Operation { Step, Rare, Arithmetic, Member };
    static void Step(Vm&, ExecutionState&, Frame&, uint32_t, FeatherStepResult&, Operation);
    static FeatherInstructionHelper Helper(const FeatherRuntimeAbi&, Op);
};
}
