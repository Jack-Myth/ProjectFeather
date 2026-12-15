#pragma once
#include "../Bytecode/Verifier.h"
#include <ranges>

namespace Feather::Codegen {
using BlockId = uint32_t;
using ValueId = uint32_t;
using StateId = uint32_t;
inline constexpr uint32_t NoId = UINT32_MAX;

enum class Repr { Void, F64, I64, Bool, Ptr, Boxed };
// F64 operations have Feather's binary64 semantics, including ordered
// comparisons, signed zero, and ArithmeticResult's non-trapping division.
// Mod/bit operations use IntegerOrModulo semantics. No fast-math identities
// are valid. Box and F64 frame materialization canonicalize NaNs. The checked
// array-index conversion admits -0 as index zero and deopts on inexact input.
using ArrayLayout = StorageKind;
inline Repr StorageRepr(StorageKind Kind) {
    if (Kind == StorageKind::Float64) return Repr::F64;
    if (Kind == StorageKind::Byte8) return Repr::I64;
    if (Kind == StorageKind::Bool8) return Repr::Bool;
    return Repr::Boxed;
}
enum class IrOp {
    Parameter,
    Phi,
    Constant,
    Null,
    Absent,
    CatchSlot,
    HomeLoad,
    HomeStore,
    Projection,
    CheckValue,
    F64Bin,
    F64Cmp,
    F64Neg,
    I64Bin,
    I64Cmp,
    ByteToF64,
    ToIntegerBits,
    F64ToI64Checked,
    I64ToF64,
    Box,
    Unbox,
    GuardNonNull,
    GuardNumber,
    GuardShape,
    GuardBounds,
    GuardType,
    GuardCallable,
    LoadSlot,
    StoreSlot,
    LoadDynField,
    StoreDynField,
    LoadArrayData,
    LoadArrayLen,
    LoadArrayElem,
    StoreArrayElem,
    WriteBarrier,
    CallDirect,
    CallVirtual,
    CallDynamic,
    GuardAppendCapacity,
    ArrayAppend,
    NewArray,
    NewInstance,
    GuardAllocation, // Replay at the original allocation on pending GC or insufficient inline depth.
    SafepointPoll,
    LoadGlobal,
    RuntimeOp,
    InlineEnter,
    CheckReturn,
    InlineLeave,
    InlineArgument,
    CheckStore,
    EntryAt,
    EntrySlot,
    F64MinAssign,
    CounterStart,
    TryConcat, ConcatStrings, StringSubstring, StringQuery,
    LookupStringSlot,
    LoadDictionaryValue,
    StoreDictionaryValue,
    GuardBuffer, GuardString, BufferLength, StringLength, LoadStringByte, LoadBufferByte, StoreBufferByte, IsType, CallForeign, ResolveForeign, LoadImport, LoadExport, CallScalar, GuardBool, GuardClosure, LoadCapture, StringDefault
};
enum Effect : unsigned { MayThrow = 1, MayGC = 2, MayCall = 4, MayResize = 8, MayWrite = 16, MayDeopt = 32 };
enum class Address { None, ClassSlot, DynField, ArrayElem, ArrayMeta, Global, FrameHome, Dictionary, BufferBytes };
enum class Phase { BeforeOp, AfterCommit, Unwind };
enum class Exit { Jump, CondBranch, Return, Throw, Deopt };

// An absent slot is an uninitialized temporary. A Phi may select Absent on
// one edge only. In a boxed VM window that edge publishes the null word,
// which also contributes no GC root. External entries import only verified live slots.
// Home slots always refer to the materialized, address-taken VM local.
struct FrameSlot {
    unsigned Register;
    ValueId Value;
    bool Home = false;
    ValueId Present = NoId; // At a recovery-only join, false materializes the null word.
};
struct FrameState {
    unsigned Function, Pc;
    Phase Stage;
    StateId Caller = NoId;
    std::vector<FrameSlot> Slots;
    std::vector<unsigned> Byrefs;
    // The outer physical frame owns its immutable actual-argument snapshot.
    // For an inline frame this list includes the implicit receiver, if any.
    std::vector<ValueId> Arguments;
    unsigned ReturnDest = NoId;
    bool Discard = false;
    // Unwind installs the unraised exception at CatchRegister and resumes at
    // CatchPc. Omitted temporaries are cleared when publishing the catch frame.
    unsigned CatchPc = NoId, CatchRegister = NoId;
};
struct IrNode {
    IrOp Op;
    Repr Type;
    unsigned Function, Pc;
    // RuntimeOp runs the original Function/Pc helper once. Projection reads
    // an additional output slot of that same execution (e.g. ResolveMethod).
    std::vector<ValueId> Inputs;
    uint64_t Key = 0; // Constant bits/index, operator, field reference, guard identity or slot.
    Bytecode::Fact Fact{Bytecode::Kind::Dynamic};
    unsigned Effects = 0;
    Address Memory = Address::None;
    StateId State = NoId, Committed = NoId;
    ValueId Previous = NoId; // Previous ordered operation in this block, or its entry.
    bool CanonicalNaN = false;
    bool Guarded = false;     // Field fast path or resolved monomorphic call.
    unsigned Target = NoId;   // Local function constant for a bound call.
    bool Speculative = false; // Guard failure resumes the unexecuted loop header.
    uint64_t Binding = 0;     // Immutable profile identity for a guarded fast path.
    ArrayLayout Elements = ArrayLayout::Runtime;
    // Live boxed references at a GC point, including SSA-only live ranges.
    // Frame homes and the physical actual-argument vector are rooted by State.
    std::vector<ValueId> Roots;
    // Set after SSA packing. Aliases share one creation-site capture snapshot.
    ValueId VirtualClosure = NoId;

