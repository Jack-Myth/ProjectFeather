#include "Optimize.hpp"
#include "../Bytecode/InstructionWidth.hpp"

#include <algorithm>
#include <bit>

namespace Feather {
namespace {
using Code = std::vector<std::uint8_t>;
constexpr std::size_t LoadSize = 1 + sizeof(std::uint32_t);

Op At(const Code& Bytes, std::size_t Pc) { return static_cast<Op>(Bytes[Pc]); }

std::uint32_t Operand(const Code& Bytes, std::size_t Pc) {
    return std::uint32_t(Bytes[Pc+1]) | (std::uint32_t(Bytes[Pc+2]) << 8) |
           (std::uint32_t(Bytes[Pc+3]) << 16) | (std::uint32_t(Bytes[Pc+4]) << 24);
}
std::size_t JumpTarget(const Code& Bytes, std::size_t Pc) {
    return static_cast<std::size_t>(static_cast<std::int64_t>(Pc + JumpSize) +
                                    std::bit_cast<std::int32_t>(Operand(Bytes, Pc)));
}
bool IsArithmetic(Op Instruction) {
    return Instruction == Op::MulConst || Instruction == Op::AddConst || Instruction == Op::SubConst;
}

// Starting after [receiver, key], follow the RHS to the store. Bound the
// lookahead so nested expressions cannot make load-time optimization quadratic.
std::optional<std::size_t> MemberStore(const Code& Bytes, std::size_t Pc) {
    int Values = 0;
    for (unsigned I = 0; I < 32 && Pc < Bytes.size(); ++I) {
        const auto OpCode = At(Bytes, Pc);
        switch (OpCode) {
        case Op::GetLocal: case Op::GetGlobal: case Op::Const: case Op::Null:
        case Op::True: case Op::False: case Op::NewObject: ++Values; break;
        case Op::GetCallField: case Op::GetField: case Op::AddConst: case Op::SubConst: case Op::MulConst:
        case Op::Negate: case Op::ToByte: case Op::SetLocal: case Op::SetGlobal:
            if (Values < 1) return {};
            break;
        case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::GetMember:
        case Op::NotEqual: case Op::Equal: case Op::Less:
            if (Values < 2) return {};
            --Values;
            break;
        case Op::SetMember:
            if (Values == 1) return Pc;
            if (Values < 3) return {};
            Values -= 2;
            break;
        case Op::Call: {
            const int Args = Bytes[Pc + 1] | (Bytes[Pc + 2] << 8);
            if (Values <= Args) return {};
            Values -= Args;
            break;
        }
        default: return {};
        }
        Pc += 1 + OperandWidth(OpCode);
    }
    return {};
}

std::optional<std::size_t> LocalStoreEnd(const Code& Bytes, std::size_t Pc) {
    if (Pc >= Bytes.size()) return {};
    if (At(Bytes, Pc) == Op::StoreLocal) return Pc + LoadSize;
    if (Bytes.size() - Pc > LoadSize && At(Bytes, Pc) == Op::SetLocal &&
        At(Bytes, Pc + LoadSize) == Op::Pop) return Pc + LoadSize + 1;
    return {};
}

bool IsOffset(Op Instruction) {
    return Instruction == Op::AddConst || Instruction == Op::SubConst;
}

bool MatchesFieldUpdate(const Code& Bytes, std::size_t Pc, std::size_t Limit) {
    if (Limit - Pc < FieldUpdateSize) return false;
    const auto Receiver = Operand(Bytes, Pc);
    const auto Arithmetic = At(Bytes, Pc + 6 * LoadSize);
    return At(Bytes, Pc + 2 * LoadSize) == Op::GetLocal && Operand(Bytes, Pc + 2 * LoadSize) == Receiver &&
           At(Bytes, Pc + 3 * LoadSize) == Op::GetField &&
           Operand(Bytes, Pc + LoadSize) == Operand(Bytes, Pc + 3 * LoadSize) &&
           At(Bytes, Pc + 4 * LoadSize) == Op::GetLocal && Operand(Bytes, Pc + 4 * LoadSize) == Receiver &&
           At(Bytes, Pc + 5 * LoadSize) == Op::GetField &&
           (Arithmetic == Op::Add || Arithmetic == Op::Sub) &&
           At(Bytes, Pc + 6 * LoadSize + 1) == Op::SetMember &&
           At(Bytes, Pc + 6 * LoadSize + 2) == Op::Pop;
}

double SignedConstant(const Code& Bytes, std::size_t Pc, const Module& Program) {
    const double Number = Program.Constants[Operand(Bytes, Pc)].Numeric;
    return At(Bytes, Pc) == Op::SubConst ? -Number : Number;
}

bool DecodeArrayKey(const Code& Bytes, std::size_t& Pc, const Module& Program, ArrayKey& Key) {
    if (Bytes.size() - Pc <= LoadSize || At(Bytes, Pc) != Op::GetLocal) return false;
    Key.ArraySlot = Operand(Bytes, Pc);
    Pc += LoadSize;
    Key.Constant = At(Bytes, Pc) == Op::Const;
    if (!Key.Constant && At(Bytes, Pc) != Op::GetLocal) return false;
    Key.KeyId = Operand(Bytes, Pc);
    if (Key.Constant) {
        const auto Type = Program.Constants[Key.KeyId].Type;
        if (Type != Constant::Kind::Number && Type != Constant::Kind::Byte) return false;
    }
    Pc += LoadSize;
    Key.Adjusted = Pc < Bytes.size() && IsOffset(At(Bytes, Pc));
    if (Key.Adjusted) {
        Key.Delta = SignedConstant(Bytes, Pc, Program);
        Pc += LoadSize;
    }
    return true;
}

void MatchArrayConsumer(const Code& Bytes, const Module& Program, std::size_t Limit,
                        std::optional<std::size_t> Store, ArrayIndexPlan& Plan) {
    auto Pc = Plan.AccessEnd;
    if (!Store) {
        const bool Add = Pc < Limit && IsOffset(At(Bytes, Pc));
        if (Add) {
            Plan.Addend = SignedConstant(Bytes, Pc, Program);
            Pc += LoadSize;
        }
        if (Pc >= Limit || At(Bytes, Pc) != Op::StoreLocal) return;
        Plan.Operation = Add ? ArrayIndexPlan::Kind::AddToLocal : ArrayIndexPlan::Kind::ReadToLocal;
        Plan.Local = Operand(Bytes, Pc);
        Plan.ResumePc = Pc + LoadSize;
        Plan.ExtraCharges = Add ? 2 : 1;
    } else {
        if (At(Bytes, Pc) != Op::GetLocal) return;
        if (Pc + LoadSize == *Store) {
            Plan.Operation = ArrayIndexPlan::Kind::WriteLocal;
            Plan.Local = Operand(Bytes, Pc);
        } else {
            if (!DecodeArrayKey(Bytes, Pc, Program, Plan.Source) ||
                Pc + 1 != *Store || At(Bytes, Pc) != Op::GetMember) return;
            Plan.Operation = ArrayIndexPlan::Kind::CopyElement;
        }
        Plan.Discard = *Store + 1 < Bytes.size() && At(Bytes, *Store + 1) == Op::Pop;
        Plan.ResumePc = *Store + 1 + Plan.Discard;
        // The existing member store also consumes its trailing Pop.
        Plan.ExtraCharges = 2;
    }
}

void TagPlan(Code& Bytes, std::size_t Pc, Op Tag, std::uint32_t Id) {
    Bytes[Pc] = static_cast<std::uint8_t>(Tag);
    for (unsigned I = 0; I < sizeof(Id); ++I)
        Bytes[Pc + 1 + I] = static_cast<std::uint8_t>(Id >> (8 * I));
}

void MatchIndexedCall(Code& Bytes, std::size_t GlobalPc, std::size_t Limit, const ArrayIndexPlan& Array, SlotPlan& Plan) {
    auto CallPc = Array.AccessEnd;
    std::optional<std::uint32_t> CheckedType;
    if (CallPc < Limit && At(Bytes, CallPc) == Op::CheckType) {
        CheckedType = Operand(Bytes, CallPc);
        CallPc += LoadSize;
    }
    if (CallPc + 3 > Limit || At(Bytes, CallPc) != Op::Call || Bytes[CallPc + 1] != 1 ||
        Bytes[CallPc + 2] != 0 || Plan.IndexedCalls.size() > UINT32_MAX) return;
    const auto Id = static_cast<std::uint32_t>(Plan.IndexedCalls.size());
    Plan.IndexedCalls.push_back({Operand(Bytes, GlobalPc), Array.Key, CheckedType, CallPc});
    TagPlan(Bytes, GlobalPc, CallGlobalIndex, Id);
}

bool MatchFieldBranch(Code& Bytes, std::size_t Pc, std::size_t Limit, const Module& Program, SlotPlan& Plan) {
    const auto Less = Pc + 3 * LoadSize;
    const auto End = Less + 1 + 2 * JumpSize;
    if (End > Limit || At(Bytes, Less) != BranchLess || Plan.FieldBranches.size() > UINT32_MAX) return false;
    const bool ConstantFirst = At(Bytes, Pc) == Op::Const;
    const auto Local = Pc + (ConstantFirst ? LoadSize : 0);
    const auto Field = Local + LoadSize;
    const auto Literal = ConstantFirst ? Pc : Field + LoadSize;
    if (At(Bytes, Local) != Op::GetLocal || At(Bytes, Field) != Op::GetField || At(Bytes, Literal) != Op::Const)
        return false;
    const auto Id = Operand(Bytes, Literal);
    const auto& Constant = Program.Constants[Id];
    if (Constant.Type != Constant::Kind::Number && Constant.Type != Constant::Kind::Byte) return false;
    const auto PlanId = static_cast<std::uint32_t>(Plan.FieldBranches.size());
    Plan.FieldBranches.push_back({Operand(Bytes, Local), Operand(Bytes, Field), Id,
        Constant.Type == Constant::Kind::Number ? Constant.Numeric : Constant.ByteValue,
        ConstantFirst, End, JumpTarget(Bytes, Less + 1 + JumpSize)});
    if (ConstantFirst) Bytes[Local] = static_cast<std::uint8_t>(ReadLocalField);
    TagPlan(Bytes, Pc, BranchLocalField, PlanId);
    return true;
}

bool MatchBlock(const Code& Bytes, std::size_t Start, const Module& Program, SlotBlock& Block) {
    auto Pc = Start + LoadSize;
    if (Pc == Bytes.size()) return false;
    Block.Source = Operand(Bytes, Start);
    auto Next = At(Bytes, Pc);
    if (Next == Op::StoreLocal) {
        Block.Operation = SlotBlock::Kind::MoveLocal;
        Block.Destination = Operand(Bytes, Pc);
        Block.EndPc = Pc + LoadSize;
        return true;
    }
    const bool Literal = Next == Op::True || Next == Op::False || Next == Op::Null;
    if (Next == Op::GetLocal || Next == Op::Const || Literal) {
        Block.Operand = Literal ? static_cast<std::uint32_t>(Next) : Operand(Bytes, Pc);
        Pc += Literal ? 1 : LoadSize;
        if (Pc == Bytes.size()) return false;
        const auto Binary = At(Bytes, Pc);
        if (Binary == BranchEqual || Binary == BranchNotEqual) {
            Block.Operation = Literal ? SlotBlock::Kind::CompareEqualLiteral :
                Next == Op::GetLocal ? SlotBlock::Kind::CompareEqualLocal : SlotBlock::Kind::CompareEqualConstant;
            bool Negated = Binary == BranchNotEqual;
            if (At(Bytes, Pc + 1) == Op::False) {
                Negated = !Negated;
                Pc += 2;
            }
            Block.BinaryOp = Negated ? Op::NotEqual : Op::Equal;
            Block.EndPc = Pc + 1 + 2 * JumpSize;
            Block.FalsePc = JumpTarget(Bytes, Pc + 1 + JumpSize);
            return true;
        }
        if (Literal || (Next == Op::Const && Program.Constants[Block.Operand].Type != Constant::Kind::Number))
            return false;
        if (Binary == Op::Add || Binary == Op::Sub || Binary == Op::Mul || Binary == Op::Div) {
            ++Pc;
            const auto StoreEnd = LocalStoreEnd(Bytes, Pc);
            if (!StoreEnd) return false;
            Block.Operation = Next == Op::GetLocal ? SlotBlock::Kind::BinaryLocal : SlotBlock::Kind::BinaryConstant;
            Block.BinaryOp = Binary;
            Block.Destination = Operand(Bytes, Pc);
            Block.EndPc = *StoreEnd;
            return true;
        }
        if (Binary != BranchLess) return false;
        Block.Operation = Next == Op::GetLocal ? SlotBlock::Kind::CompareLocal : SlotBlock::Kind::CompareConstant;
        Block.EndPc = Pc + 1 + 2 * JumpSize;
        Block.FalsePc = JumpTarget(Bytes, Pc + 1 + JumpSize);
        return true;
    }
    if (!IsArithmetic(Next)) return false;
    while (Pc < Bytes.size() && IsArithmetic(At(Bytes, Pc))) {
        ++Block.StepCount;
        Pc += LoadSize;
    }
    const auto StoreEnd = LocalStoreEnd(Bytes, Pc);
    if (!StoreEnd) return false;
    Block.Operation = SlotBlock::Kind::Arithmetic;
    Block.Operand = Operand(Bytes, Pc);
    Block.EndPc = *StoreEnd;
    return true;
}
} // namespace

SlotPlan OptimizeFunction(FunctionPrototype& Body, const Module& Program) {
    auto& Bytes = Body.Code;
    SlotPlan Plan;
    std::vector<std::size_t> Targets;
    for (std::size_t Pc = 0; Pc < Bytes.size();) {
        const auto Instruction = At(Bytes, Pc);
        // Inspect the original destinations before slot and return-store fusion.
        if (Instruction == Op::SetLocal || Instruction == Op::StoreLocal || Instruction == Op::LocalRef)
            Plan.WritesParameters |= Operand(Bytes, Pc) < Body.ParameterCount;
        if (Instruction == Op::AddToLocal || Instruction == Op::AddConstToLocal)
            Plan.WritesParameters |= (Operand(Bytes, Pc) & 0xffff) < Body.ParameterCount;
        if (Instruction == Op::Try) Plan.Handlers.emplace_back(Pc + JumpSize, JumpTarget(Bytes, Pc));
        if (Instruction == Op::Jump || Instruction == Op::JumpIf || Instruction == Op::Try)
            Targets.push_back(JumpTarget(Bytes, Pc));
        if (Instruction == Op::Less || Instruction == Op::Equal || Instruction == Op::NotEqual) {
            auto Jump = Pc + 1;
            // An equality result is always boolean. Preserve both interior PCs for debug replay.
            if (Instruction != Op::Less && Bytes.size() - Jump >= 2 &&
                At(Bytes, Jump) == Op::False && At(Bytes, Jump + 1) == Op::Equal)
                Jump += 2;
            if (Bytes.size() - Jump >= 2 * JumpSize && At(Bytes, Jump) == Op::JumpIf &&
                At(Bytes, Jump + JumpSize) == Op::Jump && Operand(Bytes, Jump) == JumpSize)
                Bytes[Pc] = static_cast<std::uint8_t>(Instruction == Op::Less ? BranchLess :
                    Instruction == Op::Equal ? BranchEqual : BranchNotEqual);
        }
        Pc += 1 + OperandWidth(Instruction);
    }
    std::sort(Targets.begin(), Targets.end());
    std::size_t LoadStart = 0;
    for (std::size_t Pc = 0; Pc < Bytes.size();) {
        const auto Instruction = static_cast<Op>(Bytes[Pc] & 0x7f);
        if (Instruction == Op::GetLocal || Instruction == Op::Const) {
            const auto Entry = std::upper_bound(Targets.begin(), Targets.end(), Pc);
            if (MatchFieldBranch(Bytes, Pc, Entry == Targets.end() ? Bytes.size() : *Entry, Program, Plan)) {
                LoadStart = Pc = Plan.FieldBranches.back().TruePc;
                continue;
            }
        }
        if (Instruction == Op::GetLocal && Bytes.size() - Pc > LoadSize) {
            const auto Next = Pc + LoadSize;
            const auto Entry = std::upper_bound(Targets.begin(), Targets.end(), Pc);
            if ((At(Bytes, Next) == Op::GetField || At(Bytes, Next) == Op::GetCallField || At(Bytes, Next) == Op::PrepareCallField) && (Entry == Targets.end() || *Entry > Next)) {
                Bytes[Pc] = static_cast<std::uint8_t>(At(Bytes, Next) == Op::PrepareCallField ? ReadLocalCallField : ReadLocalField);
                LoadStart = Pc = Next + LoadSize;
                continue;
            }
            const auto KeyOp = At(Bytes, Next);
            if (KeyOp == Op::GetLocal || KeyOp == Op::Const) {
                const bool Field = KeyOp == Op::Const &&
                    Program.Constants[Operand(Bytes, Next)].Type == Constant::Kind::String;
                auto AfterKey = Pc;
                ArrayIndexPlan Array{};
                const bool Index = DecodeArrayKey(Bytes, AfterKey, Program, Array.Key);
                if (Field) AfterKey = Next + LoadSize;
                const auto Limit = Entry == Targets.end() ? Bytes.size() : *Entry;
                const bool Read = Index && AfterKey < Limit && At(Bytes, AfterKey) == Op::GetMember;
                auto Store = !Read && (Field || Index) ? MemberStore(Bytes, AfterKey) : std::nullopt;
                if (Store && *Store >= Limit) Store.reset();
                if (Index && (Read || Store) && Plan.Arrays.size() <= UINT32_MAX) {
                    Array.Operation = Read ? ArrayIndexPlan::Kind::Read : ArrayIndexPlan::Kind::Prepare;
                    Array.AccessEnd = AfterKey + Read;
                    MatchArrayConsumer(Bytes, Program, Limit, Store, Array);
                    const auto Id = static_cast<std::uint32_t>(Plan.Arrays.size());
                    Plan.Arrays.push_back(Array);
                    Bytes[Pc] = static_cast<std::uint8_t>(Read ? ReadLocalIndex : PrepareLocalIndex);
                    for (unsigned I = 0; I < sizeof(Id); ++I)
                        Bytes[Pc + 1 + I] = static_cast<std::uint8_t>(Id >> (8 * I));
                    if (Read && Pc == LoadStart + LoadSize && At(Bytes, LoadStart) == Op::GetGlobal &&
                        !std::binary_search(Targets.begin(), Targets.end(), Pc))
                        MatchIndexedCall(Bytes, LoadStart, Limit, Array, Plan);
                    if (Read) {
                        LoadStart = Pc = Array.AccessEnd;
                        continue;
                    }
                } else if (Field && Store) {
                    Bytes[Pc] = static_cast<std::uint8_t>(MatchesFieldUpdate(Bytes, Pc, Limit)
                        ? UpdateLocalField : PrepareLocalField);
                } else {
                    Store.reset();
                }
                if (Store) {
                    Bytes[*Store] = static_cast<std::uint8_t>(StoreLocalMember);
                    if (KeyOp == Op::GetLocal) Plan.ComputedKeyStores.push_back(*Store + 1);
                    LoadStart = Pc = AfterKey;
                    continue;
                }
            }
        }
        if (Instruction == Op::GetGlobal) LoadStart = Pc;
        if (Instruction == Op::Call) {
            const auto Resume = Pc + 1 + sizeof(std::uint16_t);
            const auto Count = std::size_t(Bytes[Pc + 1]) | (std::size_t(Bytes[Pc + 2]) << 8);
            // A trailing run of local loads can include operands of an enclosing expression.
            // The arity identifies the callee within that run. A global may only be the callee.
            if ((Pc - LoadStart) / LoadSize >= Count + 1 && Plan.Calls.size() <= UINT32_MAX) {
                const auto Start = Pc - (Count + 1) * LoadSize;
                const auto Interior = std::upper_bound(Targets.begin(), Targets.end(), Start);
                if (Interior == Targets.end() || *Interior > Pc) {
                    SlotCall Call{At(Bytes, Start) == Op::GetGlobal, Operand(Bytes, Start), {}, Resume};
                    Call.Arguments.reserve(Count);
                    for (auto Arg = Start + LoadSize; Arg < Pc; Arg += LoadSize)
                        Call.Arguments.push_back(Operand(Bytes, Arg));
                    const auto Id = static_cast<std::uint32_t>(Plan.Calls.size());
                    Plan.Calls.push_back(std::move(Call));
                    Bytes[Start] = static_cast<std::uint8_t>(CallFromSlots);
                    for (unsigned I = 0; I < sizeof(Id); ++I)
                        Bytes[Start + 1 + I] = static_cast<std::uint8_t>(Id >> (8 * I));
                }
            }
            if (Bytes.size() - Resume > LoadSize && At(Bytes, Resume) == Op::SetLocal &&
                At(Bytes, Resume + LoadSize) == Op::Pop)
                Bytes[Resume] = static_cast<std::uint8_t>(ReturnDestination);
        }
        SlotBlock Block{};
        if (Instruction == Op::GetLocal && MatchBlock(Bytes, Pc, Program, Block)) {
            auto Entry = std::upper_bound(Targets.begin(), Targets.end(), Pc);
            if ((Entry == Targets.end() || *Entry >= Block.EndPc) && Plan.Blocks.size() <= UINT32_MAX) {
                Block.FirstStep = Plan.Steps.size();
                for (std::size_t I = 0; I < Block.StepCount; ++I) {
                    auto StepPc = Pc + LoadSize * (I + 1);
                    Plan.Steps.push_back({At(Bytes, StepPc), Operand(Bytes, StepPc)});
                }
                // Preserve original PCs and interior instructions for debugger and slow-path execution.
                auto Id = static_cast<std::uint32_t>(Plan.Blocks.size());
                Bytes[Pc] = static_cast<std::uint8_t>(OptimizedLocal);
                for (unsigned I = 0; I < sizeof(Id); ++I)
                    Bytes[Pc+1+I] = static_cast<std::uint8_t>(Id >> (8*I));
                Plan.Blocks.push_back(Block);
                Pc = Block.EndPc;
                LoadStart = Pc;
                continue;
            }
        }
        Pc += 1 + OperandWidth(Instruction);
        if (Instruction != Op::GetLocal && Instruction != Op::GetGlobal) LoadStart = Pc;
    }
    // An outer assignment can be discovered before its nested RHS store.
    std::sort(Plan.ComputedKeyStores.begin(), Plan.ComputedKeyStores.end());
    return Plan;
}

} // namespace Feather
