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

enum { FeatherRuntimeAbiVersion = 32 };
#define FEATHER_NATIVE_TRANSFER UINT32_MAX
// Nested native calls consume DepthBudget. On transfer, the host resumes the active VM frame.
typedef struct FeatherRootSpan {
    const struct FeatherRootSpan* Parent;
    const uint64_t* Values;
    uint32_t Count;
} FeatherRootSpan;
typedef struct FeatherNativeActivation {
    FeatherNativeContext* Context;
    uint32_t DepthBudget;
    uint32_t TailReusable;
    const FeatherRootSpan* Roots;
    const void* TypeEnvironment;
} FeatherNativeActivation;
enum FeatherStepStatus { FeatherContinue, FeatherReturned, FeatherFault };
typedef struct FeatherStepResult {
    uint32_t NextPc;
    uint32_t Status;
    uint64_t Value;
} FeatherStepResult;

// Byte offsets supplied by the host. The artifact never embeds a C++ object layout.
typedef struct FeatherObjectOffsets {
    uint32_t Shape, Locations, Fields, ScriptState, Data, Count;
    uint32_t StringLength, NativeMemory, BufferData, BufferSize;
    uint32_t StringNul, StringData, NativeMemoryKind;
    uint32_t CallableSites, Captures, FastNative;
    uint32_t Age, OwnerVm, ElementMask, StoreMask, Capacity, Kind, RememberedNext, RememberedHead;
    uint32_t InstanceType, VerifiedSignature, ClosureEnvironment;
} FeatherObjectOffsets;
// Passed through native direct calls. Bindings and constants belong to the
// physical caller's frozen module. Workers receive the remaining depth and verified
// parameters. A capturing LLVM worker also receives its current closure box.
typedef struct FeatherDirectContext {
    struct FeatherRuntimeAbi const* Abi;
    const void* const* Functions;
    const uint64_t* Constants;
    const uint8_t* CollectFlag;
    FeatherNativeActivation* Activation;
} FeatherDirectContext;
typedef struct FeatherRuntimeAbi {
    uint32_t Version;
    uint32_t StructSize;
    // Allocation-free leaves.
    uint32_t (*EqualStringBytes)(uint64_t Left, uint64_t Right); // Checked string tags and equal lengths.
    uint64_t (*TryConcat)(FeatherNativeActivation*, uint64_t Left, uint64_t Right); // UINT64_MAX on miss.
    // Interior pointer expires on any structural change. Never publish it in a VM frame.
    uint64_t* (*LookupStringSlot)(FeatherNativeActivation*, uint64_t Receiver, uint64_t Key);
    // Allocating string operations. Roots links the live native frames until return.
    uint64_t (*ConcatStrings)(FeatherNativeActivation*, const uint64_t* Parts, uint32_t Count);
    uint64_t (*Substring)(FeatherNativeActivation*, uint64_t Self, uint64_t Start, uint64_t Length, uint32_t HasLength);
    const FeatherObjectOffsets* ObjectOffsets;
    // Check a module-dependent element descriptor before a native store. Cannot enter script or collect.
    uint32_t (*AcceptsArrayElement)(FeatherScriptObject* Owner, uint64_t Value);
    // Binary64 words keep leaf calls independent of platform floating-point argument registers.
    uint32_t (*IntegerBits)(uint64_t Number);
    uint32_t (*CanStoreBufferByte)(uint64_t Receiver);
    uint64_t (*Remainder)(uint64_t Left, uint64_t Right);
    // Enter a virtual callee while rebuilding an outer-to-inner FrameState chain.
    // Arguments are boxed original actuals. No VM collection occurs during reconstruction.
    void* (*RestoreInline)(FeatherNativeActivation*, uint32_t CallPc, uint32_t Function,
                           const uint64_t* Arguments, uint32_t Count);
    void* (*ReleaseInline)(FeatherNativeActivation*, uint32_t Count);
    // Publish a reconstructed PC and transfer to the VM, which owns exception unwinding.
    uint32_t (*ResumeAt)(FeatherNativeActivation*, uint32_t Pc);
    // Execute an explicit throw in the reconstructed frame. The VM records its
    // source, clears consumed windows and selects the enclosing handler.
    uint32_t (*UnwindAt)(FeatherNativeActivation*, uint32_t FaultPc);
    // Execute one original instruction, or service a loop poll. The root span
    // is live until return, including across nested calls. Null transfers control.
    void* (*StepState)(FeatherNativeActivation*, uint32_t Pc, const uint64_t* Roots,
                       uint32_t RootCount, uint32_t PollOnly, uint32_t* NextPc);
    // Reserve a large publication buffer outside the native stack. Count zero
    // releases Buffer. This operation cannot collect or enter script code.
    uint64_t* (*StateBuffer)(FeatherNativeActivation*, uint64_t* Buffer, uint32_t Count);
    // Warmed allocations can proceed while collection is clear. UINT64_MAX requests the original VM operation.
    uint64_t (*TryNewInstance)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc);
    uint64_t (*TryNewTyped)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc,
                            const void* Environment, uint64_t Receiver, uint32_t StorageHint);
    // Check a module-dependent argument against the callee contract without running script or GC.
    uint32_t (*AcceptsParameter)(FeatherNativeActivation*, uint32_t Function, uint32_t Parameter, uint64_t Value,
                                 uint64_t FirstArgument, const void* CallableBox);
    // Reserve the original actuals followed by the register window on a cold return.
    uint64_t* (*BeginDirectExit)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc,
                                 const void* ClosureBox);
    uint64_t (*ForeignResult)(void* Binding, uint32_t Position, uint64_t Bits, uint64_t Previous);
    uint32_t (*ResumeDirect)(FeatherNativeActivation*, uint32_t CallPc);
    // Misses return UINT64_MAX. ResolveMethod writes the second word of its prepared pair.
    uint64_t (*TryNativeMember)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc,
                                uint64_t Receiver, uint64_t* Second);
    uint64_t (*TryCallNative)(FeatherNativeActivation*, const uint64_t* Window, uint32_t Count, uint32_t Method);
    // Owner is a checked, full array. Growing its backing storage cannot run VM collection
    // or enter script. Zero requests a cold exit before committing the append.
    uint32_t (*TryGrowArray)(FeatherNativeActivation*, uint64_t Owner);
    // A positive result preserves the boxed value. Zero resumes the original cast/check.
    uint32_t (*MatchType)(void* Guard, uint64_t Value, const void* Environment, uint64_t Receiver);
    // Execute one supported non-calling operation. A miss precedes any visible store.
    uint64_t (*WorkerOp)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc,
                         const void* Environment, const uint64_t* Operands, uint32_t StorageHint);
    uint32_t (*Poll)(FeatherNativeActivation*);
    // Cold frame materialization cannot service VM collection.
    uint64_t (*MaterializeClosure)(FeatherNativeActivation*, uint32_t Target, const uint64_t* Captures, const void* Environment);
    uint64_t (*ClosurePrototype)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc, uint32_t Target, const void* Hidden, uint64_t Self);
} FeatherRuntimeAbi;

FEATHER_API const FeatherRuntimeAbi* FeatherGetRuntimeAbi(void);
#ifdef __cplusplus
}
#endif
