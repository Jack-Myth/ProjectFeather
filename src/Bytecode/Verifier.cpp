// 字节码静态验证器与特化器实现：包含结构校验、抽象类型数据流分析（Fact 格）、
// 活跃寄存器位图计算、跨过程堆写副作用汇总，以及基于类型证明的指令特化与冗余消除。
#include "Verifier.h"
#include "../ForeignAbi.hpp"
#include "Instruction.h"
#include "../Value/StringMembers.h"
#include "../Value/ArrayMembers.h"
#include "../Value/BufferMembers.h"
#include "../TypeParameters.hpp"
#include <Feather/Utf8.hpp>
#include <algorithm>
#include <bit>
#include <deque>
#include <set>

namespace Feather::Bytecode
{
namespace
{
constexpr std::size_t MaxCode = 1'048'576, MaxRegisters = 65'536;

[[noreturn]] void Invalid(const char* Message)
{
    throw std::invalid_argument(Message);
}
} // namespace

// 第一阶段：校验函数原型的寄存器范围、每条指令的操作数合法性、异常处理区间嵌套及调试元数据。
static void VerifyStructure(const Module& Program, const FunctionPrototype& Function)
{
    if (Function.Code.empty() || Function.Code.size() > MaxCode / sizeof(Instruction))
        Invalid("invalid function code size");
    if (uint64_t(Function.ParameterCount) + Function.CaptureCount > Function.LocalCount ||
        Function.LocalCount > Function.MaxRegisters || Function.MaxRegisters > MaxRegisters ||
        Function.Defaults.size() != Function.ParameterCount)
        Invalid("invalid function register counts or defaults");
    for (const auto& Type : Function.ParameterTypes)
    {
        if (Type.empty())
            Invalid("missing parameter type");
        ValidateUtf8(Type);
    }
    if (Function.ReturnType.empty())
        Invalid("missing result type");
    ValidateUtf8(Function.ReturnType);
    ValidateUtf8(Function.RestType);
    if (Function.ParameterTypes.size() != Function.ParameterCount)
        Invalid("invalid parameter type count");
    for (const auto& Default : Function.Defaults)
    {
        if (!Default)
            continue;
        if (Default->GetType() == ValueType::Object)
            Invalid("default must be a primitive constant");
    }
    if (Function.DeclaredRest && *Function.DeclaredRest >= Program.Types.size())
        Invalid("invalid rest type");
    if (Function.DeclaredType &&
        (*Function.DeclaredType >= Program.Types.size() ||
         Program.Types[*Function.DeclaredType].Kind != TypeKind::FunctionSignature ||
         Program.Types[*Function.DeclaredType].Children.size() != size_t(Function.ParameterCount) + 1))
        Invalid("invalid function declaration type");
    const auto& Code = Function.Code;

    for (std::size_t Pc = 0; Pc < Code.size(); ++Pc)
    {
        const auto& I = Code[Pc];
        const auto& D = Describe(I.Code);
        if (I.Flags & ~D.Flags)
            Invalid("reserved instruction flags");
        auto Operand = [&](Role Kind, std::uint32_t Index)
        {
            auto Is = [&](Constant::Kind Type)
            {
                return Index < Program.Constants.size() && Program.Constants[Index].Type == Type;
            };
            switch (Kind)
            {
            case Role::Zero:
                if (Index)
                    Invalid("reserved operand");
                break;
            case Role::Boolean:
                if (Index > 1)
                    Invalid("invalid boolean");
                break;
            case Role::Local:
                if (Index >= Function.LocalCount)
                    Invalid("invalid local");
                break;
            case Role::Temporary:
            case Role::Window:
            case Role::PairDestination:
                if (Index < Function.LocalCount)
                    Invalid("expected temporary register");
                if (Kind == Role::PairDestination && Index + 1 >= Function.MaxRegisters)
                    Invalid("invalid method pair");
                [[fallthrough]];
            case Role::Destination:
            case Role::Register:
                if (Index >= Function.MaxRegisters)
                    Invalid("invalid register");
                break;
            case Role::Constant:
                if (Index >= Program.Constants.size())
                    Invalid("invalid constant");
                break;
            case Role::String:
                if (!Is(Constant::Kind::String))
                    Invalid("expected string constant");
                break;
            case Role::Numeric:
                if (!Is(Constant::Kind::Number) && !Is(Constant::Kind::Byte))
                    Invalid("expected numeric constant");
                break;
            case Role::Function:
                if (!Is(Constant::Kind::Function))
                    Invalid("expected function constant");
                break;
            case Role::Class:
            case Role::ConcreteClass:
            case Role::ImportedClass:
                if (Index >= Program.Classes.size() ||
                    (Kind == Role::ConcreteClass &&
                     (Program.Classes[Index].Interface || Program.Classes[Index].NativeModule)) ||
                    (Kind == Role::ImportedClass && Program.Classes[Index].ImportAlias.empty()))
                    Invalid("invalid class operand");
                break;
            case Role::Jump:
            case Role::ShortJump:
            {
                auto Delta = Kind == Role::Jump ? I.sBx : std::bit_cast<std::int16_t>(I.BC.C);
                auto Target = static_cast<std::int64_t>(Pc) + 1 + Delta;
                if (Target < 0 || Target >= static_cast<std::int64_t>(Code.size()))
                    Invalid("invalid jump target");
                break;
            }
            case Role::Enum:
                if (Index >= Program.Enums.size() || !Program.Enums[Index].ImportAlias.empty())
                    Invalid("invalid enum operand");
                break;
            case Role::Type:
                if (Index >= Program.Types.size())
                    Invalid("invalid type index");
                break;
            case Role::ImportRef:
                if (Index >= Program.ImportedFunctions.size())
                    Invalid("invalid imported function reference");
                break;
            case Role::FieldRef:
                if (Index >= Program.FieldRefs.size())
                    Invalid("invalid field reference");
                break;
            case Role::MethodRef:
                if (Index >= Program.MethodRefs.size())
                    Invalid("invalid method reference");
                break;
            case Role::Immediate:
                break;
            }
        };
        Operand(D.A, I.A);
        if (D.Layout == Form::ABC)
        {
            Operand(D.B, I.BC.B);
            Operand(D.C, I.BC.C);
        }
        else
            Operand(D.B, D.Layout == Form::ABx ? I.Bx : 0);
        if ((I.Code == Op::LoadConst || I.Code == Op::MethodRef) &&
            Program.Constants[I.Bx].Type == Constant::Kind::Function &&
            (!Program.Constants[I.Bx].Function || Program.Constants[I.Bx].Function->CaptureCount))
            Invalid("capturing function requires MakeClosure");
        if (I.Code == Op::NewTypedInstance || I.Code == Op::BindFactory)
        {
            const auto& E = Program.Types[I.Bx];
            const auto& Base = E.Kind == TypeKind::Apply ? Program.Types[E.Children[0]] : E;
            if (Base.Kind != TypeKind::DeclRef)
                Invalid("expected declaration type operand");
            auto C = std::ranges::find(Program.Classes, Base.Name, &ClassLayout::Name);
            if (C == Program.Classes.end() || C->Interface || (I.Code == Op::NewTypedInstance && C->NativeModule))
            {
                Invalid("invalid class type operand");
            }
        }
        if ((I.Code == Op::NumBin && !IsNumericBinary(static_cast<Op>(I.Flags))) ||
            (I.Code == Op::NumCmp && !IsNumericCompare(static_cast<Op>(I.Flags))))
            Invalid("invalid numeric operation");
        if (I.Code == Op::CallDirect &&
            (!Program.Constants[I.BC.B].Function || Program.Constants[I.BC.B].Function->CaptureCount))
            Invalid("invalid direct target");
        if (I.Code == Op::BindImport)
        {
            auto It = Program.Bindings.find(Program.Constants[I.Bx].Text);
            if (!Program.DeclarationInitializer || *Program.DeclarationInitializer >= Program.Constants.size() ||
                Program.Constants[*Program.DeclarationInitializer].Function.get() != &Function ||
                It == Program.Bindings.end() || It->second.Kind != BindingKind::Import)
                Invalid("invalid import binding");
        }
        if (I.Code == Op::SetGlobal)
        {
            const auto& Name = Program.Constants[I.Bx].Text;
            if (!Program.Bindings.contains(Name))
                Invalid("store to undeclared module binding");
            Program.RequireWritable(Name);
        }
        if (I.Code == Op::PublishDef)
        {
            auto It = Program.Bindings.find(Program.Constants[I.Bx].Text);
            if (!Program.DeclarationInitializer || *Program.DeclarationInitializer >= Program.Constants.size() ||
                Program.Constants[*Program.DeclarationInitializer].Function.get() != &Function)
                Invalid("def publication outside initializer");
            if (It == Program.Bindings.end() || It->second.Kind != BindingKind::Def)
                Invalid("expected def binding");
        }
        if (I.Code == Op::MakeClosure)
        {
            const auto& Target = Program.Constants[I.BC.B].Function;
            if (!Target)
                Invalid("null closure prototype");
            auto Count = Target->CaptureCount;
            if (!Count || Count > Function.MaxRegisters - I.BC.C)
                Invalid("invalid closure capture window");
        }
        if (I.Code == Op::CallScalar && (I.BC.C > NativeScalarAbi::MaxArguments || (I.BC.B >> (I.BC.C + 1)) != 1 ||
                                         I.A + 2u + I.BC.C > Function.MaxRegisters))
            Invalid("invalid native scalar signature or argument window");
        if (I.Code == Op::CallForeign)
        {
            auto Signature = Foreign::ParseSignature(Program.Constants[I.BC.B].Text);
            if (Signature.Params.size() != I.BC.C || I.A + unsigned(I.BC.C) >= Function.MaxRegisters)
                Invalid("invalid foreign call window");
        }
        if (I.Code == Op::ConcatStrings &&
            (I.BC.C < 2 || I.BC.C > MaxConcatParts || unsigned(I.BC.B) + I.BC.C > Function.MaxRegisters))
            Invalid("invalid string concatenation window");
        if (I.Code == Op::CallStringMethod || I.Code == Op::CallBufferMethod || I.Code == Op::CallArrayMethod)
        {
            if (I.BC.B + unsigned(I.Flags) >= Function.MaxRegisters)
                Invalid("invalid builtin argument window");
            auto Valid = [&](const auto& Methods)
            {
                return I.BC.C < std::size(Methods) && I.Flags >= Methods[I.BC.C].Required &&
                       I.Flags <= Methods[I.BC.C].Count;
            };
            if (I.Code == Op::CallStringMethod)
            {
                if (!Valid(StringMembers::Methods))
                    Invalid("invalid string method");
            }
            else if (I.Code == Op::CallArrayMethod)
            {
                if (!Valid(ArrayMembers::Methods))
                    Invalid("invalid array method");
            }
            else if (!Valid(BufferMembers::Methods))
                Invalid("invalid buffer method");
        }
        if (D.B == Role::Window && (I.BC.B + 1u + (I.Code == Op::CallMethod) + I.BC.C > Function.MaxRegisters ||
                                    I.A > I.BC.B || ((I.Flags & Instruction::Discard) && I.A)))
            Invalid("invalid call window");
        if ((I.Code == Op::CallGlobal || IsFixedCall(I.Code)) &&
            I.A + unsigned(I.BC.C) + (I.Code == Op::CallVirtual) > Function.MaxRegisters)
            Invalid("invalid global call window");
        if ((I.Code == Op::Call || I.Code == Op::CallGlobal || IsFixedCall(I.Code)) && (I.Flags & Instruction::Tail) &&
            ((I.Flags & Instruction::Discard) || Pc + 1 == Code.size() || Code[Pc + 1].Code != Op::Return ||
             Code[Pc + 1].A != I.A))
            Invalid("tail call must return its result");
    }
    const auto Last = Describe(Code.back().Code).Control;
    if (Last != Flow::Jump && Last != Flow::Exit)
        Invalid("fallthrough outside function");
    std::vector<HandlerRegion> Active;
    std::uint32_t PreviousStart = 0;
    std::size_t CheckedEnd = 0;
    for (const auto& H : Function.Handlers)
    {
        if (H.Start < PreviousStart || H.Start >= H.End || H.End > Code.size() || H.CatchPc >= Code.size() ||
            (H.Start <= H.CatchPc && H.CatchPc < H.End) || H.CatchLocal >= Function.LocalCount ||
            H.LiveTemporaries > Function.MaxRegisters - Function.LocalCount)
            Invalid("invalid handler region");
        while (!Active.empty() && Active.back().End <= H.Start)
            Active.pop_back();
        if (!Active.empty() &&
            (Active.back().End < H.End || (Active.back().Start == H.Start && Active.back().End == H.End)))
            Invalid("overlapping handlers");
        for (auto Pc = std::max<std::size_t>(H.Start, CheckedEnd); Pc < H.End; ++Pc)
        {
            const auto& I = Code[Pc];
            if ((I.Code == Op::Call || I.Code == Op::CallGlobal || IsFixedCall(I.Code)) &&
                (I.Flags & Instruction::Tail))
                Invalid("tail call in protected region");
        }
        CheckedEnd = std::max<std::size_t>(CheckedEnd, H.End);
        Active.push_back(H);
        PreviousStart = H.Start;
    }
    if (!Function.Locations.empty())
    {
        if (Function.Locations.size() != Code.size())
            Invalid("debug location count does not match instructions");
        for (std::size_t I = 0; I < Code.size(); ++I)
        {
            const auto& Location = Function.Locations[I];
            if (Location.Pc != I || Location.Source.Line == 0 || Location.Source.Column == 0)
                Invalid("invalid debug instruction location");
        }
    }
    if (!Function.DebugName.empty())
        ValidateUtf8(Function.DebugName);
    if (Function.LocalVariables.size() > Function.LocalCount)
        Invalid("too many debug local variables");
    std::vector<bool> SeenLocalSlots(Function.LocalCount, false);
    for (const auto& Variable : Function.LocalVariables)
    {
        if (Variable.Name.empty())
            Invalid("empty debug local variable name");
        ValidateUtf8(Variable.Name);
        if (Variable.Slot >= Function.LocalCount || SeenLocalSlots[Variable.Slot])
            Invalid("invalid or duplicate debug local variable slot");
        SeenLocalSlots[Variable.Slot] = true;
        if (Variable.StartPc > Variable.EndPc || Variable.EndPc > Code.size())
            Invalid("invalid debug local variable range");
        if (Variable.Slot < Function.CaptureCount + Function.ParameterCount &&
            (Variable.StartPc != 0 || Variable.EndPc != Code.size()))
            Invalid("debug parameter range must cover the function");
    }
}

static bool IsNullableContract(const Module& M, unsigned Id)
{
    const auto& T = M.Types.at(Id);
    if (T.Kind == TypeKind::FunctionSignature)
        return true;
    const auto& Base = T.Kind == TypeKind::Apply ? M.Types.at(T.Children.front()) : T;
    if (Base.Kind != TypeKind::DeclRef && Base.Kind != TypeKind::Primitive)
        return false;
    return Base.Name == "Array" || Base.Name == "Function" || Base.Name == "ByteBuffer" ||
           Base.Name == "object" || Base.Name == "pointer";
}

// 抽象事实偏序关系：判断 Actual 所代表的所有运行时值是否均满足 Expected 约束。
bool Implies(const Module& M, Fact A, Fact Expected)
{
    if (Expected.Tag == Kind::Dynamic || Expected.Tag == Kind::Uninit || A == Expected)
        return true;
    if (A.Tag == Kind::Number && A.Id)
    {
        if (Expected == A.TypeOnly())
            return true;
        if (Expected.Tag == Kind::Contract)
        {
            const auto& T = M.Types.at(Expected.Id);
            if (T.Kind != TypeKind::DeclRef)
                return false;
            auto E = std::ranges::find(M.Enums, T.Name, &EnumLayout::Name);
            return E != M.Enums.end() && E->ImportAlias.empty() &&
                   std::ranges::find(E->Entries, M.Constants.at(A.Id - 1).Numeric, &EnumEntry::Value) !=
                       E->Entries.end();
        }
    }
    if (Expected.Tag == Kind::Class || Expected.Tag == Kind::NonNullClass)
    {
        if (A.Tag == Kind::Null)
            return Expected.Tag == Kind::Class;
        if (A.Tag != Kind::NonNullClass && (Expected.Tag == Kind::NonNullClass || A.Tag != Kind::Class))
            return false;
        const auto& Bases = M.Classes.at(A.Id).Supertypes;
        return (Expected.Application == UINT32_MAX || Expected.Application == A.Application) &&
               (A.Id == Expected.Id || std::ranges::find(Bases, M.Classes.at(Expected.Id).Name) != Bases.end());
    }
    if (Expected.Tag == Kind::Contract || Expected.Tag == Kind::NonNullContract)
    {
        if (A.Tag == Kind::Null)
            return Expected.Tag == Kind::Contract && IsNullableContract(M, Expected.Id);
        if (A.Tag == Kind::Import)
        {
            const auto& Ref = M.ImportedFunctions.at(A.Id);
            return !Ref.Rest && Ref.Signature == Expected.Id;
        }
        if (A.Tag != Kind::NonNullContract && (Expected.Tag == Kind::NonNullContract || A.Tag != Kind::Contract))
            return false;
        if (A.Id == Expected.Id)
            return true;
        const auto& Actual = M.Types.at(A.Id);
        return Actual.Kind == TypeKind::Apply && Actual.Children.front() == Expected.Id;
    }
    return false;
}

namespace
{
Fact Named(const Module& M, std::string_view Name)
{
    if (Name == "number")
        return {Kind::Number};
    if (Name == "byte")
        return {Kind::Byte};
    if (Name == "bool")
        return {Kind::Bool};
    if (Name == "string")
        return {Kind::String};
    if (Name == "null" || Name == "void")
        return {Kind::Null};
    if (Name.empty() || Name == "dynamic" || Name == "ByteBuffer" || Name == "Error" || Name == "Function" ||
        Name == "pointer" || Name.starts_with("descriptor:") || Name.starts_with("reflection:") ||
        Name.starts_with("(") || Name.starts_with("callback("))
        return {Kind::Dynamic};
    auto C = std::ranges::find(M.Classes, Name, &ClassLayout::Name);
    if (C != M.Classes.end() && !C->NativeModule)
        return {Kind::Class, static_cast<unsigned>(C - M.Classes.begin())};
    return {Kind::Dynamic};
}
} // namespace

Fact Contract(const Module& M, TypeId Id)
{
    const auto& T = M.Types[Id];
    if (T.Kind == TypeKind::Primitive || T.Kind == TypeKind::DeclRef || T.Kind == TypeKind::Apply)
    {
        auto F = Named(M, T.Kind == TypeKind::Apply ? M.Types[T.Children[0]].Name : T.Name);
        if (F.Tag == Kind::Class && T.Kind == TypeKind::Apply)
            F.Application = Id;
        if (F.Tag != Kind::Dynamic)
            return F;
    }
    return T.Kind == TypeKind::Dynamic ? Fact{Kind::Dynamic} : Fact{Kind::Contract, Id};
}

namespace
{
Fact Read(const RegisterState& State, unsigned N)
{
    auto It = State.upper_bound(N);
    return It == State.begin() ? Fact{} : std::prev(It)->second;
}

// 游程区间采用半开区间 [First, End)，一次被消费的调用后缀最多引入两个边界点。
void Assign(RegisterState& S, unsigned First, unsigned End, Fact V)
{
    if (First == End)
        return;
    auto After = Read(S, End);
    auto Before = First ? Read(S, First - 1) : Fact{};
    S.erase(S.lower_bound(First), S.upper_bound(End));
    if (Before != V)
        S.emplace(First, V);
    if (After != V)
        S.emplace(End, After);
}

void Put(RegisterState& S, unsigned N, Fact V)
{
    Assign(S, N, N + 1, V);
}

// 在 Fact 格上求两条控制流汇聚时的最小上界（支持单继承链公共祖先与可空性合并）。
Fact Join(const Module& M, Fact A, Fact B)
{
    if (A == B)
        return A;
    if (A.Tag == Kind::Number && B.Tag == Kind::Number)
        return {Kind::Number};
    if (A.Tag == Kind::Uninit || B.Tag == Kind::Uninit)
        return {};
    auto Nominal = [](Fact F)
    {
        return F.Tag == Kind::Class || F.Tag == Kind::NonNullClass;
    };
    if (Nominal(A) && B.Tag == Kind::Null)
        return {Kind::Class, A.Id, A.Application};
    if (Nominal(B) && A.Tag == Kind::Null)
        return {Kind::Class, B.Id, B.Application};
    if (Nominal(A) && Nominal(B))
    {
        auto Tag = A.Tag == B.Tag ? A.Tag : Kind::Class;
        // The single parent chain is validated independently of interface conformance.
        auto& Right = M.Classes[B.Id];
        auto Id = A.Id;
        for (size_t Depth = 0; Depth < M.Classes.size(); ++Depth)
        {
            auto& C = M.Classes[Id];
            if (Id == B.Id || std::ranges::find(Right.Supertypes, C.Name) != Right.Supertypes.end())
                return {Tag, Id, A.Id == B.Id && A.Application == B.Application ? A.Application : UINT32_MAX};
            if (C.DirectParent.empty())
                break;
            auto Parent = std::ranges::find(M.Classes, C.DirectParent, &ClassLayout::Name);
            if (Parent == M.Classes.end())
                break;
            Id = static_cast<unsigned>(Parent - M.Classes.begin());
        }
    }
    auto ContractLike = [](Fact F)
    {
        return F.Tag == Kind::Contract || F.Tag == Kind::NonNullContract;
    };
    if (ContractLike(A) && B.Tag == Kind::Null && IsNullableContract(M, A.Id))
        return {Kind::Contract, A.Id};
    if (ContractLike(B) && A.Tag == Kind::Null && IsNullableContract(M, B.Id))
        return {Kind::Contract, B.Id};
    if (ContractLike(A) && ContractLike(B))
    {
        auto Tag = A.Tag == B.Tag ? A.Tag : Kind::Contract;
        if (A.Id == B.Id)
            return {Tag, A.Id};
        auto Base = [&](unsigned Id)
        {
            return M.Types[Id].Kind == TypeKind::Apply ? unsigned(M.Types[Id].Children.front()) : Id;
        };
        if (Base(A.Id) == Base(B.Id))
            return {Tag, Base(A.Id)};
    }
    return {Kind::Dynamic};
}

// 将 Incoming 寄存器状态并入基本块入口状态 Entry，状态发生变化时返回 true。
bool MergeState(const Module& M, RegisterState& Entry, const RegisterState& Incoming)
{
    RegisterState Merged;
    auto L = Entry.begin();
    auto R = Incoming.begin();
    Fact Left, Right, Last;
    while (L != Entry.end() || R != Incoming.end())
    {
        auto N = std::min(L == Entry.end() ? UINT_MAX : L->first, R == Incoming.end() ? UINT_MAX : R->first);
        if (L != Entry.end() && L->first == N)
            Left = (L++)->second;
        if (R != Incoming.end() && R->first == N)
            Right = (R++)->second;
        auto Value = Join(M, Left, Right);
        if (Value != Last)
            Merged.emplace_hint(Merged.end(), N, Value);
        Last = Value;
    }
    if (Merged == Entry)
        return false;
    Entry = std::move(Merged);
    return true;
}

bool MayThrow(const Instruction& I)
{
    switch (I.Code)
    {
    case Op::CallArrayMethod:
        return DescribeBuiltin(I).MayThrow;
    case Op::LoadConst:
    case Op::LoadNull:
    case Op::LoadBool:
    case Op::Jump:
    case Op::NewObject:
    case Op::MethodRef:
    case Op::NumBin:
    case Op::NumCmp:
    case Op::NumNeg:
    case Op::ByteToNum:
        return false;
    default:
        return true;
    }
}

unsigned WindowBase(const Instruction& I)
{
    return Describe(I.Code).A == Role::Window ? I.A : I.BC.B;
}

CallWindow WindowAt(const Instruction& I, unsigned Pc)
{
    auto Base = WindowBase(I);
    auto Head = (I.Code == Op::CallVirtual || I.Code == Op::Call)        ? 1u
                : (I.Code == Op::CallScalar || I.Code == Op::CallMethod) ? 2u
                                                                         : 0u;
    return {Pc, Base, Base + Head + I.BC.C};
}

// 按 64 位字分块做逆向数据流活跃性分析，为 GC 扫描、SSA 块参数和去优化恢复构建精确活跃位图；
// 若超出分析预算则保守退化为清空位图（视所有槽位均活跃）。
void FindLiveRegisters(const Module& M, const FunctionPrototype& F, VerifiedFunction& V,
                       const std::vector<bool>& Removed = {})
{
    V.EntryClearEnd = F.MaxRegisters;
    V.ClearAfterCall = true;
    V.Words = (F.MaxRegisters + 63) / 64;
    if (!V.Words || F.Code.size() * V.Words > (1u << 20))
        return;
    V.LiveRegisters.resize(F.Code.size() * V.Words);
    // Straight-line code and forward branches need just one reverse pass.
    std::vector<std::vector<unsigned>> Pred;
    for (unsigned B = 0; B < V.Blocks.size(); ++B)
    {
        auto& Block = V.Blocks[B];
        if (Block.Handler || std::ranges::any_of(Block.Successors, [B](unsigned Next) { return Next <= B; }))
        {
            Pred.resize(V.Blocks.size());
            break;
        }
    }
    for (unsigned B = 0; B < Pred.size(); ++B)
    {
        auto& Block = V.Blocks[B];
        for (auto Next : Block.Successors)
            Pred[Next].push_back(B);
        if (Block.Handler)
        {
            auto Pc = F.Handlers[*Block.Handler].CatchPc;
            auto Handler = std::ranges::lower_bound(V.Blocks, Pc, {}, &VerifiedBlock::Begin);
            Pred[Handler - V.Blocks.begin()].push_back(B);
        }
    }
    std::vector<bool> Queued(Pred.size());
    std::vector<unsigned> Work;
    bool ClearAfterCall = false;
    unsigned EntryClearEnd = F.LocalCount;
    size_t Budget = 8u << 20;
    for (unsigned W = 0; W < V.Words; ++W)
    {
        auto First = 64 * W;
        auto Prefix = [First](unsigned End) -> uint64_t
        {
            if (End <= First)
                return 0;
            return End >= First + 64 ? UINT64_MAX : (uint64_t{1} << (End - First)) - 1;
        };
        auto Slot = [&](unsigned R)
        {
            return Prefix(R + 1) ^ Prefix(R);
        };
        auto At = [&](unsigned Pc) -> uint64_t&
        {
            return V.LiveRegisters[size_t(Pc) * V.Words + W];
        };
        // OriginalArguments can read parameters implicitly, slot zero supplies
        // the type environment, and references can access their home at any PC.
        auto Pinned = Prefix(F.CaptureCount + F.ParameterCount);
        for (auto It = V.AddressTaken.lower_bound(First); It != V.AddressTaken.end() && It->first < First + 64; ++It)
            Pinned |= Slot(It->first);
        auto Remaining = V.Blocks.size();
        while (Remaining || !Work.empty())
        {
            size_t Id;
            if (Remaining)
                Id = --Remaining;
            else
            {
                Id = Work.back();
                Work.pop_back();
                Queued[Id] = false;
            }
            auto& Block = V.Blocks[Id];
            auto Old = At(Block.Begin);
            uint64_t Live = 0;
            for (auto Next : Block.Successors)
                Live |= At(V.Blocks[Next].Begin);
            // An exception exposes the pre-commit values read by the handler.
            // Landing overwrites the catch slot and clears the temporary suffix.
            auto Protected = Pinned;
            if (Block.Handler)
            {
                auto& H = F.Handlers[*Block.Handler];
                Protected |= At(H.CatchPc) & Prefix(F.LocalCount + H.LiveTemporaries) & ~Slot(H.CatchLocal);
            }
            for (auto P = Block.End; P > Block.Begin;)
            {
                if (!Budget--)
                {
                    V.LiveRegisters.clear();
                    return;
                }
                --P;
                // A check removed by type propagation no longer consumes its input.
                if (!Removed.empty() && Removed[P])
                {
                    At(P) = Live |= Protected;
                    continue;
                }
                auto& I = F.Code[P];
                auto& D = Describe(I.Code);
                unsigned A = I.A, B = I.BC.B, C = I.BC.C;
                if (D.A == Role::Window || D.B == Role::Window)
                {
                    auto Call = WindowAt(I, P);
                    if (!(I.Flags & Instruction::Discard))
                        Live &= ~Slot(A);
                    ClearAfterCall |= (Live & ~Prefix(Call.Base)) != 0;
                    Live &= Prefix(Call.Base);
                    Live |= Prefix(Call.End) ^ Prefix(Call.Base);
                }
                else
                {
                    if (D.A == Role::Destination)
                        Live &= ~Slot(A);
                    if (D.A == Role::PairDestination)
                        Live &= ~(Slot(A) | Slot(A + 1));
                    if (D.A == Role::Register)
                        Live |= Slot(A);
                    if (D.B == Role::Register)
                        Live |= Slot(B);
                    if (D.C == Role::Register)
                        Live |= Slot(C);
                    switch (I.Code)
                    {
                    case Op::SetField:
                    case Op::SetIndex:
                    case Op::MinAssign:
                    case Op::IncrementBranchLessConst:
                    case Op::IsType:
                    case Op::Cast:
                    case Op::MakeCallback:
                        Live |= Slot(A);
                        break;
                    case Op::CallForeign:
                        Live |= Prefix(A + 1 + C) ^ Prefix(A);
                        break;
                    case Op::CallArrayMethod:
                    case Op::CallStringMethod:
                    case Op::CallBufferMethod:
                        Live |= Prefix(B + 1 + I.Flags) ^ Prefix(B);
                        break;
                    case Op::ConcatStrings:
                        Live |= Prefix(B + C) ^ Prefix(B);
                        break;
                    case Op::MakeClosure:
                        Live |= Prefix(C + M.Constants[B].Function->CaptureCount) ^ Prefix(C);
                        break;
                    default:
                        break;
                    }
                }
                At(P) = Live |= Protected;
            }
            if (Old == Live || Pred.empty())
                continue;
            for (auto P : Pred[Id])
                if (P >= Remaining && !Queued[P])
                {
                    Work.push_back(P);
                    Queued[P] = true;
                }
        }
        if (auto Bits = At(0) & ~Prefix(F.LocalCount))
            EntryClearEnd = First + std::bit_width(Bits);
    }
    V.EntryClearEnd = EntryClearEnd;
    V.ClearAfterCall = ClearAfterCall;
}

// 基本块内局部复制传播器：用写入时间戳追踪寄存器定义，避免向连续操作数窗口或跨写边界误替换。
struct Copies
{
    struct Register
    {
        unsigned Written = 0, Source = 0;
    };

