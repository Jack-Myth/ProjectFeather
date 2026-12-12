#include "../Vm/NumericBinary.hpp"
#include "RuntimeBridge.h"
#include "../Value/StringMembers.h"
#ifdef FEATHER_ENABLE_FFI
#include "../ForeignRuntime.h"
#endif
#include <Feather/ByteBuffer.h>
#include <cstring>
#include "../Vm/Internal.h"

static_assert(offsetof(FeatherRuntimeAbi, Version) == 0 && offsetof(FeatherRuntimeAbi, StructSize) == 4);
static_assert(sizeof(FeatherStepResult) == 16);

uint32_t Feather::RuntimeBridge::AcceptsArrayElement(ScriptObject* Owner, uint64_t Bits) noexcept {
    try { return Owner->AcceptsElement(VmValue{Bits}); }
    catch (...) { return false; } // Resume the original VM operation to report the failure.
}

uint32_t Feather::RuntimeBridge::TryGrowArray(FeatherNativeActivation* A, uint64_t Owner) noexcept {
    if (!A || !A->Context || A->Context->Machine.CollectionPending) return 0;
    // Grow replaces native backing storage. It cannot run GC or set the collection flag.
    try { VmValue{Owner}.AsScriptObject()->GrowArray(); }
    catch (...) { return 0; }
    return 1;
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
    static constexpr FeatherRuntimeAbi Abi{FeatherRuntimeAbiVersion,
                                           sizeof(FeatherRuntimeAbi),
                                           Feather::StringMembers::QueryBits,
                                           [](uint64_t Left, uint64_t Right) -> uint32_t {
                                               auto* L = Feather::VmValue{Left}.StringBox();
                                               auto* R = Feather::VmValue{Right}.StringBox();
                                               return std::memcmp(L->Data, R->Data, L->Length) == 0;
                                           },
                                           Feather::RuntimeBridge::TryConcat,
                                           Feather::RuntimeBridge::LookupStringSlot,
                                           Feather::RuntimeBridge::ConcatStrings,
                                           Feather::RuntimeBridge::Substring,
                                           Feather::RuntimeBridge::AcceptsArrayElement,
                                           [](uint64_t V) { return Feather::IntegerBits(std::bit_cast<double>(V)); },
                                           [](uint64_t V) -> uint32_t {
                                               return !Feather::VmValue{V}.NativeBox()->Buffer->Owner->PointerFields;
                                           },
                                           [](uint64_t L, uint64_t R) { return Feather::IntegerOrModulo(
                                               std::bit_cast<double>(L), std::bit_cast<double>(R), Feather::Op::Mod); },
                                           Feather::RuntimeBridge::RestoreInline,
                                           Feather::RuntimeBridge::ReleaseInline,
                                           Feather::RuntimeBridge::ResumeAt,
                                           Feather::RuntimeBridge::UnwindAt,
                                           Feather::RuntimeBridge::StepState,
                                           FeatherStateBuffer,
                                           Feather::RuntimeBridge::TryNewInstance,
                                           Feather::RuntimeBridge::TryNewTyped,
                                           Feather::RuntimeBridge::AcceptsParameter,
                                           Feather::RuntimeBridge::BeginDirectExit,
#ifdef FEATHER_ENABLE_FFI
                                           Feather::Foreign::BoxResult,
#else
                                           nullptr,
#endif
                                           Feather::RuntimeBridge::ResumeDirect,
                                           Feather::RuntimeBridge::TryNativeMember,
                                           Feather::RuntimeBridge::TryCallNative,
                                           Feather::RuntimeBridge::ArrayOp,
                                           Feather::RuntimeBridge::TryGrowArray,
                                           [](void* Site, uint64_t Bits, const void* Hidden, uint64_t Self) -> uint32_t {
                                               auto& G = *static_cast<Feather::Codegen::TypeGuard*>(Site);
                                               auto* Env = static_cast<const Feather::TypeDescriptor*>(Hidden);
                                               Feather::VmValue Receiver{Self};
                                               if (!Env && G.Open && Receiver.IsScriptObject())
                                                   Env = Receiver.AsScriptObject()->GetTypeDescriptor();
                                               try { return Feather::MatchesGuard(G, Feather::VmValue{Bits}, Env); }
                                               catch (...) { return 0; }
                                           },
                                           Feather::RuntimeBridge::WorkerOp,
                                           Feather::RuntimeBridge::Poll,
                                           Feather::RuntimeBridge::MaterializeClosure,
                                           Feather::RuntimeBridge::ClosurePrototype};
    return &Abi;
}
}
