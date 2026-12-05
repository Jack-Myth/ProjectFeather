#include "../Vm/NumericBinary.hpp"
#include "RuntimeBridge.h"
#include "../Vm/Internal.h"
#if FEATHER_ENABLE_AOT
#include "ObjectLayout.h"
#endif

static_assert(offsetof(FeatherRuntimeAbi, Version) == 0 && offsetof(FeatherRuntimeAbi, StructSize) == 4);
static_assert(sizeof(FeatherStepResult) == 16);

void Feather::RuntimeBridge::WriteBarrier(Vm* Machine, ScriptObject* Owner) noexcept {
    Machine->Remember(Owner);
}

extern "C" {
static uint32_t FeatherSafepoint(FeatherVm* Vm, FeatherExecution* State, FeatherFrame* Frame, uint32_t Pc) {
    try { return Feather::RuntimeBridge::Safepoint(*Vm, *State, *Frame, Pc); }
    catch (...) { State->NativeException = std::current_exception(); return FeatherFault; }
}
static void FeatherExecuteInstruction(FeatherVm* Vm, FeatherExecution* State, FeatherFrame* Frame,
                                      uint32_t Pc, FeatherStepResult* Result) {
    try { Feather::RuntimeBridge::Step(*Vm, *State, *Frame, Pc, *Result); }
    catch (...) {
        State->NativeException = std::current_exception();
        *Result = {Pc, FeatherFault, 0};
    }
}
static void FeatherActiveFrame(FeatherVm*, FeatherExecution* State, FeatherFrameView* View) {
    if (State->Frames.empty()) { *View = {}; return; }
    auto& F = State->Frames.back();
    *View = {&F, F.Runtime, State->Values.data() + F.LocalsBase, F.Runtime->Constants, F.Runtime->RegisterCount};
}
static uint32_t FeatherNewArray(FeatherVm* Vm, FeatherExecution* State, FeatherFrame* Frame,
                               uint32_t Pc, uint32_t Destination) {
    if (FeatherSafepoint(Vm, State, Frame, Pc) == FeatherFault) return FeatherFault;
    try {
        State->Values.at(Frame->LocalsBase + Destination) = Feather::VmValue::FromScript(Vm->CreateArray());
        return FeatherContinue;
    } catch (...) { State->NativeException = std::current_exception(); return FeatherFault; }
}
const FeatherRuntimeAbi* FeatherGetRuntimeAbi(void) {
#if FEATHER_ENABLE_AOT
    using Layout = Feather::NativeObjectLayout;
    static constexpr FeatherObjectOffsets Offsets{Layout::Shape, Layout::Fields, Layout::FieldCount,
        Layout::Indexed, Layout::Data, Layout::Count, offsetof(Feather::VmNativeBox, Script),
        offsetof(Feather::FunctionRuntime, Sites), Layout::Age, Layout::OwnerVm};
#endif
    static constexpr FeatherRuntimeAbi Abi{FeatherRuntimeAbiVersion, sizeof(FeatherRuntimeAbi),
        {Feather::RuntimeBridge::Site<FeatherCall>, Feather::RuntimeBridge::Site<FeatherNewInstance>,
         Feather::RuntimeBridge::Site<FeatherArrayAdd>, Feather::RuntimeBridge::Site<FeatherStringSlow>},
        {Feather::RuntimeBridge::String<FeatherConcat>, Feather::RuntimeBridge::String<FeatherStringIndexGet>,
         Feather::RuntimeBridge::String<FeatherStringIndexSet>},
        FeatherSafepoint, FeatherExecuteInstruction, FeatherActiveFrame, FeatherNewArray,
#if FEATHER_ENABLE_AOT
        &Offsets,
#endif
        Feather::RuntimeBridge::WriteBarrier, Feather::NumericBinary
    };
    return &Abi;
}
}
