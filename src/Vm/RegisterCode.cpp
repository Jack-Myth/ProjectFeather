#include "RegisterCode.hpp"
#include "../Bytecode/VerifiedCode.hpp"

#include <algorithm>
#include <cmath>

namespace Feather {
namespace {

using Instructions = std::span<const VerifiedInstruction>;
constexpr unsigned MaxRegionInstructions = 256;

// These fields share Aux only in instructions that need more than three operands.
struct Extra {
    std::uint16_t Target;
    std::uint8_t D;
    std::int8_t Offset;
};
constexpr auto Pack(Extra Fields) { return std::bit_cast<std::int32_t>(Fields); }
constexpr auto Unpack(std::int32_t Aux) { return std::bit_cast<Extra>(Aux); }

bool Starts(Instructions Src, std::initializer_list<Op> Pattern) {
    return Src.size() >= Pattern.size() && std::equal(Pattern.begin(), Pattern.end(), Src.begin(),
        [](Op Expected, const auto& Actual) { return Actual.Code == Expected; });
}

unsigned StoreSize(Instructions Src) {
    if (Starts(Src, {Op::StoreLocal})) return 1;
    return Starts(Src, {Op::SetLocal, Op::Pop}) ? 2 : 0;
}

bool BranchPair(Instructions Src) {
    return Starts(Src, {Op::JumpIf, Op::Jump}) && Src[0].Target() == Src[1].End;
}

struct ArrayKey {
    std::uint8_t Array, Index;
    std::int8_t Offset;
    unsigned Size;
};

std::optional<ArrayKey> ReadKey(Instructions Src, const Module& Program) {
    if (!Starts(Src, {Op::GetLocal, Op::GetLocal})) return {};
    ArrayKey Key{static_cast<std::uint8_t>(Src[0].Operand), static_cast<std::uint8_t>(Src[1].Operand), 0, 2};
    if (Src.size() > 2 && (Src[2].Code == Op::SubConst || Src[2].Code == Op::AddConst)) {
        auto Delta = Program.Constants[Src[2].Operand].Numeric;
        if (Src[2].Code == Op::SubConst) Delta = -Delta;
        if (!(Delta >= INT8_MIN && Delta <= INT8_MAX && std::trunc(Delta) == Delta)) return {};
        Key.Offset = static_cast<std::int8_t>(Delta);
        ++Key.Size;
    }
    return Key;
}

struct Statement {
    RegInst Inst;
    unsigned Size;
    std::optional<std::size_t> Target = {};
};

std::uint8_t Intern(RegRegion& Region, double Number) {
    // Preserve signed zero and NaN payloads. Each pool entry consumes at least one
    // public instruction, so the bounded region's pool index always fits in a byte.
    auto Bits = std::bit_cast<std::uint64_t>(Number);
    auto Found = std::find_if(Region.ConstNumbers.begin(), Region.ConstNumbers.end(),
        [Bits](double Entry) { return std::bit_cast<std::uint64_t>(Entry) == Bits; });
    auto Index = static_cast<std::uint8_t>(Found - Region.ConstNumbers.begin());
    if (Found == Region.ConstNumbers.end()) Region.ConstNumbers.push_back(Number);
    return Index;
}

std::optional<Statement> LowerArray(Instructions Src, const Module& Program, RegRegion& Region, ArrayKey Key) {
    auto Tail = Src.subspan(Key.Size);
    const auto A = Key.Array, I = Key.Index;
    if (Starts(Tail, {Op::GetMember})) {
        Tail = Tail.subspan(1);
        auto Size = Key.Size + 1;
        const bool Add = Starts(Tail, {Op::AddConst});
        if (auto Store = StoreSize(Tail.subspan(Add))) {
            auto Dest = static_cast<std::uint8_t>(Tail[Add].Operand);
            auto K = Add ? Intern(Region, Program.Constants[Tail[0].Operand].Numeric) : std::uint8_t{};
            return Statement{{Add ? RegOp::ArrayGetAddConst : RegOp::ArrayGet, Dest, A, I,
                              Pack({0, K, Key.Offset})}, Size + Add + Store};
        }
        const auto Right = ReadKey(Tail, Program);
        if (!Right || Key.Offset || Right->Offset) return {};
        Tail = Tail.subspan(Right->Size);
        Size += Right->Size;
        if (Starts(Tail, {Op::GetMember, Op::Less}) && Right->Array == A) {
            if (auto Store = StoreSize(Tail.subspan(2)))
                return Statement{{RegOp::ArrayCmpLt, static_cast<std::uint8_t>(Tail[2].Operand),
                                  A, I, Right->Index}, Size + 2 + Store};
        }
        if (!Starts(Tail, {Op::GetMember, Op::Equal}) && !Starts(Tail, {Op::GetMember, Op::NotEqual})) return {};
        bool Inverted = Tail[1].Code == Op::NotEqual;
        Tail = Tail.subspan(2);
        Size += 2;
        if (Starts(Tail, {Op::False, Op::Equal})) {
            Inverted = !Inverted;
            Tail = Tail.subspan(2);
            Size += 2;
        }
        if (BranchPair(Tail))
            return Statement{{RegOp::ArrayCmpNeqJmp, A, I, Right->Array,
                              Pack({0, Right->Index, static_cast<std::int8_t>(Inverted)})},
                             Size + 2, Tail[1].Target()};
    } else if (Starts(Tail, {Op::GetLocal, Op::SetMember, Op::Pop})) {
        return Statement{{RegOp::ArraySet, A, I, static_cast<std::uint8_t>(Tail[0].Operand), Key.Offset}, Key.Size + 3};
    } else if (auto Right = ReadKey(Tail, Program); Right && !Key.Offset && !Right->Offset &&
               Starts(Tail.subspan(Right->Size), {Op::GetMember, Op::SetMember, Op::Pop})) {
        return Statement{{RegOp::ArrayCopy, A, I, Right->Array, Right->Index}, Key.Size + Right->Size + 3};
    }
    return {};
}

std::optional<Statement> LowerStatement(Instructions Src, const Module& Program, RegRegion& Region) {
    const auto& First = Src.front();
    const auto A = static_cast<std::uint8_t>(First.Operand);
    if (First.Code == Op::Jump) return Statement{{RegOp::Jmp}, 1, First.Target()};
    if (First.Code == Op::AddConstToLocal) {
        auto K = Intern(Region, Program.Constants[First.Operand >> 16].Numeric);
        if (Src.size() == 2 && Src[1].Code == Op::Jump)
            return Statement{{RegOp::AddConstJmp, A, K}, 2, Src[1].Target()};
        return Statement{{RegOp::AddConst, A, A, K}, 1};
    }
    auto Tail = Src.subspan(1);
    if (auto Store = StoreSize(Tail)) {
        auto Dest = static_cast<std::uint8_t>(Tail[0].Operand);
        if (First.Code == Op::True || First.Code == Op::False)
            return Statement{{RegOp::LoadBool, Dest, static_cast<std::uint8_t>(First.Code == Op::True)}, 1 + Store};
        if (First.Code == Op::Const && Program.Constants[First.Operand].Type == Constant::Kind::Number)
            return Statement{{RegOp::LoadConstNum, Dest, Intern(Region, Program.Constants[First.Operand].Numeric)}, 1 + Store};
        if (First.Code == Op::GetLocal)
            return Statement{{RegOp::Move, Dest, A}, 1 + Store};
    }
    if (First.Code != Op::GetLocal) return {};
    if (BranchPair(Tail)) return Statement{{RegOp::JmpIfFalse, A}, 3, Tail[1].Target()};
    if (Starts(Tail, {Op::JumpIf})) return Statement{{RegOp::JmpIfTrue, A}, 2, Tail[0].Target()};
    if (Tail.size() >= 2 && BranchPair(Tail.subspan(2))) {
        auto Target = Tail[3].Target();
        auto B = static_cast<std::uint8_t>(Tail[0].Operand);
        if (Starts(Tail, {Op::GetLocal, Op::Less})) return Statement{{RegOp::CmpLtLocalJmp, A, B}, 5, Target};
        if (Starts(Tail, {Op::GetLocal, Op::Equal})) return Statement{{RegOp::CmpEqLocalJmp, A, B}, 5, Target};
        if (Starts(Tail, {Op::Const, Op::Less}) && Program.Constants[Tail[0].Operand].Type == Constant::Kind::Number)
            return Statement{{RegOp::CmpLtConstJmp, A, Intern(Region, Program.Constants[Tail[0].Operand].Numeric)}, 5, Target};
    }
    if (Starts(Tail, {Op::AddConst}) || Starts(Tail, {Op::SubConst})) {
        if (auto Store = StoreSize(Tail.subspan(1))) {
            double K = Program.Constants[Tail[0].Operand].Numeric;
            return Statement{{RegOp::AddConst, static_cast<std::uint8_t>(Tail[1].Operand), A,
                              Intern(Region, Tail[0].Code == Op::SubConst ? -K : K)}, 2 + Store};
        }
    }
    if (auto Key = ReadKey(Src, Program)) return LowerArray(Src, Program, Region, *Key);
    return {};
}

std::optional<RegRegion> LowerLoop(Instructions Src, std::span<const int> Heights, const Module& Program) {
    for (const auto& Inst : Src) {
        if ((Inst.Code == Op::GetLocal || Inst.Code == Op::SetLocal || Inst.Code == Op::StoreLocal) &&
            Inst.Operand > UINT8_MAX) return {};
        if (Inst.Code == Op::AddConstToLocal && (Inst.Operand & 0xffff) > UINT8_MAX) return {};
    }
    RegRegion Region{static_cast<std::uint32_t>(Src.front().Start), static_cast<std::uint32_t>(Src.back().Start)};
    std::vector<std::pair<unsigned, std::size_t>> Jumps;
    for (unsigned I = 0; I < Src.size();) {
        if (Heights[I] != 0) return {};
        auto Step = LowerStatement(Src.subspan(I), Program, Region);
        if (!Step) return {};
        if (Step->Target) {
            if (*Step->Target <= Src[I].Start &&
                !(I + Step->Size == Src.size() && *Step->Target == Region.EntryPc &&
                  (Step->Inst.Op == RegOp::Jmp || Step->Inst.Op == RegOp::AddConstJmp))) return {};
            Jumps.emplace_back(static_cast<unsigned>(Region.Code.size()), *Step->Target);
        }
        Region.Code.push_back(Step->Inst);
        Region.BailoutPc.push_back(static_cast<std::uint32_t>(Src[I].Start));
        I += Step->Size;
    }
    const auto End = static_cast<std::uint32_t>(Src.back().End);
    Region.Code.push_back({RegOp::Exit, 0, 0, 0, static_cast<std::int32_t>(End)});
    Region.BailoutPc.push_back(End);
    for (auto [Index, Target] : Jumps) {
        auto It = std::lower_bound(Region.BailoutPc.begin(), Region.BailoutPc.end(), Target);
        if (It == Region.BailoutPc.end() || *It != Target) return {};
        auto Label = static_cast<std::uint16_t>(It - Region.BailoutPc.begin());
        auto& Inst = Region.Code[Index];
        if (Inst.Op == RegOp::ArrayCmpNeqJmp) {
            auto Fields = Unpack(Inst.Aux);
            Fields.Target = Label;
            Inst.Aux = Pack(Fields);
        } else Inst.Aux = Label;
    }
    return Region;
}
} // namespace

ModuleRegisterRegions BuildRegisterRegions(const Module& Program) {
    ModuleRegisterRegions Result;
    ValidateModule(Program, [&](std::size_t Id, Instructions Code, std::span<const int> Heights) {
        std::size_t ExcludedEnd = 0;
        for (std::size_t I = 0; I < Code.size(); ++I) {
            const auto& Inst = Code[I];
            if (Inst.Code == Op::Try) ExcludedEnd = std::max(ExcludedEnd, Inst.Target());
            if (Inst.Code != Op::Jump || Inst.Target() > Inst.Start) continue;
            const auto Start = Inst.Target();
#ifdef FEATHER_TYPE_CONTRACTS
            // Pc zero also performs the function's parameter contract checks.
            if (!Start && !Program.Constants[Id].Function->ParameterTypes.empty()) continue;
#endif
            // Consider disjoint, innermost loops only. A protected range may extend past this backedge.
            const auto Limit = ExcludedEnd;
            ExcludedEnd = std::max(ExcludedEnd, Inst.End);
            if (Start < Limit) continue;
            auto Last = Code.begin() + I + 1;
            auto First = std::lower_bound(Code.begin(), Last, Start,
                [](const auto& Instruction, auto Pc) { return Instruction.Start < Pc; });
            if (Last - First > MaxRegionInstructions) continue;
            if (auto Region = LowerLoop({First, Last}, Heights.subspan(First - Code.begin()), Program))
                Result[Id].push_back(std::move(*Region));
        }
    });
    return Result;
}

struct RegisterValues {
    static bool Number(const Value& V) { return V.Type == ValueType::Number; }
    static double Numeric(const Value& V) { return V.Data.Numeric; }
    static bool Boolean(const Value& V) { return V.Data.Boolean; }