    std::vector<Register> Slots;
    unsigned Start = 0;

    void Forward(Instruction& I, unsigned Pc, bool PlainMove)
    {
        const auto& D = Describe(I.Code);
        if (D.A == Role::Window || D.B == Role::Window || I.Code == Op::CallForeign)
        {
            Start = Pc + 1;
            return;
        }
        auto Use = [&](uint16_t& R)
        {
            auto [At, Source] = Slots[R];
            if (At > Start && Slots[Source].Written < At)
                R = static_cast<uint16_t>(Source);
        };
        auto Define = [&](unsigned R)
        {
            Slots[R] = {Pc + 1, R};
        };
        if (I.Code == Op::CheckType || I.Code == Op::CheckNonNull || I.Code == Op::CheckStringReceiver ||
            I.Code == Op::BindFactory)
        {
            Define(I.A); // The verifier refines this register's type in place.
            return;
        }
        if (D.A == Role::Register)
            Use(I.A);
        // A successful checked access refines the receiver register in place.
        if ((I.Code == Op::LoadSlot || I.Code == Op::StoreSlot) && (I.Flags & Instruction::CheckReceiver))
            Define(I.BC.B);
        else if (D.B == Role::Register && I.Code != Op::ConcatStrings)
            Use(I.BC.B);
        if (D.C == Role::Register)
            Use(I.BC.C);
        if (D.A == Role::Destination || D.A == Role::PairDestination)
            Define(I.A);
        if (D.A == Role::PairDestination)
            Define(I.A + 1);
        if (PlainMove)
            Slots[I.A].Source = I.BC.B;
    }
};

// 函数级静态数据流分析器：切分基本块、迭代求解寄存器类型状态，并在特化模式下原地重写/标记冗余指令。
struct Analysis
{
    const Module& M;
    const FunctionPrototype& F;
    const VerificationTypes& Types;
    VerifiedFunction Result;
    std::vector<unsigned> Leaders;
    std::vector<bool> Redundant;
    std::size_t Budget = 16u << 20;

