#include "RuntimeBridge.hpp"
#include "../Vm/Internal.hpp"
#if FEATHER_ENABLE_AOT
#include "ObjectLayout.hpp"
#endif

static_assert(offsetof(FeatherRuntimeAbi, Version) == 0 && offsetof(FeatherRuntimeAbi, StructSize) == 4);
static_assert(sizeof(FeatherStepResult) == 16);

namespace {
using Bridge = Feather::RuntimeBridge;
template<Bridge::Operation Operation>
void Execute(FeatherVm* Vm, FeatherExecution* State, FeatherFrame* Frame, uint32_t Pc, FeatherStepResult* Result) noexcept {
    try { Bridge::Step(*Vm, *State, *Frame, Pc, *Result, Operation); }
    catch (...) {
        State->NativeException = std::current_exception();
        *Result = {Pc, FeatherFault, 0};
    }
}
}

extern "C" {
static uint32_t FeatherSafepoint(FeatherVm* Vm, FeatherExecution* State, FeatherFrame* Frame, uint32_t Pc) {
    try { return Feather::RuntimeBridge::Safepoint(*Vm, *State, *Frame, Pc); }
    catch (...) { State->NativeException = std::current_exception(); return FeatherFault; }
}
static void FeatherExecuteInstruction(FeatherVm* Vm, FeatherExecution* State, FeatherFrame* Frame,
                                      uint32_t Pc, FeatherStepResult* Result) {
    Execute<Bridge::Operation::Step>(Vm, State, Frame, Pc, Result);
}
static void FeatherRuntimeOperation(FeatherVm* Vm, FeatherExecution* State, FeatherFrame* Frame,
                                   uint32_t Pc, FeatherStepResult* Result) {
    Execute<Bridge::Operation::Rare>(Vm, State, Frame, Pc, Result);
}
static void FeatherArithmetic(FeatherVm* Vm, FeatherExecution* State, FeatherFrame* Frame,
                              uint32_t Pc, FeatherStepResult* Result) {
    Execute<Bridge::Operation::Arithmetic>(Vm, State, Frame, Pc, Result);
}
static void FeatherMember(FeatherVm* Vm, FeatherExecution* State, FeatherFrame* Frame,
                          uint32_t Pc, FeatherStepResult* Result) {
    Execute<Bridge::Operation::Member>(Vm, State, Frame, Pc, Result);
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
#if FEATHER_ENABLE_AOT
static const void* FeatherLeafTarget(const FeatherFrame*, uint64_t Bits, uint32_t Arity) {
    Feather::VmValue Target{Bits};
    if (!Target.IsNativeObject() || Target.IsRaised()) return nullptr;
    auto* Callee = Target.NativeBox()->Script;
#ifdef FEATHER_TYPE_CONTRACTS
    if (Callee && !Callee->Body->ReturnType.empty()) return nullptr;
#endif
    return Callee && Callee->AotEntry && Arity == Callee->SimpleArity ? &Callee->AotSites : nullptr;
}
#endif
const FeatherRuntimeAbi* FeatherGetRuntimeAbi(void) {
#if FEATHER_ENABLE_AOT
    using Layout = Feather::NativeObjectLayout;
    static constexpr FeatherObjectOffsets Offsets{Layout::Shape, Layout::Capacity, Layout::Inline,
        Layout::InlineCount, Layout::Indexed, Layout::Data, Layout::Count};
#endif
    static constexpr FeatherRuntimeAbi Abi{1, sizeof(FeatherRuntimeAbi), FeatherSafepoint, FeatherExecuteInstruction,
        FeatherRuntimeOperation, FeatherArithmetic, FeatherMember, FeatherActiveFrame, FeatherNewArray
#if FEATHER_ENABLE_AOT
        , &Offsets, FeatherLeafTarget
#endif
    };
    return &Abi;
}
}

namespace Feather {
FeatherInstructionHelper RuntimeBridge::Helper(const FeatherRuntimeAbi& Abi, Op Code) {
    switch (Code) {
    case Op::Add: case Op::Sub: case Op::Mul: case Op::Div:
    case Op::AddConst: case Op::SubConst: case Op::MulConst:
        return Abi.Arithmetic;
    case Op::GetField: case Op::SetField: case Op::GetIndex: case Op::GetIndexOffset:
    case Op::SetIndex: case Op::ResolveMethod:
        return Abi.Member;
    case Op::NewInstance: case Op::NewObject: case Op::GetGlobal: case Op::SetGlobal:
    case Op::IsType: case Op::CheckType: case Op::MakeError: case Op::Throw:
    case Op::LocalRef: case Op::ReadRef: case Op::WriteRef: case Op::MakeCallback:
    case Op::ForeignFunction: case Op::FfiBind: case Op::ClassValue: case Op::EnumValue:
    case Op::MethodRef: case Op::ToByte: case Op::Negate:
        return Abi.RuntimeOperation;
    default:
        return Abi.ExecuteInstruction;
    }
}
}
