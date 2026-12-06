#include "../Vm/NumericBinary.hpp"
#include "RuntimeBridge.h"
#include "../Vm/Internal.h"
#if FEATHER_ENABLE_AOT
#include "ObjectLayout.h"
#endif

static_assert(offsetof(FeatherRuntimeAbi, Version) == 0 && offsetof(FeatherRuntimeAbi, StructSize) == 4);
static_assert(sizeof(FeatherStepResult) == 16);

uint32_t Feather::RuntimeBridge::AcceptsArrayElement(ScriptObject* Owner, uint64_t Bits) noexcept {
    try { return Owner->AcceptsElement(VmValue{Bits}); }
    catch (...) { return false; } // Resume the original VM operation to report the failure.
}

extern "C" {
static uint64_t* FeatherStateBuffer(FeatherNativeActivation* A, uint64_t* Buffer, uint32_t Count) {
    if (!Count) {
        delete[] Buffer;
        return nullptr;
    }
    try { return new uint64_t[Count]; }
    catch (...) {
        A->Context->Execution.NativeException = std::current_exception();
        return nullptr;
    }
}
const FeatherRuntimeAbi* FeatherGetRuntimeAbi(void) {
#if FEATHER_ENABLE_AOT
    using Layout = Feather::NativeObjectLayout;
    static constexpr FeatherObjectOffsets Offsets{Layout::Shape, Layout::Fields,
        Layout::Indexed, Layout::Data, Layout::Count, Layout::Age, Layout::OwnerVm, Layout::ElementMask,
        Layout::Capacity, Layout::Kind, Layout::RememberedNext, Layout::RememberedHead};
#endif
    static constexpr FeatherRuntimeAbi Abi{FeatherRuntimeAbiVersion,
                                           sizeof(FeatherRuntimeAbi),
                                           Feather::RuntimeBridge::TryConcat,
                                           Feather::RuntimeBridge::LookupStringSlot,
#if FEATHER_ENABLE_AOT
                                           &Offsets,
#else
                                           nullptr,
#endif
                                           Feather::RuntimeBridge::AcceptsArrayElement,
                                           Feather::NumericBinary,
                                           Feather::RuntimeBridge::RestoreInline,
                                           Feather::RuntimeBridge::ReleaseInline,
                                           Feather::RuntimeBridge::ResumeAt,
                                           Feather::RuntimeBridge::UnwindAt,
                                           Feather::RuntimeBridge::StepState,
                                           FeatherStateBuffer,
                                           Feather::RuntimeBridge::TryNewInstance,
                                           Feather::RuntimeBridge::BeginDirectExit,
                                           Feather::RuntimeBridge::ResumeDirect};
    return &Abi;
}
}