    void Charge(size_t N)
    {
        if (N > Budget)
            Invalid("bytecode dataflow limit exceeded");
        Budget -= N;
    }

    bool HasBuiltinReceiver(Fact Receiver, Op Allocation, bool RequireNonNull = true) const
    {
        if (Receiver.Tag != Kind::NonNullContract && (RequireNonNull || Receiver.Tag != Kind::Contract))
            return false;
        const auto& Type = M.Types[Receiver.Id];
        auto Base = Type.Kind == TypeKind::Apply ? Type.Children.front() : Receiver.Id;
        auto Decl = Types.BuiltinDeclarations.find(Allocation);
        return Decl != Types.BuiltinDeclarations.end() && Decl->second == Base;
    }

    // 切分基本块、构建控制流图与异常处理边，并识别取地址（LocalRef）及调用窗口。
    void Build()
    {
        if (F.ProvenResult && !ClosedResult(F))
            Invalid("result proof requires a closed declaration");
        Result.HasTypedInstructions = F.ProvenResult;
        const auto Count = static_cast<unsigned>(F.Code.size());
        std::vector<bool> Start(Count + 1);
        Start[0] = Start[Count] = true;
        for (auto& H : F.Handlers)
        {
            Start[H.Start] = Start[H.End] = Start[H.CatchPc] = true;
            if (!H.CatchLocal)
                Result.StableEnvironment = false;
            if (H.CatchLocal < F.CaptureCount + F.ParameterCount)
                Result.WritesParameters = true;
        }
        auto Target = [&](unsigned Pc)
        {
            const auto& I = F.Code[Pc];
            auto Delta = Describe(I.Code).Layout == Form::AsBx ? I.sBx : std::bit_cast<std::int16_t>(I.BC.C);
            return static_cast<unsigned>(Pc + 1 + Delta);
        };
        for (unsigned P = 0; P < Count; ++P)
        {
            const auto& I = F.Code[P];
            const auto& D = Describe(I.Code);
            // Open type IDs are relative to the frame environment, which may
            // come from the first register. Do not reuse them if it can change.
            if (D.B == Role::Type && !Types.Closed.at(I.Bx))
                Result.UsesOpenTypes = true;
            const bool Discard = (I.Flags & Instruction::Discard) &&
                                 (D.B == Role::Window || I.Code == Op::SetField || I.Code == Op::SetIndex);
            const bool WritesA = (D.A == Role::Destination && !Discard) || D.A == Role::PairDestination ||
                                 D.A == Role::Window || I.Code == Op::BindFactory || I.Code == Op::CallForeign;
            const auto Inputs = F.CaptureCount + F.ParameterCount;
            if ((WritesA && I.A < Inputs) || (I.Code == Op::LocalRef && I.BC.B < Inputs))
                Result.WritesParameters = true;
            if ((WritesA && !I.A) || (I.Code == Op::LocalRef && !I.BC.B))
                Result.StableEnvironment = false;
            if (D.Control != Flow::Next)
                Start[P + 1] = true;
            if (D.Control == Flow::Branch || D.Control == Flow::Jump)
                Start[Target(P)] = true;
            if (I.Code == Op::LocalRef)
            {
                auto K = M.Types[I.BC.C].Kind == TypeKind::Primitive ? Contract(M, I.BC.C).Tag : Kind::Dynamic;
                if (K != Kind::Number && K != Kind::Bool && K != Kind::String && K != Kind::Byte)
                    K = Kind::Dynamic;
                auto [It, New] = Result.AddressTaken.emplace(I.BC.B, K);
                if (!New && It->second != K)
                    It->second = Kind::Dynamic;
            }
            Result.HasTypedInstructions |= I.Code == Op::LoadImport ||
                                           (I.Code >= Op::NumBin && I.Code <= Op::ArrayAppend) ||
                                           I.Code >= Op::StringLength;
            if (D.A == Role::Window || D.B == Role::Window)
            {
                Result.Calls.push_back(WindowAt(I, P));
            }
        }
        for (unsigned P = 0; P <= Count; ++P)
            if (Start[P])
                Leaders.push_back(P);
        auto Block = [&](unsigned P)
        {
            return static_cast<unsigned>(std::lower_bound(Leaders.begin(), Leaders.end(), P) - Leaders.begin());
        };
        size_t H = 0;
        std::vector<unsigned> Active;
        for (unsigned B = 0; B + 1 < Leaders.size(); ++B)
        {
            auto& Out = Result.Blocks.emplace_back(VerifiedBlock{Leaders[B], Leaders[B + 1]});
            while (!Active.empty() && F.Handlers[Active.back()].End <= Out.Begin)
                Active.pop_back();
            while (H < F.Handlers.size() && F.Handlers[H].Start == Out.Begin)
                Active.push_back(static_cast<unsigned>(H++));
            if (!Active.empty())
            {
                Out.Handler = Active.back();
                for (unsigned P = Out.Begin; P < Out.End; ++P)
                    if (MayThrow(F.Code[P]))
                        Out.ThrowSites.push_back(P);
            }
            auto Pc = Out.End - 1;
            auto Flow = Describe(F.Code[Pc].Code).Control;
            if (Flow == Flow::Branch || Flow == Flow::Next)
                Out.Successors.push_back(B + 1);
            if (Flow == Flow::Branch || Flow == Flow::Jump)
                Out.Successors.push_back(Block(Target(Pc)));
        }
    }

