#pragma once
#include <Feather/Runtime.hpp>
#include <map>
#include "RuntimeAbi.hpp"
namespace Feather::Codegen {
inline constexpr unsigned LeafRegisterLimit = 32;
inline constexpr uint32_t SafeNativeDepthCap = 64;
// Outside the domain of checked boxed results, including canonical NaNs.
inline constexpr uint64_t ReplayMiss = UINT64_MAX;
enum class ReplayKind { None, Pure, TailStore, GuardedMutator };
struct ReplayPlan {
    ReplayKind Kind = ReplayKind::None;
    struct Field {
        unsigned Receiver, Name, ReadSite = UINT32_MAX, WriteSite = UINT32_MAX;
        unsigned Binding(bool Store) const { return Store ? WriteSite : ReadSite; }
    };
    std::vector<unsigned> NumericParameters;
    std::vector<Field> Fields;
    std::vector<unsigned> FieldAt; // Index of the slot address used by a field instruction.
    std::vector<bool> NumericEquality; // Other admitted comparisons have a definite boolean or null operand.
    unsigned BindingAt(unsigned Pc, bool Store) const { return Fields[FieldAt[Pc]].Binding(Store); }
};
#ifdef FEATHER_TYPE_CONTRACTS
bool NeedsParameterCheck(const FunctionPrototype& Body);
#endif
ReplayPlan ClassifyReplay(const FunctionPrototype& Body, const Module& Owner);

// Cold alternatives to scalar instructions. Calls select their helper from
// the live target; private replay never invokes a VM-owned operation.
constexpr FeatherSiteOperation SiteOperation(Op Code) {
    switch (Code) {
    case Op::Add: return FeatherConcat;
    case Op::GetIndex: return FeatherStringIndexGet;
    case Op::SetIndex: return FeatherStringIndexSet;
    case Op::NewInstance: return FeatherNewInstance;
    default: return FeatherSiteCount;
    }
}

struct NumericRegion {
    uint32_t Begin, End; // Half-open bytecode interval.
    std::vector<unsigned> Inputs; // Read before the first definition.
    struct Resident { unsigned Slot; bool LiveIn, Written; };
    std::vector<Resident> Residents; // Most frequently accessed slots first.
};

struct NaturalLoop {
    uint32_t Header, Latch;
    bool BottomTest = false; // An initial jump shares the latch comparison with subsequent iterations.
    uint32_t FirstPc() const { return BottomTest ? Latch : Header; }
    std::vector<uint32_t> Fields, Arrays, Globals, Methods, Calls;
    struct Induction {
        unsigned Slot;
        uint32_t Update;
        int32_t Step;
        unsigned StepSlot = UINT32_MAX;
        bool Subtract = false;
        bool Bounded = false;
    };
    std::optional<Induction> Counter;
    std::map<unsigned, unsigned> CallSources; // Dominating cached lookup of a callable.
};

struct RegisterUsage {
    uint32_t First = UINT32_MAX;
    uint32_t Last = 0;
    void Include(uint32_t BeginPc, uint32_t EndPc);
};
struct InstructionInfo {
    uint32_t Target = UINT32_MAX;
    uint32_t CallNameConstant = UINT32_MAX;
    bool Leader = false;
    bool LoopHeader = false;
    bool BackEdge = false;
    bool InLoop = false; // Within the span of a backward branch.
    // A dependent PC can only execute by fallthrough from its proof.
    bool NeedsPrefix = false;
    // Earlier PC that proved the receiver layout or array storage and count on this path.
    uint32_t LayoutSource = UINT32_MAX;
    uint32_t FieldSource = UINT32_MAX; // Previous read of this name on the same proven layout.
    bool KeepLayout = false;
    uint8_t NumericOperands = 0; // Proven A/B/C before this instruction.
    uint32_t DirtyIn = 0; // Possibly modified promoted slots on incoming edges.
    bool Numeric = false;
    bool NumericMove = false; // A scalar loop clone must reproduce the numeric-region input proof.
    bool KnownNumber(const Instruction& I, unsigned Slot) const {
        return ((NumericOperands & 1) && I.A == Slot) || ((NumericOperands & 2) && I.BC.B == Slot) ||
               ((NumericOperands & 4) && I.BC.C == Slot);
    }
    bool ConstantOperand = false;
    bool Safepoint = true;
};
// First/last operand uses, including implicit windows. Back-edges and handlers
// can extend liveness beyond these hints.
struct Analysis {
    static constexpr unsigned PromotionLimit = 24;
    Analysis(const FunctionPrototype& Function, const Module& Owner, unsigned Promote = 0);
    const std::string& CallName(const Module& Owner, uint32_t Pc) const;
    bool HasCalls = false;
    bool HasSiteOperations = false;
    std::vector<InstructionInfo> Sites;
    std::vector<RegisterUsage> Registers;
    std::vector<NumericRegion> NumericRegions;
    std::vector<NaturalLoop> Loops;
    std::vector<unsigned> HotRegisters;
};
}
