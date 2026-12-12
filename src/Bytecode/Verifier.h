#pragma once
#include <Feather/Runtime.h>

namespace Feather::Bytecode {
inline constexpr unsigned MaxConcatParts = 32;
enum class Kind { Uninit, Null, Bool, Byte, Number, String, Class, NonNullClass, Contract, Ref, Import, Dynamic };
struct Fact {
    Kind Tag = Kind::Uninit;
    // Number temporaries can carry a one-based constant index. Only the
    // verifier uses it. SSA represents literals as separate nodes.
    unsigned Id = 0;
    unsigned Application = UINT32_MAX;
    Fact TypeOnly() const { return Tag == Kind::Number ? Fact{Kind::Number} : *this; }
    bool operator==(const Fact&) const = default;
};
// A nullable class or a symbolic contract has no single primitive tag.
inline std::optional<ValueType> PrimitiveValueType(Kind Tag) {
    switch (Tag) {
    case Kind::Null: return ValueType::Null;
    case Kind::Bool: return ValueType::Bool;
    case Kind::Byte: return ValueType::Byte;
    case Kind::Number: return ValueType::Number;
    case Kind::String: return ValueType::String;
    default: return {};
    }
}
inline bool PlainValue(Kind Tag) {
    return PrimitiveValueType(Tag).has_value() || Tag == Kind::Class || Tag == Kind::NonNullClass;
}

// Which operand is non-null, and on which edge (fallthrough or jump).
struct NullTest { unsigned Operand, Edge; };
inline std::optional<NullTest> TestNull(const Instruction& I, Kind Left, Kind Right) {
    if (I.Code != Op::BranchEqual && I.Code != Op::BranchNotEqual) return {};
    unsigned Taken = (I.Code == Op::BranchNotEqual) != bool(I.Flags & Instruction::Invert);
    if (Left == Kind::Null) return NullTest{1, Taken};
    if (Right == Kind::Null) return NullTest{0, Taken};
    return {};
}

// Whether every value described by Actual satisfies Expected.
bool Implies(const Module&, Fact Actual, Fact Expected);
Fact Contract(const Module&, TypeId);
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
// Effects visible to a caller after a successful local script call. High
// numbered fields share a bit, which can only lose a reuse opportunity.
struct HeapWrites {
    uint64_t Fields = 0;
    bool Elements = false, Length = false, Unknown = false;
    // Set only when every visible write targets this argument directly.
    std::optional<unsigned> Parameter;
    static uint64_t Field(unsigned Slot) { return uint64_t{1} << (Slot < 63 ? Slot : 63); }
    bool operator==(const HeapWrites&) const = default;
    bool Merge(HeapWrites Other) {
        if (Other == HeapWrites{}) return false;
        auto Old = *this;
        if (Old == HeapWrites{}) Parameter = Other.Parameter;
        else if (Parameter != Other.Parameter) Parameter.reset();
        Fields |= Other.Fields;
        Elements |= Other.Elements;
        Length |= Other.Length;
        Unknown |= Other.Unknown;
        return *this != Old;
    }
};
// Effects of a verified built-in call on existing storage. The result may
// be a fresh allocation even when Writes is empty.
struct BuiltinEffects {
    HeapWrites Writes;
    bool MayThrow, MayGC;
};
BuiltinEffects DescribeBuiltin(const Instruction&);

struct VerificationTypes {
    std::vector<bool> Closed;
    std::optional<TypeId> ObjectType;
    std::map<Op, TypeId> BuiltinDeclarations;
    std::map<std::pair<TypeId, TypeId>, TypeId> UnaryApplications;
    explicit VerificationTypes(const Module&);
};
struct VerifiedFunction {
    std::shared_ptr<const VerificationTypes> Types;
    HeapWrites Writes;
    enum EntryKind : uint8_t { None, FrameEntry, HandlerEntry, LoopEntry };
    std::vector<VerifiedBlock> Blocks;
    std::vector<EntryKind> NativeEntries; // Indexed by bytecode PC.
    std::vector<CallWindow> Calls;
    std::map<unsigned, Kind> AddressTaken;
    // Live-in registers shared by GC, SSA block parameters and recovery.
    unsigned Words = 0;
    std::vector<uint64_t> LiveRegisters;
    bool Live(unsigned Pc, unsigned R) const {
        return LiveRegisters.empty() || ((LiveRegisters[size_t(Pc) * Words + R / 64] >> (R % 64)) & 1);
    }
    // Clear any temporary that can be read before it is written, including
    // hand-written bytecode that expects null after a consumed call window.
    unsigned EntryClearEnd = 0;
    bool ClearAfterCall = false;
    bool HasTypedInstructions = false;
    bool StableEnvironment = true, UsesOpenTypes = false, WritesParameters = false;
};
FEATHER_API VerifiedFunction VerifyFunction(const Module& Owner, const FunctionPrototype& Body,
                                            std::shared_ptr<const VerificationTypes> Types = {}, bool Prepare = true);
void SummarizeWrites(const Module& Owner, std::span<const std::shared_ptr<VerifiedFunction>> Functions);
// Reconstruct the pre-instruction state from a reachable block on the frozen image.
FEATHER_API RegisterState StateAt(const Module& Owner, const FunctionPrototype& Body, unsigned Pc);
Fact RegisterAt(const Module& Owner, const FunctionPrototype& Body, unsigned Pc, unsigned Reg);
// Replay one converged block once, including the facts on its outgoing edge.
using RegisterSnapshot = std::vector<std::pair<unsigned, Fact>>;
std::vector<RegisterSnapshot> BlockStates(const Module&, const FunctionPrototype&, const VerifiedBlock&);
void RemoveInstructions(FunctionPrototype& Body, const std::vector<bool>& Removed);
void Specialize(Module& Owner);

struct BoundLayouts {
    std::vector<BoundClassLayout> Classes;
    std::vector<unsigned> FieldSlots, MethodSlots;
    std::vector<FieldLocation> FieldLocations;
};
BoundLayouts BindLayouts(const Module& Owner);
}