    static constexpr unsigned RefParameter = 65536;

    std::string Referent(Fact Ref) const
    {
        if (Ref.Id >= RefParameter)
            return F.ParameterTypes.at(Ref.Id - RefParameter).substr(6);
        return M.TypeName(static_cast<TypeId>(Ref.Id));
    }

    std::optional<TypeId> ClosedResult(const FunctionPrototype& Body) const
    {
        if (!Body.DeclaredType)
            return {};
        const auto& Sig = M.Types.at(*Body.DeclaredType);
        if (Sig.Kind != TypeKind::FunctionSignature || Sig.Children.empty())
            Invalid("invalid result declaration");
        auto Id = Sig.Children.back();
        if (!Types.Closed.at(Id) || M.Types[Id].Kind == TypeKind::Dynamic)
            return {};
        return Id;
    }

    // A signature checked at entry is usable inside the callee and by a
    // caller forwarding that value. Open signatures require the actual frame.
    std::optional<TypeId> ClosedSignatureParameter(const FunctionPrototype& Body, unsigned I) const
    {
        auto Id = SignatureParameter(M, Body, I);
        if (!Id || !Types.Closed[*Id] || !IsLocalContract(M, *Id))
            return {};
        return Id;
    }

    Fact Callable(const FunctionPrototype& Body) const
    {
        if (!Body.DeclaredType || !Body.RestType.empty() || !Types.Closed.at(*Body.DeclaredType))
            return {Kind::Dynamic};
        return Contract(M, *Body.DeclaredType);
    }

    // Resolve an instance member in the receiver's environment. Only descriptors
    // present in the frozen module can be referenced by downstream IR.
    std::map<std::pair<TypeId, TypeId>, std::optional<TypeId>> BoundTypes;

    std::optional<TypeId> BindMemberType(TypeId Id, TypeId Application)
    {
        if (Types.Closed[Id])
            return Id;
        auto [It, Inserted] = BoundTypes.try_emplace({Id, Application});
        if (!Inserted)
            return It->second;
        const auto& Env = M.Types[Application];
        const auto& T = M.Types[Id];
        if (T.Kind == TypeKind::TypeParam)
        {
            if (T.Name == M.Types[Env.Children.front()].Name)
                It->second = Env.Children.at(1u + T.Parameter);
        }
        else
        {
            if (T.Kind == TypeKind::Apply && T.Children.size() == 2)
            {
                auto Arg = BindMemberType(T.Children[1], Application);
                if (!Arg)
                    return {};
                auto Found = Types.UnaryApplications.find({T.Children.front(), *Arg});
                if (Found != Types.UnaryApplications.end())
                    It->second = Found->second;
                return It->second;
            }
            Charge(T.Children.size() + M.Types.size());
            auto Bound = T;
            for (auto& Child : Bound.Children)
            {
                auto Type = BindMemberType(Child, Application);
                if (!Type)
                    return {};
                Child = *Type;
            }
            auto Found = std::ranges::find(M.Types, Bound);
            if (Found != M.Types.end())
                It->second = static_cast<TypeId>(Found - M.Types.begin());
        }
        return It->second;
    }

