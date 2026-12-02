#pragma once
#include <stdint.h>
#ifdef __cplusplus
namespace Feather { class Vm; struct ExecutionState; struct Frame; }
using FeatherVm = Feather::Vm;
using FeatherExecution = Feather::ExecutionState;
using FeatherFrame = Feather::Frame;
extern "C" {
#else
typedef struct FeatherVm FeatherVm;
typedef struct FeatherExecution FeatherExecution;
typedef struct FeatherFrame FeatherFrame;
#endif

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
    uint32_t Shape, Capacity, Inline, InlineCount, Indexed, Data, Count;
} FeatherObjectOffsets;
typedef struct FeatherRuntimeAbi {
    uint32_t Version;
    uint32_t StructSize;
    // Publish the pre-instruction root map and service a pending collection.
    uint32_t (*Safepoint)(FeatherVm*, FeatherExecution*, FeatherFrame*, uint32_t);
    // Operands and site caches belong to the verified image. Reacquire all
    // frame/register pointers after a call. Faults stay in the host execution.
    FeatherInstructionHelper ExecuteInstruction;
    // These site-bound entry points share the interpreter's implementations.
    // RuntimeOperation handles globals, allocations, casts, references, errors
    // and FFI. ExecuteInstruction also supports call windows and continuations.
    FeatherInstructionHelper RuntimeOperation;
    FeatherInstructionHelper Arithmetic;
    FeatherInstructionHelper Member;
    // Reacquire storage after any operation that can enter/leave a frame.
    void (*ActiveFrame)(FeatherVm*, FeatherExecution*, FeatherFrameView*);
    // Store a new array in a verified destination. Caller owns window cleanup.
    uint32_t (*NewArray)(FeatherVm*, FeatherExecution*, FeatherFrame*, uint32_t Pc, uint32_t Destination);
#ifdef FEATHER_ENABLE_AOT
    const FeatherObjectOffsets* ObjectOffsets;
    // Read-only lookup. Never allocates, collects, or enters a frame.
    const void* (*LeafTarget)(const FeatherFrame*, uint64_t Callable, uint32_t Arity);
#endif
} FeatherRuntimeAbi;

const FeatherRuntimeAbi* FeatherGetRuntimeAbi(void);
#ifdef __cplusplus
}
#endif
