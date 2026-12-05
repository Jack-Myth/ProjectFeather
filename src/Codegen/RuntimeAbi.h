#pragma once
#include <Feather/Export.h>
#include <stdint.h>
#ifdef __cplusplus
namespace Feather { class Vm; class ScriptObject; struct ExecutionState; struct Frame; struct NativeContext; }
using FeatherVm = Feather::Vm;
using FeatherScriptObject = Feather::ScriptObject;
using FeatherNativeContext = Feather::NativeContext;
using FeatherExecution = Feather::ExecutionState;
using FeatherFrame = Feather::Frame;
extern "C" {
#else
typedef struct FeatherVm FeatherVm;
typedef struct FeatherScriptObject FeatherScriptObject;
typedef struct FeatherExecution FeatherExecution;
typedef struct FeatherNativeContext FeatherNativeContext;
typedef struct FeatherFrame FeatherFrame;
#endif

enum { FeatherRuntimeAbiVersion = 10 };
#define FEATHER_NATIVE_TRANSFER UINT32_MAX
// Nested native calls consume DepthBudget. On transfer, the host resumes the active VM frame.
typedef struct FeatherNativeActivation {
    FeatherNativeContext* Context;
    uint32_t DepthBudget;
} FeatherNativeActivation;
enum FeatherStepStatus { FeatherContinue, FeatherReturned, FeatherFault };
typedef struct FeatherStepResult {
    uint32_t NextPc;
    uint32_t Status;
    uint64_t Value;
} FeatherStepResult;

typedef void (*FeatherInstructionHelper)(FeatherVm*, FeatherExecution*, FeatherFrame*, uint32_t, FeatherStepResult*);
typedef struct FeatherFrameView {
    FeatherFrame* Frame;
    const void* Function; // Bound function identity, including after a tail call.
    void* Registers;
    const void* Constants;
    uint32_t RegisterCount;
} FeatherFrameView;

// Byte offsets supplied by the host. The artifact never embeds a C++ object layout.
typedef struct FeatherObjectOffsets {
    uint32_t Shape, Fields, FieldCount, Indexed, Data, Count;
    uint32_t BoxScript, RuntimeSites, Age, OwnerVm;
} FeatherObjectOffsets;
// Both backends index the same helper table. Each operation reads its operands at the verified Pc.
typedef void* (*FeatherSiteHelper)(FeatherNativeActivation*, uint32_t Pc);
enum FeatherSiteOperation {
    FeatherCall, FeatherNewInstance, FeatherArrayAdd, FeatherStringSlow, FeatherSiteCount
};
// Leaf operations consume boxed operands directly. UINT64_MAX requests VM execution at the same PC.
typedef uint64_t (*FeatherStringHelper)(FeatherNativeActivation*, uint64_t Left, uint64_t Right, uint64_t Input);
enum FeatherStringOperation { FeatherConcat, FeatherStringIndexGet, FeatherStringIndexSet, FeatherStringCount };
typedef struct FeatherRuntimeAbi {
    uint32_t Version;
    uint32_t StructSize;
    // Return the refreshed caller window on completion. A null result transfers
    // control to the host at the active frame and PC published by the helper.
    FeatherSiteHelper Sites[FeatherSiteCount];
    FeatherStringHelper Strings[FeatherStringCount];
    // Publish the pre-instruction root map and service a pending collection.
    uint32_t (*Safepoint)(FeatherVm*, FeatherExecution*, FeatherFrame*, uint32_t);
    // Operands and site caches belong to the verified image. Reacquire all
    // frame/register pointers after a call. Faults stay in the host execution.
    FeatherInstructionHelper ExecuteInstruction;
    // Reacquire storage after any operation that can enter/leave a frame.
    void (*ActiveFrame)(FeatherVm*, FeatherExecution*, FeatherFrameView*);
    // Store a new array in a verified destination. Caller owns window cleanup.
    uint32_t (*NewArray)(FeatherVm*, FeatherExecution*, FeatherFrame*, uint32_t Pc, uint32_t Destination);
#if FEATHER_ENABLE_AOT
    const FeatherObjectOffsets* ObjectOffsets;
#endif
    // Called only for an unremembered old owner. Cannot allocate or collect.
    void (*WriteBarrier)(FeatherVm* Vm, FeatherScriptObject* Owner);
    // Pure boxed numeric operation. UINT64_MAX delegates operand errors to the VM.
    uint64_t (*NumericBinary)(uint64_t Left, uint64_t Right, uint32_t Opcode);
} FeatherRuntimeAbi;

FEATHER_API const FeatherRuntimeAbi* FeatherGetRuntimeAbi(void);
#ifdef __cplusplus
}
#endif