    bool ReturnsProven = true;

    bool ProvesStore(TypeId Id, Fact Value) const
    {
        if (!Types.Closed[Id] && !Result.StableEnvironment)
            return false;
        auto Expected = Contract(M, Id);
        return Expected.Tag != Kind::Dynamic && Implies(M, Value, Expected);
    }

    // 单条指令的抽象语义转移函数：校验操作数类型、更新寄存器 Fact，并在 Rewrite 非空时执行指令特化与冗余标记。
    void Transfer(RegisterState& S, unsigned Pc, Instruction* Rewrite)
    {
        const auto& I = F.Code[Pc];
        Op O = I.Code;
        const unsigned A = I.A, B = I.BC.B, C = I.BC.C;
        auto Require = [&](bool Ok)
        {
            if (!Ok)
                throw std::invalid_argument("unproven typed operand in " + F.DebugName + " at pc " +
                                            std::to_string(Pc));
        };
        auto L = Read(S, B), R = Read(S, C), V = Read(S, A);
        Fact Out{Kind::Dynamic};
        if ((O == Op::GetIndex || O == Op::SetIndex) && (R.Tag == Kind::Byte || R.Tag == Kind::Number) &&
            HasBuiltinReceiver(L, Op::NewArray))
        {
            O = O == Op::GetIndex ? Op::ArrayGet : Op::ArraySet;
            if (Rewrite)
            {
                Rewrite->Code = O;
                Rewrite->Flags = 0;
            }
        }
        if (Rewrite && L.Tag == Kind::Number)
        {
            if (R.Tag == Kind::Number && (IsNumericBinary(O) || IsNumericCompare(O)))
            {
                Rewrite->Code = IsNumericBinary(O) ? Op::NumBin : Op::NumCmp;
                Rewrite->Flags = static_cast<std::uint8_t>(O);
            }
            else if (O == Op::Negate)
                Rewrite->Code = Op::NumNeg;
        }
        auto Receiver = [&](Fact Value, const MemberReference& Ref)
        {
            Require(Value.Tag == Kind::NonNullClass);
            if (Ref.Application)
                Require(Value.Application == *Ref.Application && Value.Id == Ref.Owner);
            if (Value.Id != Ref.Owner)
            {
                const auto& Bases = M.Classes[Value.Id].Supertypes;
                Require(std::ranges::find(Bases, M.Classes[Ref.Owner].Name) != Bases.end());
            }
        };
        switch (O)
        {
        case Op::Return:
        case Op::ReturnNull:
        {
            auto Id = ClosedResult(F);
            auto Value = O == Op::ReturnNull ? Fact{Kind::Null} : V;
            bool Proven = Id && ProvesStore(*Id, Value);
            ReturnsProven &= Proven;
            return;
        }
        case Op::NumBin:
        case Op::NumCmp:
            Require(L.Tag == Kind::Number && R.Tag == Kind::Number);
            Out = {O == Op::NumCmp ? Kind::Bool : Kind::Number};
            break;
        case Op::IsBuiltinBuffer:
            Out = {Kind::Bool};
            break;
        case Op::CheckStringReceiver:
            if (Rewrite && V.Tag == Kind::String)
                Redundant[Pc] = true;
            Put(S, A, {Kind::String});
            return;
        case Op::ConcatStrings:
            for (unsigned J = 0; J < C; ++J)
                Require(Read(S, B + J).Tag == Kind::String);
            Out = {Kind::String};
            break;
        case Op::StringByteAt:
            Require(L.Tag == Kind::String && (R.Tag == Kind::Number || R.Tag == Kind::Byte));
            Out = {Kind::Byte};
            break;
        case Op::StringLength:
            Require(L.Tag == Kind::String);
            Out = {Kind::Number};
            break;
        case Op::ByteBufferGet:
            Out = {Kind::Byte};
            break;
        case Op::CallStringMethod:
            Require(L.Tag == Kind::String);
            Out = Named(M, StringMembers::Methods[C].Result);
            break;
        case Op::CallArrayMethod:
        {
            Require(HasBuiltinReceiver(L, Op::NewArray));
            std::string_view Type = ArrayMembers::Methods[C].Result;
            if (Type == "bool" || Type == "number")
                Out = Named(M, Type);
            break;
        }
        case Op::CallBufferMethod:
            Out = Named(M, BufferMembers::Methods[C].Result);
            break;
        case Op::NumNeg:
        case Op::ByteToNum:
            Require(L.Tag == (O == Op::NumNeg ? Kind::Number : Kind::Byte));
            Out = {Kind::Number};
            break;
        case Op::CheckNonNull:
            if (Rewrite && (V.Tag == Kind::NonNullClass || V.Tag == Kind::NonNullContract))
                Redundant[Pc] = true;
            Require(V.Tag == Kind::Class || V.Tag == Kind::NonNullClass || V.Tag == Kind::Contract ||
                    V.Tag == Kind::NonNullContract);
            Put(S, A,
                {V.Tag == Kind::Class || V.Tag == Kind::NonNullClass ? Kind::NonNullClass : Kind::NonNullContract,
                 V.Id, V.Application});
            return;
        case Op::LoadSlot:
        case Op::StoreSlot:
        {
            const auto& Ref = M.FieldRefs[C];
            if (I.Flags & Instruction::CheckReceiver)
            {
                if (Rewrite && L.Tag == Kind::NonNullClass)
                    Rewrite->Flags &= ~Instruction::CheckReceiver;
                if (L.Tag == Kind::Class)
                {
                    L.Tag = Kind::NonNullClass;
                    Put(S, B, L);
                }
            }
            Receiver(L, Ref);

            const auto& Fields = M.Classes[Ref.Owner].Fields;
            auto Field = std::ranges::find(Fields, Ref.Name, &ClassField::Name);
            if (Field == Fields.end())
                Invalid("unknown field");
            std::optional<TypeId> FieldType = Field->Contract;
            if (!Types.Closed[*FieldType])
            {
                // Layout verification preserves inherited field positions and
                // checks their projection in the derived class environment.
                auto Slot = static_cast<size_t>(Field - Fields.begin());
                FieldType = M.Classes[L.Id].Fields.at(Slot).Contract;
                if (!Types.Closed[*FieldType])
                    FieldType = L.Application == UINT32_MAX
                                    ? std::nullopt
                                    : BindMemberType(*FieldType, static_cast<TypeId>(L.Application));
            }
            // For Node<V>.next the substitution is still Node<V>. It is
            // exact within this frame even though V is unknown at compile time.
            if (FieldType && (Types.Closed[*FieldType] || Result.StableEnvironment))
                Out = Contract(M, *FieldType);
            if (O == Op::StoreSlot)
            {
                bool Proven = FieldType && ProvesStore(*FieldType, V);
                Require(!(I.Flags & Instruction::Proven) || Proven);
                if (Rewrite && Proven)
                    Rewrite->Flags |= Instruction::Proven;
                return;
            }
            break;
        }
        case Op::CallVirtual:
        case Op::CallDirect:
        {
            const FunctionPrototype* Target;
            FunctionPrototype Declaration;
            bool StableParameters = true;
            if (O == Op::CallVirtual)
            {
                const auto& Ref = M.MethodRefs[B];
                Receiver(V, Ref);
                const auto& Owner = M.Classes[Ref.Owner];
                Target = &MethodPrototype(M, Owner, Ref.Name, Declaration);
                // An override may specialize an erased type parameter. Its entry
                // contract can be stronger than the wrapper's erased signature.
                auto Decl = Owner.MemberContracts.find(Ref.Name);
                if (Decl != Owner.MemberContracts.end())
                {
                    const auto& Params = M.Types.at(Decl->second).Children;
                    Require(Target && Params.size() == Target->ParameterCount);
                    for (unsigned N = 1; N < Params.size(); ++N)
                    {
                        auto Id = Params[N - 1];
                        StableParameters &=
                            Types.Closed[Id] &&
                            (M.Types[Id].Kind == TypeKind::Dynamic ||
                             (N < Target->ParameterTypes.size() && Target->ParameterTypes[N] == M.TypeName(Id)));
                    }
                }
                else
                    StableParameters = false;
            }
            else
                Target = M.Constants[B].Function.get();
            Require(Target != nullptr);
            if (O == Op::CallDirect && Target->ProvenResult)
            {
                auto ResultType = ClosedResult(*Target);
                Require(ResultType.has_value());
                Out = Contract(M, *ResultType);
            }
            bool Proven = StableParameters && C + unsigned(O == Op::CallVirtual) == Target->ParameterCount;
            for (unsigned N = (O == Op::CallVirtual); N < C + unsigned(O == Op::CallVirtual); ++N)
            {
                std::string_view Name =
                    N < Target->ParameterTypes.size() ? Target->ParameterTypes[N] : Target->RestType;
                const auto Actual = Read(S, A + N);
                if (Name.starts_with("byref "))
                {
                    Proven = false;
                    Require(Actual.Tag == Kind::Ref);
                    auto Type = Referent(Actual);
                    auto Expected = Name.substr(6);
                    bool Applied = Type.find('<') != Type.npos && Type.substr(0, Type.find('<')) == Expected;
                    Require(Type == Expected || Applied || Expected == "dynamic");
                    continue;
                }
                auto Expected = Named(M, Name);
                if (Expected.Tag == Kind::Class)
                {
                    bool Fits = Actual.Tag == Kind::Null;
                    if (Actual.Tag == Kind::Class || Actual.Tag == Kind::NonNullClass)
                    {
                        const auto& Supers = M.Classes[Actual.Id].Supertypes;
                        Fits = Actual.Id == Expected.Id || std::ranges::find(Supers, Name) != Supers.end();
                    }
                    Require(Fits);
                }
                else if (Expected.Tag != Kind::Dynamic)
                    Require(Expected == Actual.TypeOnly());
                else if (!Name.empty() && Name != "dynamic")
                {
                    if (O == Op::CallDirect)
                    {
                        if (auto Signature = ClosedSignatureParameter(*Target, N))
                        {
                            Proven &= ProvesStore(*Signature, Actual);
                            continue;
                        }
                    }
                    // The entry contract is erased. The callee checks its applied element type.
                    bool BuiltinArray =
                        Name == "Array" && (HasBuiltinReceiver(Actual, Op::NewArray, false) || Actual.Tag == Kind::Null);
                    bool Buffer = Name == "ByteBuffer" && Actual.Tag == Kind::Contract &&
                                  M.Types[Actual.Id].Kind == TypeKind::Primitive && M.Types[Actual.Id].Name == Name;
                    Proven &= (BuiltinArray || Buffer) &&
                              std::ranges::find(M.Classes, Name, &ClassLayout::Name) == M.Classes.end() &&
                              std::ranges::find(M.Enums, Name, &EnumLayout::Name) == M.Enums.end();
                }
            }
            Require(!(I.Flags & Instruction::ArgumentsProven) || Proven);
            if (Rewrite && Proven)
                Rewrite->Flags |= Instruction::ArgumentsProven;
            [[fallthrough]];
        }
        case Op::CallScalar:
        case Op::CallGlobal:
        case Op::Call:
        case Op::CallMethod:
            // A direct import and a local holding the same function have the
            // same call window. Only a proven identity can grant entry trust.
            if (O == Op::Call)
            {
                bool Proven = false;
                if (L.Tag == Kind::Import)
                {
                    const auto& Ref = M.ImportedFunctions[L.Id];
                    const auto& Sig = M.Types[Ref.Signature].Children;
                    Proven = C + 1u == Sig.size() && !Ref.Rest;
                    for (unsigned J = 0; Proven && J < C; ++J)
                    {
                        auto Expected = Contract(M, Sig[J]);
                        Proven = M.Types[Sig[J]].Kind == TypeKind::Primitive && PlainValue(Expected.Tag) &&
                                 Read(S, B + 1 + J).TypeOnly() == Expected;
                    }
                    if (Ref.ProvenResult)
                        Out = Contract(M, Sig.back());
                }
                Require(!(I.Flags & Instruction::ArgumentsProven) || Proven);
                if (Rewrite && Proven)
                    Rewrite->Flags |= Instruction::ArgumentsProven;
            }
            Assign(S, WindowBase(I), F.MaxRegisters, {});
            if (!(I.Flags & Instruction::Discard))
                Put(S, A, Out);
            return;
        case Op::Move:
            Out = L;
            break;
        case Op::LoadNull:
            Out = {Kind::Null};
            break;
        case Op::LoadBool:
        case Op::Equal:
        case Op::NotEqual:
        case Op::Less:
        case Op::LessEqual:
        case Op::IsType:
            Out = {Kind::Bool};
            break;
        case Op::ToByte:
            Out = {Kind::Byte};
            break;
        case Op::Negate:
        case Op::Div:
        case Op::Sub:
        case Op::Mul:
        case Op::SubConst:
        case Op::MulConst:
        case Op::Mod:
        case Op::BitAnd:
        case Op::BitOr:
        case Op::BitXor:
        case Op::ShiftLeft:
        case Op::ShiftRight:
        case Op::IncrementBranchLessConst:
            Out = {Kind::Number};
            break;
        case Op::Add:
        case Op::AddConst:
            if ((L.Tag == Kind::Byte || L.Tag == Kind::Number) &&
                (O == Op::AddConst || R.Tag == Kind::Byte || R.Tag == Kind::Number))
                Out = {Kind::Number};
            else if (O == Op::Add && (L.Tag == Kind::String || R.Tag == Kind::String))
                Out = {Kind::String};
            break;
        case Op::GetGlobal:
        {
            auto Binding = M.Bindings.find(M.Constants[I.Bx].Text);
            if (Binding != M.Bindings.end() && Binding->second.Kind == BindingKind::Def)
                Out = Callable(*M.Constants[Binding->second.Target].Function);
            break;
        }
        case Op::LoadConst:
            switch (M.Constants[I.Bx].Type)
            {
            case Constant::Kind::Number:
                Out = {Kind::Number, M.Enums.empty() ? 0u : I.Bx + 1u};
                break;
            case Constant::Kind::String:
                Out = {Kind::String};
                break;
            case Constant::Kind::Byte:
                Out = {Kind::Byte};
                break;
            case Constant::Kind::Function:
                Out = Callable(*M.Constants[I.Bx].Function);
                break;
            default:
                break;
            }
            break;
        case Op::MakeClosure:
            Out = Callable(*M.Constants[B].Function);
            break;
        case Op::CheckType:
        case Op::Cast:
        {
            auto Required = Contract(M, static_cast<TypeId>(I.Bx));
            // An explicit byte widening has the same semantics as numeric promotion.
            if (Rewrite && O == Op::Cast && V.Tag == Kind::Byte && Required.Tag == Kind::Number)
            {
                Rewrite->Code = Op::ByteToNum;
                Rewrite->BC = {I.A, 0};
            }
            // Preserve the class fact produced by a checked null for a subsequent receiver check.
            if (V.Tag != Kind::Null && Required.Tag != Kind::Dynamic && Implies(M, V, Required))
            {
                if (Rewrite)
                    Redundant[Pc] = true;
            }
            else
                Put(S, A, Required);
            return;
        }
        case Op::BindFactory:
            Put(S, A, Out);
            return;
        case Op::NewObject:
            if (Types.ObjectType)
                Out = Contract(M, *Types.ObjectType);
            break;
        case Op::NewInstance:
            Out = {Kind::NonNullClass, I.Bx};
            break;
        case Op::NewTypedInstance:
            Out = Contract(M, static_cast<TypeId>(I.Bx));
            if (Out.Tag == Kind::Class)
                Out.Tag = Kind::NonNullClass;
            break;
        case Op::NewArray:
        {
            if (auto Decl = Types.BuiltinDeclarations.find(O); Decl != Types.BuiltinDeclarations.end())
            {
                auto It = Types.UnaryApplications.find({Decl->second, static_cast<TypeId>(I.Bx)});
                Out = Contract(M, It != Types.UnaryApplications.end() ? It->second : Decl->second);
                if (Out.Tag == Kind::Contract)
                    Out.Tag = Kind::NonNullContract;
            }
            break;
        }
        case Op::ArrayAppend:
        case Op::ArrayGet:
        case Op::ArraySet:
        case Op::ArrayLength:
        {
            auto Self = O == Op::ArrayAppend ? V : L;
            Require(HasBuiltinReceiver(Self, Op::NewArray));
            const auto& Type = M.Types[Self.Id];
            if (Type.Kind == TypeKind::Apply)
                Out = Contract(M, Type.Children[1]);
            if (O == Op::ArrayAppend || O == Op::ArraySet)
            {
                bool Proven =
                    Type.Kind == TypeKind::Apply && ProvesStore(Type.Children[1], O == Op::ArrayAppend ? L : V);
                Require(I.Code != O || !I.Flags || Proven);
                if (Rewrite && Proven)
                    Rewrite->Flags = Instruction::Proven;
                return;
            }
            if (O == Op::ArrayLength)
                Out = {Kind::Number};
            break;
        }
        case Op::LocalRef:
            Out = {Kind::Ref, C};
            break;
        case Op::ReadRef:
            Require(L.Tag == Kind::Ref);
            break;
        case Op::WriteRef:
        {
            Require(L.Tag == Kind::Ref);
            auto Expected = Named(M, Referent(L));
            if (Expected.Tag == Kind::Number || Expected.Tag == Kind::Byte || Expected.Tag == Kind::Bool ||
                Expected.Tag == Kind::String)
                Require(V.Tag == Expected.Tag);
            return;
        }
        case Op::LoadImport:
            Require(Types.Closed[M.ImportedFunctions[I.Bx].Signature]);
            Out = {Kind::Import, I.Bx};
            break;
        case Op::CallForeign:
            if (I.Flags)
            {
                const auto Types = Foreign::ParseSignature(M.Constants[B].Text);
                for (unsigned J = 0; J < C; ++J)
                    if (Types.Params[J].ByRef)
                        Put(S, A + 1 + J, Out);
            }
            Put(S, A, Out);
            return;
        case Op::ResolveNative:
        case Op::ResolveMethod:
            Put(S, A + 1, Out);
            Put(S, A, Out);
            return;
        default:
            break;
        }
        // Locals can be changed by reference or by the debugger. A numeric
        // type check on such a write cannot preserve a particular enum value.
        if (Describe(O).A == Role::Destination)
            Put(S, A, A < F.LocalCount ? Out.TypeOnly() : Out);
    }

