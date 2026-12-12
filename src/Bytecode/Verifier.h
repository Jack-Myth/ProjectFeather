#pragma once
#include <Feather/Runtime.h>

namespace Feather::Bytecode {
inline constexpr unsigned MaxConcatParts = 32;
enum class Kind { Uninit, Null, Bool, Byte, Number, String, Class, NonNullClass, Contract, Ref, ImportHead, ImportSelf, Dynamic };
struct Fact {
    Kind Tag = Kind::Uninit;
    unsigned Id = 0;
    unsigned Application = UINT32_MAX;
    bool operator==(const Fact&) const = default;
};
// Keys start runs of equal facts. The implicit initial run is Uninit.
using RegisterState = std::map<unsigned, Fact>;
struct VerifiedBlock {
    unsigned Begin, End;
    std::vector<unsigned> Successors;
    std::optional<unsigned> Handler;
    std::vector<unsigned> ThrowSites; // Pre-commit edges to this handler.
    std::optional<RegisterState> Entry; // Absent for unreachable blocks.
};
struct CallWindow { unsigned Pc, Base, End; };
struct VerifiedFunction {
    enum EntryKind : uint8_t { None, FrameEntry, HandlerEntry, LoopEntry };
    std::vector<VerifiedBlock> Blocks;
    std::vector<EntryKind> NativeEntries; // Indexed by bytecode PC.
    std::vector<CallWindow> Calls;
    std::set<unsigned> AddressTaken;
    // Live-in bits by PC. Locals always have homes for debugging and recovery.
    unsigned FirstTemp = 0, Words = 0;
    std::vector<uint64_t> LiveTemps;
    bool Live(unsigned Pc, unsigned R) const {
        if (R < FirstTemp || LiveTemps.empty()) return true;
        auto Temp = R - FirstTemp;
        return (LiveTemps[size_t(Pc) * Words + Temp / 64] >> (Temp % 64)) & 1;
    }
    bool HasTypedInstructions = false;
};
FEATHER_API VerifiedFunction VerifyFunction(const Module& Owner, const FunctionPrototype& Body);
// Specialization uses the converged entry facts. It does not change instruction addresses.
// Reconstruct the pre-instruction state from a reachable block on the frozen image.
FEATHER_API RegisterState StateAt(const Module& Owner, const FunctionPrototype& Body, unsigned Pc);
Fact RegisterAt(const Module& Owner, const FunctionPrototype& Body, unsigned Pc, unsigned Reg);
// Replay one converged block once, including the facts on its outgoing edge.
std::vector<RegisterState> BlockStates(const Module&, const FunctionPrototype&, const VerifiedBlock&);
void RemoveInstructions(FunctionPrototype& Body, const std::vector<bool>& Removed);
void Specialize(Module& Owner);

struct BoundLayouts {
    std::vector<BoundClassLayout> Classes;
    std::vector<unsigned> FieldSlots, MethodSlots;
    std::vector<FieldLocation> FieldLocations;
};
BoundLayouts BindLayouts(const Module& Owner);
}