    bool IsLeafArrayCall() const {
        return Op == IrOp::RuntimeOp && Key == static_cast<unsigned>(Feather::Op::CallArrayMethod) &&
               !(Effects & MayGC);
    }
};
// These helpers take the node's boxed inputs in order and return a single
// result without publishing a physical interpreter frame.
inline bool UsesWorkerOp(Op Code) {
    return Code == Op::MakeClosure || Code == Op::BindFactory || Code == Op::NewObject ||
           Code == Op::LocalRef || Code == Op::ReadRef || Code == Op::WriteRef || Code == Op::CallArrayMethod;
}
struct Edge {
    BlockId To;
    std::vector<ValueId> Args;
    StateId State = NoId; // Committed bytecode edge; synthetic SSA edges may omit it.
};
struct ExceptionEdge {
    ValueId Site; // NoId denotes the terminator.
    BlockId Landing;
    StateId State;
};
struct Terminator {
    Exit Kind = Exit::Deopt;
    ValueId Input = NoId;
    StateId State = NoId;
    std::vector<Edge> Edges; // CondBranch: false, true.
};
struct IrBlock {
    std::vector<BlockId> Pred;
    std::vector<ValueId> Params, Code;
    Terminator End;
    std::vector<ExceptionEdge> Exceptions;
    unsigned CatchFunction = NoId, CatchPc = NoId;
};
// The owner is a frozen VM snapshot and must outlive both backend lowering
// and any profile-dependent guards. IDs never identify host addresses.
struct FunctionIR {
    std::shared_ptr<const Module> Owner;
    unsigned Function;
    std::vector<IrBlock> Blocks;
    std::vector<IrNode> Nodes;
    std::vector<FrameState> States;
};
inline const FunctionPrototype& BodyOf(const FunctionIR& IR, unsigned F) {
    const auto& C = IR.Owner->Constants.at(F);
    if (!C.Function) throw std::invalid_argument("SSA source is not a function");
    return *C.Function;
}
// Nodes and recovery states keep the bytecode location of their own
// function, which can differ from the outer function after inlining.
inline const Instruction& InstructionOf(const FunctionIR& IR, const auto& Site) {
    return BodyOf(IR, Site.Function).Code.at(Site.Pc);
}
// Site identities belong to the consumer's immutable IC snapshot. GuardShape
// tests the shape, slot binding and read/write contract. GuardCallable tests
// the effective target, binding convention and receiver (including overrides).
struct IrSite {
    enum class Kind { Field, Callable, Number, Array } Tag;
    uint64_t Identity;
    unsigned Target = NoId;
};
// InlineEnter checks the real frame-depth budget and callee entry contracts.
// Captured functions, bound factories with an unreconstructible environment,
// and mismatched call-window conventions must fail GuardCallable. A miss
// materializes BeforeOp and executes the original VM instruction once.
using IrProfile = std::map<std::pair<unsigned, unsigned>, IrSite>;
// Portable predictions refer to bytecode bindings. All hits require runtime guards.
FEATHER_API IrProfile PredictIrSites(const Module& Owner);
FEATHER_API FunctionIR BuildIr(std::shared_ptr<const Module> Owner, unsigned Function,
                               const Bytecode::VerifiedFunction& Verified, const IrProfile& Profile = {},
                               bool ResumeBlocks = false);
// Both backends use the verified call window and the immutable target prototype.
inline constexpr unsigned OrdinaryInlineDepth = 3;
// A nested traversal and its literal callback may use two additional logical frames.
inline constexpr unsigned MaxInlineDepth = OrdinaryInlineDepth + 2;
FEATHER_API bool ProvenReturn(const FunctionIR&, unsigned Function, ValueId);
FEATHER_API bool ReplayableCallback(const FunctionIR&);
FEATHER_API bool MayCollectOnDirectPath(const FunctionIR&);
FEATHER_API ValueId LiteralDefinition(const FunctionIR&, ValueId);
FEATHER_API ValueId InlineClosure(const FunctionIR&, StateId);
FEATHER_API std::vector<const FrameState*> FrameChain(const FunctionIR&, StateId);
FEATHER_API bool HasInlineTailCaller(const FunctionIR&, StateId);
FEATHER_API unsigned CallDepth(const FunctionIR&, StateId);
FEATHER_API bool HasDirectEntry(const Module&, unsigned Function);
FEATHER_API std::span<const ValueId> CallArguments(const FunctionIR&, const IrNode&);
FEATHER_API bool CanReuseTailFrame(const FunctionIR&, const IrNode&);
FEATHER_API bool CallArgumentProven(const FunctionIR&, const IrNode&, unsigned Index);
inline bool NeedsArgumentChecks(const FunctionIR& F, const IrNode& N) {
    return !(InstructionOf(F, N).Flags & Instruction::ArgumentsProven) && BodyOf(F, N.Target).NeedsParameterCheck();
}
// Only resolved, exact-arity calls and inline entries have a complete window.
inline auto ArgumentChecks(const FunctionIR& F, const IrNode& N) {
    unsigned Count = NeedsArgumentChecks(F, N) ? BodyOf(F, N.Target).ParameterCount : 0;
    return std::views::iota(0u, Count) | std::views::filter([&F, &N](unsigned J) {
        return !CallArgumentProven(F, N, J);
    });
}
// Outside the 16-bit type id range. Valid for a verified argument window
// whose contract is stable across every legal import binding or override.
inline constexpr unsigned BoundArguments = NoId - 1;
inline bool IsBoundImport(const FunctionIR& F, const IrNode& N) {
    return N.Op == IrOp::CallDynamic && !N.Inputs.empty() &&
           F.Nodes[N.Inputs.front()].Fact.Tag == Bytecode::Kind::Import &&
           InstructionOf(F, N).Code == Op::Call;
}
FEATHER_API unsigned ProvenCallSignature(const FunctionIR&, const IrNode&);
FEATHER_API bool CanCallDirect(const FunctionIR&, const IrNode&);
struct IrOptimizationStats {
    unsigned CallsInlined = 0, LoadsHoisted = 0, GuardsHoisted = 0, IntegerCounters = 0;
    unsigned ObjectsReplaced = 0;
};
struct InlineOptions {
    size_t MaxNodes = 600;
    size_t MaxCallbackNodes = 600;
    size_t MaxExactMethodNodes = 128;
    size_t MaxGrowth = 3000;
    size_t MaxCallbackGrowth = 3000;
    unsigned CallWeight = 1;
};
FEATHER_API IrOptimizationStats OptimizeIr(FunctionIR& IR, const IrProfile& Profile = {},
                                           const InlineOptions& Inlining = {});
FEATHER_API void VerifyIr(const FunctionIR& IR);
FEATHER_API std::string FormatIr(const FunctionIR& IR);
} // namespace Feather::Codegen