    // 取地址局部变量的别名可在任意指令处修改其值；仅保留所有引用共同约束的标量类型事实，其余退化为 Dynamic。
    static void InvalidateHomes(const VerifiedFunction& Verified, RegisterState& S)
    {
        for (auto [Slot, Type] : Verified.AddressTaken)
            if (Read(S, Slot).Tag != Type)
                Put(S, Slot, {Kind::Dynamic});
    }

    // 执行工作表不动点迭代求解全函数类型状态；若提供 Rewrite，则在收敛后执行指令重写与无用 Move 消除。
    void Run(FunctionPrototype* Rewrite)
    {
        Build();
        RegisterState Params;
        Assign(Params, 0, F.MaxRegisters, {Kind::Null});
        Assign(Params, 0, F.ParameterCount + F.CaptureCount, {Kind::Dynamic});
        for (unsigned I = 0; I < F.ParameterTypes.size(); ++I)
        {
            const auto& Name = F.ParameterTypes[I];
            auto Input = Named(M, Name);
            if (Name.starts_with("byref "))
                Input = {Kind::Ref, RefParameter + I};
            else if (auto Signature = ClosedSignatureParameter(F, I))
                Input = Contract(M, *Signature);
            else if (Input.Tag == Kind::Dynamic)
            {
                // Entry argument checks use the erased declaration. An applied contract
                // becomes available after a successful CheckType in this frame.
                auto Decl = std::ranges::find_if(M.Types, [&](const auto& T)
                                                 { return T.Kind == TypeKind::DeclRef && T.Name == Name; });
                if (Decl != M.Types.end())
                    Input = {Kind::Contract, static_cast<unsigned>(Decl - M.Types.begin())};
            }
            Put(Params, I + F.CaptureCount, Input);
        }
        Result.Blocks[0].Entry = std::move(Params);
        std::deque<unsigned> Work{0};
        std::vector<bool> Queued(Result.Blocks.size());
        auto Merge = [&](unsigned B, const RegisterState& Incoming)
        {
            auto& Entry = Result.Blocks[B].Entry;
            bool Changed = !Entry;
            Charge(1 + Incoming.size() + (Entry ? Entry->size() : 0));
            if (!Entry)
                Entry = Incoming;
            else
                Changed = MergeState(M, *Entry, Incoming);
            if (Changed && !Queued[B])
            {
                Work.push_back(B);
                Queued[B] = true;
            }
        };
        while (!Work.empty())
        {
            auto B = Work.front();
            Work.pop_front();
            Queued[B] = false;
            auto& Block = Result.Blocks[B];
            auto S = *Block.Entry;
            for (auto P = Block.Begin; P < Block.End; ++P)
            {
                Charge(1 + Result.AddressTaken.size());
                const auto& I = F.Code[P];
                // An escaped local may have been changed by a host callback.
                InvalidateHomes(Result, S);
                if (Block.Handler && MayThrow(I))
                {
                    Charge(S.size());
                    auto Catch = S;
                    const auto& H = F.Handlers[*Block.Handler];
                    unsigned Live = F.LocalCount + H.LiveTemporaries;
                    if (Describe(I.Code).A == Role::Window || Describe(I.Code).B == Role::Window)
                        Live = std::min(Live, WindowBase(I));
                    Assign(Catch, Live, F.LocalCount + H.LiveTemporaries, {});
                    Assign(Catch, F.LocalCount + H.LiveTemporaries, F.MaxRegisters, {Kind::Null});
                    Put(Catch, H.CatchLocal, {Kind::Dynamic});
                    Merge(static_cast<unsigned>(std::lower_bound(Leaders.begin(), Leaders.end(), H.CatchPc) -
                                                Leaders.begin()),
                          Catch);
                }
                Transfer(S, P, nullptr);
            }
            const auto& Last = F.Code[Block.End - 1];
            if (Last.Code == Op::BranchEqual || Last.Code == Op::BranchNotEqual)
            {
                auto A = Read(S, Last.A), B = Read(S, Last.BC.B);
                if (auto Test = TestNull(Last, A.Tag, B.Tag))
                {
                    auto Value = Test->Operand ? B : A;
                    if (Value.Tag == Kind::Class || Value.Tag == Kind::Contract)
                    {
                        Merge(Block.Successors[1 - Test->Edge], S);
                        Value.Tag = Value.Tag == Kind::Class ? Kind::NonNullClass : Kind::NonNullContract;
                        Put(S, Test->Operand ? Last.BC.B : Last.A, Value);
                        Merge(Block.Successors[Test->Edge], S);
                        continue;
                    }
                }
            }
            for (auto Next : Block.Successors)
                Merge(Next, S);
        }
        if (!Rewrite)
            return;
        Redundant.resize(F.Code.size());
        Copies Copy;
        Copy.Slots.resize(F.MaxRegisters);
        std::vector<unsigned> Moves;
        for (auto& Block : Result.Blocks)
            if (Block.Entry)
            {
                auto S = *Block.Entry;
                Copy.Start = Block.Begin;
                for (auto P = Block.Begin; P < Block.End; ++P)
                {
                    InvalidateHomes(Result, S);
                    auto& I = Rewrite->Code[P];
                    // A dynamic Move checks raised errors at the original PC.
                    bool Plain = false;
                    if (I.Code == Op::Move && I.A >= F.LocalCount && !Result.AddressTaken.contains(I.BC.B))
                    {
                        auto Source = Read(S, I.BC.B);
                        Plain = PlainValue(Source.Tag) || HasBuiltinReceiver(Source, Op::NewArray, false);
                    }
                    Transfer(S, P, &I);
                    if (!Redundant[P])
                        Copy.Forward(I, P, Plain);
                    if (Plain)
                        Moves.push_back(P);
                }
            }
        // Keep nested exception ranges nonempty and distinct. A retained
        // boundary check must also keep its input live during copy elimination.
        auto KeepBoundaries = [&]
        {
            for (auto& H : F.Handlers)
                Redundant[H.Start] = Redundant[H.End - 1] = false;
        };
        KeepBoundaries();
        if (Moves.empty())
            return;
        FindLiveRegisters(M, F, Result, Redundant);
        for (auto P : Moves)
        {
            auto& I = F.Code[P];
            if (I.A == I.BC.B || !Result.Live(P + 1, I.A))
                Redundant[P] = true;
        }
        KeepBoundaries();
    }
};
} // namespace

VerificationTypes::VerificationTypes(const Module& M)
{
    for (unsigned Id = 0; Id < M.Types.size(); ++Id)
    {
        const auto& Type = M.Types[Id];
        Closed.push_back(Type.Kind != TypeKind::TypeParam &&
                         std::ranges::all_of(Type.Children, [&](TypeId Child) { return Closed.at(Child); }));
        if (Type.Kind == TypeKind::DeclRef)
        {
            if (Type.Name == "object")
                ObjectType = static_cast<TypeId>(Id);
            if (auto* Decl = FindBuiltinGeneric(Type.Name))
                BuiltinDeclarations.emplace(Decl->Allocation, static_cast<TypeId>(Id));
        }
        else if (Type.Kind == TypeKind::Apply && Type.Children.size() == 2)
        {
            UnaryApplications.emplace(std::pair{Type.Children[0], Type.Children[1]}, static_cast<TypeId>(Id));
        }
    }
}

// 返回已验证内置数组/字符串方法调用的堆写、抛异常与触发 GC 副作用摘要。
BuiltinEffects DescribeBuiltin(const Instruction& I)
{
    if (I.Code == Op::CallArrayMethod)
    {
        using A = ArrayMembers::Operation;
        constexpr HeapWrites Resize{.Elements = true, .Length = true};
        switch (ArrayMembers::Methods[I.BC.C].Action)
        {
        case A::Contains:
        case A::IndexOf:
            return {{}, false, false};
        case A::Clear:
        case A::Remove:
            return {Resize, false, false};
        case A::Pop:
        case A::RemoveAt:
            return {Resize, true, false};
        case A::Reserve:
            return {{.Elements = true}, true, false};
        case A::Slice:
        case A::Join:
            return {{}, true, true};
        case A::SetLength:
            // Implicit defaults never invoke host code. Explicit elements may
            // need a runtime contract check on a native object.
            if (I.Flags == 1)
                return {Resize, true, false};
            break;
        case A::Add:
        case A::Insert:
            break;
        }
    }
    if (I.Code == Op::CallStringMethod)
    {
        const auto& M = StringMembers::Methods[I.BC.C];
        if (M.IsQuery())
            return {{}, true, false};
        if (M.Action == StringMembers::Op::Substring)
            return {{}, true, true};
    }
    return {{.Unknown = true}, true, true};
}

// 跨过程单调不动点分析：汇总模块内每个函数经由直接调用传播的可见堆写副作用（忽略函数内新分配对象）。
void SummarizeWrites(const Module& M, std::span<const std::shared_ptr<VerifiedFunction>> Functions)
{
    // Track copies within a block. A function's own allocations cannot alias
    // any object that its caller read before entry. Other origins stay unknown.
    constexpr unsigned Fresh = UINT_MAX;

    struct CallSite
    {
        unsigned Caller;
        std::vector<std::pair<unsigned, unsigned>> Arguments;
    };

    std::vector<std::vector<CallSite>> Callers(Functions.size());
    std::vector<unsigned> Work;
    std::vector<bool> Queued(Functions.size());
    for (unsigned F = 0; F < Functions.size(); ++F)
    {
        if (!Functions[F])
            continue;
        auto& Verified = *Functions[F];
        const auto& Body = *M.Constants[F].Function;
        auto& W = Verified.Writes;
        std::map<unsigned, unsigned> Origins;
        auto Origin = [&](unsigned R) -> std::optional<unsigned>
        {
            if (!Verified.WritesParameters && R >= Body.CaptureCount && R - Body.CaptureCount < Body.ParameterCount)
                return R - Body.CaptureCount;
            if (auto It = Origins.find(R); It != Origins.end())
                return It->second;
            return {};
        };
        auto Record = [&](HeapWrites Effect, unsigned Receiver)
        {
            if (Effect == HeapWrites{})
                return;
            if (Effect.Unknown)
            {
                W.Unknown = true;
                return;
            }
            Effect.Parameter = Origin(Receiver);
            if (Effect.Parameter != Fresh)
                W.Merge(Effect);
        };
        auto Block = Verified.Blocks.begin();
        for (unsigned Pc = 0; Pc < Body.Code.size(); ++Pc)
        {
            if (Pc == Block->End)
            {
                ++Block;
                Origins.clear();
            }
            const auto& I = Body.Code[Pc];
            switch (I.Code)
            {
            case Op::Move:
            case Op::LoadConst:
            case Op::LoadBool:
            case Op::LoadNull:
            case Op::LoadImport:
            case Op::GetGlobal:
            case Op::Add:
            case Op::Sub:
            case Op::Mul:
            case Op::Div:
            case Op::Mod:
            case Op::AddConst:
            case Op::SubConst:
            case Op::MulConst:
            case Op::Negate:
            case Op::NumBin:
            case Op::NumNeg:
            case Op::NumCmp:
            case Op::ToByte:
            case Op::ByteToNum:
            case Op::BitAnd:
            case Op::BitOr:
            case Op::BitXor:
            case Op::ShiftLeft:
            case Op::ShiftRight:
            case Op::Equal:
            case Op::NotEqual:
            case Op::Less:
            case Op::LessEqual:
            case Op::MinAssign:
            case Op::Jump:
            case Op::JumpIfTrue:
            case Op::JumpIfFalse:
            case Op::IncrementBranchLessConst:
            case Op::BranchEqual:
            case Op::BranchNotEqual:
            case Op::BranchLess:
            case Op::BranchLessConst:
            case Op::Return:
            case Op::ReturnNull:
            case Op::CheckNonNull:
            case Op::LoadSlot:
            case Op::ArrayGet:
            case Op::ArrayLength:
            case Op::NewArray:
            case Op::StringLength:
            case Op::StringByteAt:
            case Op::ConcatStrings:
            case Op::CheckStringReceiver:
                break;
            case Op::CallStringMethod:
            case Op::CallArrayMethod:
                Record(DescribeBuiltin(I).Writes, I.BC.B);
                break;
            case Op::CheckType:
                if (!IsLocalContract(M, static_cast<TypeId>(I.Bx)))
                    W.Unknown = true;
                break;
            case Op::StoreSlot:
                if (!(I.Flags & Instruction::Proven))
                    W.Unknown = true;
                Record({.Fields = HeapWrites::Field(M.FieldSlot(I.BC.C))}, I.BC.B);
                break;
            case Op::ArrayAppend:
            case Op::ArraySet:
            {
                if (!(I.Flags & Instruction::Proven))
                    W.Unknown = true;
                const bool Append = I.Code == Op::ArrayAppend;
                Record({.Elements = true, .Length = Append}, Append ? I.A : I.BC.B);
                break;
            }
            case Op::CallDirect:
            {
                if (!(I.Flags & Instruction::ArgumentsProven))
                {
                    W.Unknown = true;
                    break;
                }
                auto& Site = Callers[I.BC.B].emplace_back(CallSite{F});
                // A call consumes the whole suffix. Each tracked argument is
                // recorded at most once, even for very wide call windows.
                auto First = Origins.lower_bound(I.A);
                for (auto It = First; It != Origins.end() && It->first < unsigned(I.A) + I.BC.C; ++It)
                    Site.Arguments.emplace_back(It->first - I.A, It->second);
                Origins.erase(First, Origins.end());
                break;
            }
            default:
                W.Unknown = true;
                break;
            }
            if (W.Unknown)
                break;
            if (Describe(I.Code).A == Role::Destination)
            {
                if (I.Code == Op::NewArray)
                    Origins[I.A] = Fresh;
                else if (auto Source = I.Code == Op::Move ? Origin(I.BC.B) : std::nullopt)
                    Origins[I.A] = *Source;
                else
                    Origins.erase(I.A);
            }
        }
        // An unknown write cannot carry a parameter index into another frame.
        if (W.Unknown)
            W = {.Unknown = true};
        if (W != HeapWrites{})
        {
            Work.push_back(F);
            Queued[F] = true;
        }
    }
    // Monotone union reaches a fixed point even for mutually recursive functions.
    while (!Work.empty())
    {
        auto F = Work.back();
        Work.pop_back();
        Queued[F] = false;
        for (const auto& [Caller, Arguments] : Callers[F])
        {
            auto& W = Functions[Caller]->Writes;
            if (W.Unknown)
                continue;
            auto Effect = Functions[F]->Writes;
            if (Effect.Parameter && !Effect.Unknown)
            {
                auto It =
                    std::ranges::lower_bound(Arguments, *Effect.Parameter, {}, &std::pair<unsigned, unsigned>::first);
                if (It == Arguments.end() || It->first != *Effect.Parameter)
                    Effect.Parameter.reset();
                else if (It->second == Fresh)
                    continue;
                else
                    Effect.Parameter = It->second;
            }
            if (!W.Merge(Effect) || Queued[Caller])
                continue;
            Work.push_back(Caller);
            Queued[Caller] = true;
        }
    }
}

// 验证单个函数字节码：依次执行结构校验、类型数据流分析；Prepare 为真时额外计算活跃位图与原生代码入口点。
VerifiedFunction VerifyFunction(const Module& M, const FunctionPrototype& F,
                                std::shared_ptr<const VerificationTypes> Types, bool Prepare)
{
    VerifyStructure(M, F);
    if (!Types)
        Types = std::make_shared<const VerificationTypes>(M);
    Analysis A{M, F, *Types};
    A.Run(nullptr);
    if (F.ProvenResult && !A.ReturnsProven)
        Invalid("unproven function result");
    A.Result.Types = std::move(Types);
    if (!Prepare)
        return std::move(A.Result);
    FindLiveRegisters(M, F, A.Result);
    auto& Entries = A.Result.NativeEntries;
    Entries.resize(F.Code.size());
    Entries[0] = VerifiedFunction::FrameEntry;
    for (const auto& Handler : F.Handlers)
        Entries[Handler.CatchPc] = VerifiedFunction::HandlerEntry;
    for (const auto& Block : A.Result.Blocks)
    {
        if (!Block.Entry)
            continue;
        for (auto Next : Block.Successors)
        {
            auto Pc = A.Result.Blocks[Next].Begin;
            if (Pc <= Block.Begin)
                Entries[Pc] = VerifiedFunction::LoopEntry;
        }
    }
    return std::move(A.Result);
}

// 从已验证块入口重放到目标 Pc，重建该指令执行前的寄存器抽象类型状态（用于调试器安全写入校验）。
RegisterState StateAt(const Module& M, const FunctionPrototype& F, unsigned Pc)
{
    if (Pc >= F.Code.size())
        Invalid("invalid resume PC");
    const auto& Verified = M.Verification(F);
    const auto* Block = &*std::prev(std::ranges::upper_bound(Verified.Blocks, Pc, {}, &VerifiedBlock::Begin));
    if (!Block->Entry || Pc >= Block->End)
        Invalid("debug write to unreachable frame");
    auto State = *Block->Entry;
    Analysis A{M, F, *M.Verification(F).Types};
    A.Result.StableEnvironment = M.Verification(F).StableEnvironment;
    for (auto I = Block->Begin; I < Pc; ++I)
    {
        Analysis::InvalidateHomes(Verified, State);
        A.Transfer(State, I, nullptr);
    }
    Analysis::InvalidateHomes(Verified, State);
    return State;
}

Fact RegisterAt(const Module& M, const FunctionPrototype& F, unsigned Pc, unsigned Reg)
{
    return Read(StateAt(M, F, Pc), Reg);
}

// 重放单个已收敛基本块，返回块内每条指令及末尾出边的寄存器快照序列（供 SSA 构建使用）。
std::vector<RegisterSnapshot> BlockStates(const Module& M, const FunctionPrototype& F, const VerifiedBlock& Block)
{
    Analysis A{M, F, *M.Verification(F).Types};
    A.Result.StableEnvironment = M.Verification(F).StableEnvironment;
    auto S = Block.Entry.value();
    // Mutate one sparse state. Read-only snapshots need no tree nodes.
    std::vector<RegisterSnapshot> States;
    States.reserve(Block.End - Block.Begin + 1);
    for (auto Pc = Block.Begin; Pc < Block.End; ++Pc)
    {
        Analysis::InvalidateHomes(M.Verification(F), S);
        States.emplace_back(S.begin(), S.end());
        A.Transfer(S, Pc, nullptr);
    }
    States.emplace_back(S.begin(), S.end());
    return States;
}

// 压缩移除被标记为冗余的指令，并同步重映射所有相对跳转偏移、调试位置、局部变量范围与异常处理区间。
void RemoveInstructions(FunctionPrototype& F, const std::vector<bool>& Removed)
{
    if (std::none_of(Removed.begin(), Removed.end(), [](bool Drop) { return Drop; }))
        return;
    std::vector<unsigned> Offset(F.Code.size() + 1);
    for (unsigned I = 0; I < F.Code.size(); ++I)
        Offset[I + 1] = Offset[I] + !Removed[I];
    for (unsigned Pc = 0; Pc < F.Code.size(); ++Pc)
    {
        if (Removed[Pc])
            continue;
        auto I = F.Code[Pc];
        auto Remap = [&](int Delta)
        {
            return int(Offset[Pc + 1 + Delta]) - int(Offset[Pc]) - 1;
        };
        if (I.Code >= Op::Jump && I.Code <= Op::JumpIfTrue)
            I.sBx = Remap(I.sBx);
        else if ((I.Code >= Op::BranchLess && I.Code <= Op::BranchNotEqual) || I.Code == Op::IncrementBranchLessConst)
            I.BC.C = static_cast<std::uint16_t>(Remap(std::bit_cast<std::int16_t>(I.BC.C)));
        auto NewPc = Offset[Pc];
        F.Code[NewPc] = I;
        if (!F.Locations.empty())
        {
            if (NewPc != Pc)
                F.Locations[NewPc] = std::move(F.Locations[Pc]);
            F.Locations[NewPc].Pc = NewPc;
        }
    }
    F.Code.resize(Offset.back());
    if (!F.Locations.empty())
        F.Locations.resize(Offset.back());
    for (auto& L : F.LocalVariables)
    {
        L.StartPc = Offset[L.StartPc];
        L.EndPc = Offset[L.EndPc];
    }
    for (auto& H : F.Handlers)
    {
        H.Start = Offset[H.Start];
        H.End = Offset[H.End];
        H.CatchPc = Offset[H.CatchPc];
    }
}

// 模块级字节码特化流水线：先乐观假设闭合返回值证明并迭代反驳不成立的函数（支持互递归），
// 再对每个函数执行带指令重写的类型传播并删除冗余检查与死 Move。
void Specialize(Module& M)
{
    VerificationTypes Types(M);
    // Assume closed postconditions together, then retract any disproved by a
    // reachable return. This also handles recursive groups: every terminating
    // call must eventually return through a path justified without recursion.
    std::vector<std::vector<unsigned>> Callers(M.Constants.size());
    std::deque<unsigned> Work;
    std::vector<bool> Queued(M.Constants.size());
    for (unsigned Id = 0; Id < M.Constants.size(); ++Id)
    {
        auto& Item = M.Constants[Id];
        if (Item.Type != Constant::Kind::Function)
            continue;
        auto& Body = Item.EditFunction();
        VerifyStructure(M, Body);
        Body.ProvenResult = Analysis{M, Body, Types}.ClosedResult(Body).has_value();
        for (const auto& I : Body.Code)
            if (I.Code == Op::CallDirect)
                Callers[I.BC.B].push_back(Id);
        if (Body.ProvenResult)
        {
            Work.push_back(Id);
            Queued[Id] = true;
        }
    }
    while (!Work.empty())
    {
        auto Id = Work.front();
        Work.pop_front();
        Queued[Id] = false;
        auto& Body = M.Constants[Id].EditFunction();
        Analysis A{M, Body, Types};
        A.Run(nullptr);
        if (A.ReturnsProven)
            continue;
        Body.ProvenResult = false;
        for (auto Caller : Callers[Id])
        {
            if (Queued[Caller] || !M.Constants[Caller].Function->ProvenResult)
                continue;
            Queued[Caller] = true;
            Work.push_back(Caller);
        }
    }
    for (auto& Item : M.Constants)
    {
        if (Item.Type != Constant::Kind::Function)
            continue;
        auto& Body = Item.EditFunction();
        Analysis A{M, Body, Types};
        A.Run(&Body);
        RemoveInstructions(Body, A.Redundant);
    }
}
} // namespace Feather::Bytecode