    static bool OwnsStorage(const Value& V) {
        return V.Type == ValueType::String || (V.Type == ValueType::Object && !V.ScriptReference);
    }
    static void Store(Value& V, double N) {
        if (OwnsStorage(V)) { V = Value::Number(N); return; }
        V.Type = ValueType::Number;
        V.ScriptReference = false;
        V.Data.Numeric = N;
    }
    static void Store(Value& V, bool B) {
        if (OwnsStorage(V)) { V = Value::Bool(B); return; }
        V.Type = ValueType::Bool;
        V.ScriptReference = false;
        V.Data.Boolean = B;
    }
    static bool Copy(Value& Dst, const Value& Src) {
        if (Number(Src)) Store(Dst, Numeric(Src));
        else if (Src.Type == ValueType::Bool) Store(Dst, Boolean(Src));
        else if (Src.Raised || Src.Type == ValueType::Byte) return false;
        else if (Src.Type == ValueType::Null && !OwnsStorage(Dst)) {
            Dst.Type = ValueType::Null;
            Dst.ScriptReference = false;
        } else Dst = Src;
        return true;
    }
    static bool Equal(const Value& A, const Value& B, bool& Result) {
        if (Number(A) && Number(B)) Result = Numeric(A) == Numeric(B);
        else if (A.Type == ValueType::Bool && B.Type == ValueType::Bool) Result = Boolean(A) == Boolean(B);
        else return false;
        return true;
    }
    static Value* Element(const Value& Receiver, const Value& Key, int Delta = 0) {
        if (!Receiver.IsScriptObject() || !Number(Key)) return nullptr;
        auto* Array = Receiver.Data.Script;
        if (!Array->Elements) return nullptr;
        auto Index = Array->GetArrayIndex(Numeric(Key) + Delta);
        return Index ? &(*Array->Elements)[*Index] : nullptr;
    }
};

std::uint32_t ExecuteRegisterRegion(const RegRegion& Region, Value* Locals, const bool& CollectionPending) {
    using V = RegisterValues;
    const auto* Base = Region.Code.data();
    const auto* Ip = Base;
    const auto* K = Region.ConstNumbers.data();
    for (;;) {
        const auto [Op, A, B, C, Aux] = *Ip;
        switch (Op) {
        case RegOp::Move:
            if (!V::Copy(Locals[A], Locals[B])) goto bailout;
            break;
        case RegOp::LoadBool: V::Store(Locals[A], B != 0); break;
        case RegOp::LoadConstNum: V::Store(Locals[A], K[B]); break;
        case RegOp::AddConst:
            if (!V::Number(Locals[B])) goto bailout;
            V::Store(Locals[A], V::Numeric(Locals[B]) + K[C]);
            break;
        case RegOp::AddConstJmp:
            if (CollectionPending || !V::Number(Locals[A])) goto bailout;
            V::Store(Locals[A], V::Numeric(Locals[A]) + K[B]);
            Ip = Base + Aux;
            continue;
        case RegOp::CmpLtLocalJmp:
            if (!V::Number(Locals[A]) || !V::Number(Locals[B])) goto bailout;
            if (!(V::Numeric(Locals[A]) < V::Numeric(Locals[B]))) { Ip = Base + Aux; continue; }
            break;
        case RegOp::CmpLtConstJmp:
            if (!V::Number(Locals[A])) goto bailout;
            if (!(V::Numeric(Locals[A]) < K[B])) { Ip = Base + Aux; continue; }
            break;
        case RegOp::CmpEqLocalJmp: {
            bool Equal;
            if (!V::Equal(Locals[A], Locals[B], Equal)) goto bailout;
            if (!Equal) { Ip = Base + Aux; continue; }
            break;
        }
        case RegOp::Jmp:
            if (Aux == 0 && CollectionPending) goto bailout;
            Ip = Base + Aux;
            continue;
        case RegOp::JmpIfFalse: case RegOp::JmpIfTrue:
            if (Locals[A].GetType() != ValueType::Bool) goto bailout;
            if (V::Boolean(Locals[A]) == (Op == RegOp::JmpIfTrue)) { Ip = Base + Aux; continue; }
            break;
        case RegOp::ArrayGet: case RegOp::ArrayGetAddConst: {
            auto Fields = Unpack(Aux);
            auto* Item = V::Element(Locals[B], Locals[C], Fields.Offset);
            if (!Item) goto bailout;
            if (Op == RegOp::ArrayGetAddConst) {
                if (!V::Number(*Item)) goto bailout;
                V::Store(Locals[A], V::Numeric(*Item) + K[Fields.D]);
            } else if (!V::Copy(Locals[A], *Item)) goto bailout;
            break;
        }
        case RegOp::ArraySet: {
            auto* Dst = V::Element(Locals[A], Locals[B], Aux);
            if (!Dst || !V::Copy(*Dst, Locals[C])) goto bailout;
            break;
        }
        case RegOp::ArrayCopy: {
            auto* Dst = V::Element(Locals[A], Locals[B]);
            auto* Src = V::Element(Locals[C], Locals[Aux]);
            if (!Dst || !Src || !V::Copy(*Dst, *Src)) goto bailout;
            break;
        }
        case RegOp::ArrayCmpLt: {
            auto* Left = V::Element(Locals[B], Locals[C]);
            auto* Right = V::Element(Locals[B], Locals[Aux]);
            if (!Left || !Right || !V::Number(*Left) || !V::Number(*Right)) goto bailout;
            V::Store(Locals[A], V::Numeric(*Left) < V::Numeric(*Right));
            break;
        }
        case RegOp::ArrayCmpNeqJmp: {
            auto Fields = Unpack(Aux);
            auto* Left = V::Element(Locals[A], Locals[B]);
            auto* Right = V::Element(Locals[C], Locals[Fields.D]);
            bool Equal;
            if (!Left || !Right || !V::Equal(*Left, *Right, Equal)) goto bailout;
            if (Equal == (Fields.Offset != 0)) { Ip = Base + Fields.Target; continue; }
            break;
        }
        case RegOp::Exit: return Aux;
        }
        ++Ip;
    }
bailout:
    return Region.BailoutPc[Ip - Base];
}

} // namespace Feather
