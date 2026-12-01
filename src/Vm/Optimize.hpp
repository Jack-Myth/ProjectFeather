#pragma once

#include <Feather/Runtime.hpp>

namespace Feather {

// These tags exist only in the VM's private copy of validated bytecode.
constexpr auto BranchLess = static_cast<Op>(0x80 | static_cast<unsigned>(Op::Less));
constexpr auto BranchEqual = static_cast<Op>(0x80 | static_cast<unsigned>(Op::Equal));
constexpr auto BranchNotEqual = static_cast<Op>(0x80 | static_cast<unsigned>(Op::NotEqual));
constexpr auto OptimizedLocal = static_cast<Op>(0x80 | static_cast<unsigned>(Op::GetLocal));
constexpr auto CallFromSlots = static_cast<Op>(0x80 | static_cast<unsigned>(Op::Call));
constexpr auto ReturnDestination = static_cast<Op>(0x80 | static_cast<unsigned>(Op::SetLocal));
constexpr auto ReadLocalField = static_cast<Op>(0x80 | static_cast<unsigned>(Op::GetField));
constexpr auto ReadLocalCallField = static_cast<Op>(0x80 | static_cast<unsigned>(Op::PrepareCallField));
constexpr auto PrepareLocalField = static_cast<Op>(0x80 | static_cast<unsigned>(Op::Const));
constexpr auto UpdateLocalField = static_cast<Op>(0x80 | static_cast<unsigned>(Op::Add));
// GetLocal, Const, GetLocal, GetField, GetLocal, GetField, Add/Sub, SetMember, Pop.
constexpr std::size_t FieldLoadSize = 1 + sizeof(std::uint32_t);
constexpr std::size_t FieldUpdateSize = 6 * FieldLoadSize + 3;
constexpr auto ReadLocalIndex = static_cast<Op>(0x80 | static_cast<unsigned>(Op::GetMember));
constexpr auto PrepareLocalIndex = static_cast<Op>(0x80 | static_cast<unsigned>(Op::NewObject));
constexpr auto StoreLocalMember = static_cast<Op>(0x80 | static_cast<unsigned>(Op::SetMember));
constexpr std::size_t JumpSize = 1 + sizeof(std::uint32_t);

struct NumericStep {
    Op Operation;
    std::uint32_t Constant;
};

struct SlotBlock {
    enum class Kind { CompareLocal, CompareConstant, BinaryLocal, BinaryConstant, Arithmetic,
                      CompareEqualLocal, CompareEqualConstant, CompareEqualLiteral, MoveLocal };
    Kind Operation;
    Op BinaryOp;
    std::uint32_t Source;
    // Right operand for binary operations and comparisons, destination for arithmetic chains.
    std::uint32_t Operand;
    std::uint32_t Destination;
    std::size_t EndPc;
    std::size_t FalsePc;
    std::size_t FirstStep;
    std::size_t StepCount;
};

struct SlotCall {
    bool Global;
    std::uint32_t Target;
    std::vector<std::uint32_t> Arguments;
    std::size_t ResumePc;
};

struct ArrayKey {
    std::uint32_t ArraySlot;
    std::uint32_t KeyId;
    bool Constant;
    bool Adjusted;
    double Delta;
};

struct ArrayIndexPlan {
    enum class Kind { Read, ReadToLocal, AddToLocal, Prepare, WriteLocal, CopyElement };
    Kind Operation;
    ArrayKey Key;
    ArrayKey Source;
    std::uint32_t Local;
    double Addend;
    std::size_t AccessEnd;
    std::size_t ResumePc;
    unsigned ExtraCharges;
    bool Discard;
};

constexpr auto BranchLocalField = static_cast<Op>(0x80 | static_cast<unsigned>(Op::JumpIf));
constexpr auto CallGlobalIndex = static_cast<Op>(0x80 | static_cast<unsigned>(Op::GetGlobal));

struct FieldBranchPlan {
    std::uint32_t Receiver, Field, Constant;
    double Threshold;
    bool ConstantFirst;
    std::size_t TruePc, FalsePc;
    mutable const ObjectShape* Shape = nullptr;
    mutable std::uint32_t Slot = 0;
};

struct IndexedCallPlan {
    std::uint32_t Global;
    ArrayKey Key;
    std::optional<std::uint32_t> CheckedType;
    std::size_t CallPc;
};

struct SlotPlan {
    std::vector<IndexedCallPlan> IndexedCalls;
    std::vector<FieldBranchPlan> FieldBranches;
    std::vector<std::pair<std::size_t, std::size_t>> Handlers;
    bool WritesParameters = false;
    std::vector<SlotBlock> Blocks;
    std::vector<NumericStep> Steps;
    std::vector<SlotCall> Calls;
    std::vector<std::size_t> ComputedKeyStores;
    std::vector<ArrayIndexPlan> Arrays;
};

SlotPlan OptimizeFunction(FunctionPrototype& Body, const Module& Program);

} // namespace Feather
