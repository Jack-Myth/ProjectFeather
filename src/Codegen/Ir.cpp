// 实现 SSA IR 的核心基础能力：副作用与内存别名分析、支配树计算、CFG 清理与链接重建、
// 精确 GC 根图（RootMaps）计算、全量 IR 不变式校验（VerifyIr）以及文本格式化（FormatIr）。
#include "IrInternal.h"
#include "BoxedType.hpp"
#include "../ForeignAbi.hpp"
#include "../Bytecode/Instruction.h"
#include "../Value/StringMembers.h"
#include "../Value/ArrayMembers.h"
#include <algorithm>
#include <sstream>

namespace Feather::Codegen
{
using K = IrOp;

// 追踪字面量闭包（MakeClosure 或包裹它的 BindFactory）对应的 MakeClosure 节点。
ValueId LiteralDefinition(const FunctionIR& F, ValueId Id)
{
    const auto& N = F.Nodes[Id];
    if (N.Op != K::RuntimeOp)
        return NoId;
    if (N.Key == unsigned(Op::MakeClosure))
        return Id;
    if (N.Key != unsigned(Op::BindFactory) || N.Inputs.empty())
        return NoId;
    auto V = N.Inputs.front();
    return F.Nodes[V].Op == K::RuntimeOp && F.Nodes[V].Key == unsigned(Op::MakeClosure) ? V : NoId;
}

// 从内联帧的调用者快照中提取捕获型被调函数对应的闭包对象 SSA 值。
ValueId InlineClosure(const FunctionIR& F, StateId Id)
{
    auto Parent = F.States[Id].Caller;
    if (Parent == NoId || !BodyOf(F, F.States[Id].Function).CaptureCount)
        return NoId;
    auto& S = F.States[Parent];
    const auto& I = InstructionOf(F, S);
    if (I.Code == Op::Call)
        for (auto Slot : S.Slots)
            if (Slot.Register == I.BC.B && !Slot.Home)
                return Slot.Value;
    return NoId;
}

const char* IrName(K O)
{
    static constexpr const char* Names[] = {"Parameter",
                                            "Phi",
                                            "Constant",
                                            "Null",
                                            "Absent",
                                            "CatchSlot",
                                            "HomeLoad",
                                            "HomeStore",
                                            "Projection",
                                            "CheckValue",
                                            "F64Bin",
                                            "F64Cmp",
                                            "F64Neg",
                                            "I64Bin",
                                            "I64Cmp",
                                            "ByteToF64",
                                            "ToIntegerBits",
                                            "F64ToI64Checked",
                                            "I64ToF64",
                                            "Box",
                                            "Unbox",
                                            "GuardNonNull",
                                            "GuardNumber",
                                            "GuardShape",
                                            "GuardBounds",
                                            "GuardType",
                                            "GuardCallable",
                                            "LoadSlot",
                                            "StoreSlot",
                                            "LoadDynField",
                                            "StoreDynField",
                                            "LoadArrayData",
                                            "LoadArrayLen",
                                            "LoadArrayElem",
                                            "StoreArrayElem",
                                            "WriteBarrier",
                                            "CallDirect",
                                            "CallVirtual",
                                            "CallDynamic",
                                            "GuardAppendCapacity",
                                            "ArrayAppend",
                                            "NewArray",
                                            "NewInstance",
                                            "GuardAllocation",
                                            "SafepointPoll",
                                            "LoadGlobal",
                                            "RuntimeOp",
                                            "InlineEnter",
                                            "CheckReturn",
                                            "InlineLeave",
                                            "InlineArgument",
                                            "CheckStore",
                                            "EntryAt",
                                            "EntrySlot",
                                            "F64MinAssign",
                                            "CounterStart",
                                            "TryConcat",
                                            "ConcatStrings",
                                            "StringSubstring",
                                            "StringQuery",
                                            "LookupStringSlot",
                                            "LoadDictionaryValue",
                                            "StoreDictionaryValue",
                                            "GuardBuffer",
                                            "GuardString",
                                            "BufferLength",
                                            "StringLength",
                                            "LoadStringByte",
                                            "LoadBufferByte",
                                            "StoreBufferByte",
                                            "IsType",
                                            "CallForeign",
                                            "ResolveForeign",
                                            "LoadImport",
                                            "LoadExport",
                                            "ResolveScalar",
                                            "CallScalar",
                                            "GuardBool",
                                            "GuardClosure",
                                            "LoadCapture",
                                            "StringDefault"};
    return Names[static_cast<unsigned>(O)];
}

Address AddressOf(K Op)
{
    switch (Op)
    {
    case K::LoadSlot:
    case K::StoreSlot:
        return Address::ClassSlot;
    case K::LoadDynField:
    case K::StoreDynField:
        return Address::DynField;
    case K::LookupStringSlot:
    case K::LoadDictionaryValue:
    case K::StoreDictionaryValue:
        return Address::Dictionary;
    case K::LoadBufferByte:
    case K::StoreBufferByte:
        return Address::BufferBytes;
    case K::LoadArrayData:
    case K::LoadArrayLen:
    case K::GuardAppendCapacity:
    case K::ArrayAppend:
        return Address::ArrayMeta;
    case K::LoadArrayElem:
    case K::StoreArrayElem:
        return Address::ArrayElem;
    case K::HomeLoad:
    case K::HomeStore:
        return Address::FrameHome;
    case K::LoadGlobal:
    case K::RuntimeOp:
    case K::CallForeign:
    case K::CallDynamic:
    case K::CallVirtual:
    case K::CallDirect:
        return Address::Global;
    default:
        return Address::None;
    }
}

unsigned RequiredEffects(const IrNode& N, const Instruction& I)
{
    constexpr unsigned Unknown = MayThrow | MayGC | MayCall | MayResize | MayWrite;
    switch (N.Op)
    {
    case K::LoadImport:
    case K::LoadGlobal:
        return MayThrow | MayDeopt;
    case K::RuntimeOp:
        if (I.Code == Op::CallArrayMethod)
        {
            auto E = Bytecode::DescribeBuiltin(I);
            // 传入元素可能需要宿主契约校验；本地辅助函数会在触发前退出，
            // 因此为退出后恢复的调用者保留完整写入摘要。
            if (ArrayMembers::Methods[I.BC.C].ChecksElement(I.Flags))
                return MayCall | MayThrow | MayResize | MayWrite | MayDeopt;
            if (E.Writes.Unknown)
                return Unknown;
            unsigned Effects = MayCall; // 仍需跨越本地调用约定边界。
            if (E.MayThrow)
                Effects |= MayThrow;
            if (E.MayGC)
                Effects |= MayGC;
            if (E.Writes.Elements)
                Effects |= MayResize | MayWrite;
            return Effects;
        }
        if (I.Code == Op::MethodRef || I.Code == Op::NewObject)
            return MayGC;
        if (I.Code == Op::IsBuiltinBuffer)
            return MayDeopt;
        // 分支判定与数值比较虽可能读取装箱值，但绝不会调用脚本方法。
        if (Bytecode::Describe(I.Code).Control == Bytecode::Flow::Branch || Bytecode::IsNumericCompare(I.Code))
            return MayThrow | MayGC;
        return Unknown;
    case K::CallDirect:
    case K::CallVirtual:
    case K::CallForeign:
    case K::CallDynamic:
        return Unknown;
    case K::LoadDynField:
        return N.Guarded ? MayThrow : Unknown;
    case K::StoreDynField:
        return N.Guarded ? MayWrite : Unknown;
    case K::LoadSlot:
    case K::LoadArrayElem:
        return N.Fact.Tag == Bytecode::Kind::Number || N.Fact.Tag == Bytecode::Kind::Byte ||
                       N.Fact.Tag == Bytecode::Kind::Bool || N.Fact.Tag == Bytecode::Kind::String ||
                       N.Fact.Tag == Bytecode::Kind::Class || N.Fact.Tag == Bytecode::Kind::NonNullClass
                   ? 0
                   : MayThrow;
    case K::StoreDictionaryValue:
        return MayWrite | MayDeopt;
    case K::ConcatStrings:
        return MayCall | MayGC | MayThrow;
    case K::StringSubstring:
    case K::TryConcat:
        return MayDeopt | MayCall | MayGC | MayThrow;
    case K::StringQuery:
    case K::LookupStringSlot:
    case K::LoadDictionaryValue:
        return MayDeopt;
    case K::CheckStore:
        return MayDeopt | MayThrow;
    case K::StoreSlot:
    case K::StoreArrayElem:
        return MayWrite;
    case K::WriteBarrier:
    case K::HomeStore:
        return MayWrite;
    case K::GuardAppendCapacity:
        return MayGC | MayThrow | MayDeopt | MayResize;
    case K::ArrayAppend:
        return MayWrite | MayResize;
    case K::NewInstance:
    case K::NewArray:
        return MayGC | MayThrow;
    case K::GuardNonNull:
    case K::GuardBounds:
        return N.Speculative ? MayDeopt : MayThrow;
    case K::GuardType:
    case K::CheckValue:
    case K::CheckReturn:
        return MayThrow;
    case K::CallScalar:
        return MayCall | MayGC | MayThrow | MayDeopt;
    case K::ResolveScalar:
        return MayDeopt;
    case K::GuardAllocation:
    case K::GuardBool:
    case K::LoadExport:
    case K::IsType:
        return MayDeopt;
    case K::StoreBufferByte:
        return MayWrite | MayDeopt;
    case K::GuardBuffer:
    case K::GuardString:
    case K::GuardNumber:
    case K::GuardCallable:
    case K::GuardClosure:
    case K::ResolveForeign:
    case K::CounterStart:
    case K::GuardShape:
    case K::F64ToI64Checked:
        return MayDeopt;
    case K::InlineEnter:
        return MayDeopt | MayGC;
    case K::SafepointPoll:
        return MayGC;
    case K::F64Bin:
        return N.Key == static_cast<unsigned>(Op::Div) ? MayDeopt : 0;
    default:
        return 0;
    }
}

ValueId Identity(const FunctionIR& IR, ValueId V)
{
    for (;;)
    {
        auto& N = IR.Nodes[V];
        if (N.Op != K::CheckValue && N.Op != K::GuardNonNull && N.Op != K::GuardType && N.Op != K::GuardShape &&
            N.Op != K::GuardNumber)
            return V;
        V = N.Inputs[0];
    }
}

bool Invalidates(const FunctionIR& IR, const IrNode& Write, const IrNode& Read)
{
    auto Field = [](K O)
    {
        return O == K::LoadSlot || O == K::LoadDynField || O == K::StoreSlot || O == K::StoreDynField;
    };
    if (Read.Op == K::LookupStringSlot)
        return Write.Effects & (MayCall | MayResize | MayGC);
    // 独立的新分配对象彼此不别名，也不与入口已有参数别名；但两个参数之间始终可能别名。
    auto Disjoint = [&](ValueId Owner)
    {
        if (Read.Op != K::LoadSlot && Read.Op != K::LoadArrayLen && Read.Op != K::LoadArrayData &&
            Read.Op != K::LoadArrayElem)
            return false;
        auto A = Identity(IR, Owner), B = Identity(IR, Read.Inputs.front());
        if (A == B)
            return false;
        auto Fresh = [](K Op)
        {
            return Op == K::NewArray || Op == K::NewInstance;
        };
        auto X = IR.Nodes[A].Op, Y = IR.Nodes[B].Op;
        return (Fresh(X) && (Fresh(Y) || Y == K::Parameter)) || (Fresh(Y) && X == K::Parameter);
    };
    // 仅在对象仍存活且底层存储未被破坏时允许复用先前的读取。
    auto Clobbers = [&](const Bytecode::HeapWrites& W, ValueId Receiver)
    {
        if (W.Unknown)
            return true;
        if (Receiver != NoId && Disjoint(Receiver))
            return false;
        switch (Read.Op)
        {
        case K::LoadSlot:
            return (W.Fields & Bytecode::HeapWrites::Field(unsigned(Read.Key))) != 0;
        case K::LoadArrayLen:
            return W.Length;
        case K::LoadArrayData:
        case K::LoadArrayElem:
            return W.Elements;
        default:
            return true;
        }
    };
    if (Write.Op == K::StringSubstring || (Write.Op == K::RuntimeOp && Write.Key == unsigned(Op::CallArrayMethod)))
    {
        auto W = Bytecode::DescribeBuiltin(InstructionOf(IR, Write)).Writes;
        return Clobbers(W, Write.Inputs.front());
    }
    if (Write.Op == K::CallDirect)
    {
        auto& I = InstructionOf(IR, Write);
        bool Bound = Write.Guarded || (I.Code == Op::CallDirect && I.BC.B == Write.Target);
        const auto& Target = BodyOf(IR, Write.Target);
        if (Bound && Target.ParameterCount == CallArguments(IR, Write).size())
        {
            if (!ArgumentChecks(IR, Write).empty())
                return true;
            const auto& W = IR.Owner->Verification(Target).Writes;
            return Clobbers(W, W.Parameter ? CallArguments(IR, Write)[*W.Parameter] : NoId);
        }
    }
    if (Write.Effects & MayCall)
        return true;
    if ((Write.Op == K::StoreSlot || Write.Op == K::StoreArrayElem || Write.Op == K::ArrayAppend) &&
        Disjoint(Write.Inputs.front()))
        return false;
    // 类的固定字段槽与数组/缓冲区/字典的容器负载永不共享存储空间。
    if (Read.Memory == Address::ClassSlot &&
        (Write.Memory == Address::ArrayElem || Write.Memory == Address::ArrayMeta ||
         Write.Memory == Address::BufferBytes || Write.Memory == Address::Dictionary))
        return false;
    if (Read.Op == K::GuardShape)
        return (Write.Effects & (MayWrite | MayResize)) && Write.Op != K::WriteBarrier && Write.Op != K::StoreSlot &&
               !(Write.Op == K::StoreDynField && Write.Guarded);
    if (Read.Memory == Address::ArrayMeta)
        return Write.Effects & MayResize;
    if (Read.Memory == Address::ArrayElem && (Write.Effects & MayResize))
        return true;
    if (!(Write.Effects & MayWrite) || Write.Op == K::WriteBarrier || Write.Op == K::HomeStore)
        return false;
    if (Field(Write.Op) && Field(Read.Op))
        return Write.Memory != Read.Memory || Write.Key == Read.Key;
    if (Read.Memory == Address::ArrayElem)
        return Write.Op == K::StoreArrayElem;
    return Read.Memory != Address::None && !Field(Write.Op);
}

// 从 Use(Before) 沿 CFG 反向搜索至 Def(After)，确认所有路径上均不存在使 Read 失效的写入或异常着陆。
bool MemoryAvailable(const FunctionIR& IR, BlockId Def, unsigned After, BlockId Use, unsigned Before,
                     const IrNode& Read)
{
    std::vector<std::pair<BlockId, unsigned>> Work{{Use, Before}};
    std::set<BlockId> Seen;
    while (!Work.empty())
    {
        auto [B, End] = Work.back();
        Work.pop_back();
        auto& Block = IR.Blocks[B];
        for (unsigned I = B == Def ? After : 0; I < End; ++I)
            if (Invalidates(IR, IR.Nodes[Block.Code[I]], Read))
                return false;
        if (B == Def)
            continue;
        if (!Block.Code.empty() && IR.Nodes[Block.Code.front()].Op == K::CatchSlot)
            return false;
        for (auto Pred : Block.Pred)
            if (Seen.insert(Pred).second)
                Work.emplace_back(Pred, static_cast<unsigned>(IR.Blocks[Pred].Code.size()));
    }
    return true;
}

bool Ordered(const IrNode& N)
{
    return N.Effects || N.Memory != Address::None;
}

void RebuildLinks(FunctionIR& IR)
{
    for (auto& B : IR.Blocks)
        B.Pred.clear();
    for (BlockId Id = 0; Id < IR.Blocks.size(); ++Id)
    {
        auto& B = IR.Blocks[Id];
        for (auto& E : B.End.Edges)
            IR.Blocks.at(E.To).Pred.push_back(Id);
        for (auto& E : B.Exceptions)
            IR.Blocks.at(E.Landing).Pred.push_back(Id);
        ValueId Prev = NoId;
        for (auto V : B.Code)
        {
            auto& N = IR.Nodes.at(V);
            N.Previous = Ordered(N) ? Prev : NoId;
            if (Ordered(N))
                Prev = V;
        }
    }
}

void PruneBlocks(FunctionIR& IR)
{
    std::vector<BlockId> Work{0}, Map(IR.Blocks.size(), NoId);
    Map[0] = 0;
    for (size_t I = 0; I < Work.size(); ++I)
    {
        auto Visit = [&](BlockId B)
        {
            if (Map[B] == NoId)
            {
                Map[B] = 0;
                Work.push_back(B);
            }
        };
        auto& B = IR.Blocks[Work[I]];
        for (auto& E : B.End.Edges)
            Visit(E.To);
        for (auto& E : B.Exceptions)
            Visit(E.Landing);
    }
    if (Work.size() != IR.Blocks.size())
    {
        std::vector<IrBlock> Kept;
        for (BlockId B = 0; B < Map.size(); ++B)
            if (Map[B] != NoId)
            {
                Map[B] = static_cast<BlockId>(Kept.size());
                Kept.push_back(std::move(IR.Blocks[B]));
            }
        for (auto& B : Kept)
        {
            for (auto& E : B.End.Edges)
                E.To = Map[E.To];
            for (auto& E : B.Exceptions)
                E.Landing = Map[E.Landing];
        }
        IR.Blocks = std::move(Kept);
    }
    RebuildLinks(IR);
}

// 基于逆后序迭代求解直接支配者，再通过 DFS 时间戳构建支持 O(1) 查询的支配树。
DominatorTree Dominators(const FunctionIR& IR)
{
    const auto Count = IR.Blocks.size();
    std::vector<BlockId> Postorder, Rank(Count, NoId), Parent(Count, NoId);
    std::vector<std::pair<BlockId, size_t>> Stack{{0, 0}};
    Rank[0] = 0;
    while (!Stack.empty())
    {
        auto& [B, Next] = Stack.back();
        const auto& Block = IR.Blocks[B];
        if (Next == Block.End.Edges.size() + Block.Exceptions.size())
        {
            Postorder.push_back(B);
            Stack.pop_back();
            continue;
        }
        auto I = Next++;
        auto Succ =
            I < Block.End.Edges.size() ? Block.End.Edges[I].To : Block.Exceptions[I - Block.End.Edges.size()].Landing;
        if (Rank[Succ] == NoId)
        {
            Rank[Succ] = 0;
            Stack.emplace_back(Succ, 0);
        }
    }
    if (Postorder.size() != Count)
        throw std::invalid_argument("unreachable SSA block");
    std::ranges::reverse(Postorder);
    for (unsigned I = 0; I < Count; ++I)
        Rank[Postorder[I]] = I;
    Parent[0] = 0;
    bool Changed;
    do
    {
        Changed = false;
        for (auto B : Postorder)
            if (B)
            {
                BlockId Meet = NoId;
                for (auto P : IR.Blocks[B].Pred)
                    if (Parent[P] != NoId)
                    {
                        if (Meet == NoId)
                            Meet = P;
                        while (Meet != P)
                        {
                            if (Rank[Meet] > Rank[P])
                                Meet = Parent[Meet];
                            else
                                P = Parent[P];
                        }
                    }
                if (Parent[B] != Meet)
                {
                    Parent[B] = Meet;
                    Changed = true;
                }
            }
    } while (Changed);
    DominatorTree T;
    T.Enter.resize(Count);
    T.Leave.resize(Count);
    T.Depth.resize(Count);
    std::vector<std::vector<BlockId>> Children(Count);
    for (BlockId B = 1; B < Count; ++B)
        Children[Parent[B]].push_back(B);
    Stack.emplace_back(0, 0);
    unsigned Time = 1;
    while (!Stack.empty())
    {
        auto& [B, I] = Stack.back();
        if (I == Children[B].size())
        {
            T.Leave[B] = Time++;
            Stack.pop_back();
        }
        else
        {
            auto C = Children[B][I++];
            T.Enter[C] = Time++;
            T.Depth[C] = T.Depth[B] + 1;
            Stack.emplace_back(C, 0);
        }
    }
    return T;
}

bool Implies(const Module& M, const IrNode& N, Bytecode::Fact Expected)
{
    if (N.Op == K::Absent && Expected.Tag == Bytecode::Kind::Class)
        return true;
    return Bytecode::Implies(M, N.Op == K::Absent ? Bytecode::Fact{Bytecode::Kind::Null} : N.Fact, Expected);
}

namespace
{
void Require(bool Ok, const char* Message)
{
    if (!Ok)
        throw std::invalid_argument(std::string("invalid SSA: ") + Message);
}

// 校验单个 IR 节点的输出类型、输入数量与操作数表示是否符合操作码签名规范。
void Signature(const FunctionIR& IR, const IrNode& N)
{
    using R = Repr;
    auto Match = [&](R Out, std::initializer_list<R> Args)
    {
        Require(N.Type == Out && N.Inputs.size() == Args.size(), "operation signature");
        unsigned J = 0;
        for (auto T : Args)
            Require(IR.Nodes.at(N.Inputs[J++]).Type == T, "operand representation");
    };
    switch (N.Op)
    {
    case K::LoadImport:
        Match(R::Boxed, {});
        Require(N.Key < IR.Owner->ImportedFunctions.size(), "import slot");
        break;
    case K::LoadGlobal:
        Match(R::Boxed, {});
        Require(IR.Owner->Constants.at(N.Key).Type == Constant::Kind::String, "global name");
        break;
    case K::Phi:
        Require(N.Inputs.empty() && (N.Type == R::F64 || N.Type == R::I64 || N.Type == R::Bool || N.Type == R::Boxed ||
                                     N.Type == R::Ptr),
                "phi type");
        break;
    case K::EntryAt:
        Require(N.Function == IR.Function && N.Key == N.Pc, "external entry");
        Match(R::Bool, {});
        break;
    case K::EntrySlot:
        Require(N.Function == IR.Function && N.Key < BodyOf(IR, N.Function).MaxRegisters, "external register");
        [[fallthrough]];
    case K::Null:
    case K::Absent:
    case K::CatchSlot:
    case K::HomeLoad:
    case K::Parameter:
        Match(R::Boxed, {});
        break;
    case K::StringDefault:
    {
        Match(R::Boxed, {});
        const auto& D = BodyOf(IR, unsigned(N.Key >> 32)).Defaults.at(unsigned(N.Key));
        Require(D && D->GetType() == ValueType::String, "string default");
        break;
    }
    case K::Constant:
        Require(N.Inputs.empty() && N.Type != R::Void && N.Type != R::Ptr, "constant");
        if (N.Type == R::Bool)
            Require(N.Key <= 1, "boolean literal");
        if (N.Type == R::Boxed)
            Require(N.Key < IR.Owner->Constants.size(), "module constant");
        break;
    case K::F64Bin:
    case K::F64Cmp:
        Require(N.Key <= UINT8_MAX &&
                    (N.Op == K::F64Bin
                         ? ((N.Key >= unsigned(Op::Add) && N.Key <= unsigned(Op::Div)) || N.Key == unsigned(Op::Mod))
                         : Bytecode::IsNumericCompare(static_cast<Op>(N.Key))),
                "float operation");
        Match(N.Op == K::F64Bin ? R::F64 : R::Bool, {R::F64, R::F64});
        break;
    case K::I64Bin:
    case K::I64Cmp:
        Require(N.Op == K::I64Bin
                    ? N.Key == unsigned(Op::Add) || N.Key == unsigned(Op::Sub) || N.Key == unsigned(Op::Mul) ||
                          (N.Key >= unsigned(Op::BitAnd) && N.Key <= unsigned(Op::ShiftRight))
                    : Bytecode::IsNumericCompare(static_cast<Op>(N.Key)),
                "integer operation");
        Match(N.Op == K::I64Bin ? R::I64 : R::Bool, {R::I64, R::I64});
        break;
    case K::CounterStart:
        Require(N.Inputs.size() == 2 && N.Type == R::I64 &&
                    (IR.Nodes[N.Inputs[0]].Type == R::Boxed || IR.Nodes[N.Inputs[0]].Type == R::F64 ||
                     IR.Nodes[N.Inputs[0]].Type == R::I64) &&
                    IR.Nodes[N.Inputs[1]].Op == K::Constant && IR.Nodes[N.Inputs[1]].Type == R::I64 &&
                    IR.Nodes[N.Inputs[1]].Key <= N.Key && N.Key <= (UINT64_C(1) << 53),
                "exact integer range");
        break;
    case K::F64MinAssign:
        Match(R::F64, {R::F64, R::F64});
        break;
    case K::F64Neg:
        Match(R::F64, {R::F64});
        break;
    case K::ByteToF64:
    case K::I64ToF64:
        Match(R::F64, {R::I64});
        if (N.Op == K::ByteToF64)
            Require(IR.Nodes[N.Inputs[0]].Fact.Tag == Bytecode::Kind::Byte, "byte input");
        break;
    case K::ToIntegerBits:
    case K::F64ToI64Checked:
        Match(R::I64, {R::F64});
        break;
    case K::Box:
        Match(R::Boxed, {static_cast<R>(N.Key)});
        Require(N.Key == unsigned(R::F64) || N.Key == unsigned(R::I64) || N.Key == unsigned(R::Bool),
                "box representation");
        Require(N.CanonicalNaN == (N.Key == unsigned(R::F64)), "NaN materialization");
        break;
    case K::Unbox:
        Require(N.Type == R::F64 || N.Type == R::Bool || N.Type == R::I64, "unbox representation");
        Match(N.Type, {R::Boxed});
        if (IR.Nodes.at(N.Inputs[0]).Fact.Tag != (N.Type == R::F64   ? Bytecode::Kind::Number
                                                  : N.Type == R::I64 ? Bytecode::Kind::Byte
                                                                     : Bytecode::Kind::Bool))
            throw std::invalid_argument("unproven unbox at " + BodyOf(IR, N.Function).DebugName + "." +
                                        std::to_string(N.Pc) + " from " + IrName(IR.Nodes.at(N.Inputs[0]).Op));
        break;
    case K::IsType:
        Require(InstructionOf(IR, N).Code == Op::IsType && InstructionOf(IR, N).Bx == N.Key &&
                    N.Key < IR.Owner->Types.size(),
                "native type test");
        if (N.Inputs.size() == 2)
            Match(R::Bool, {R::Boxed, R::Boxed});
        else
            Match(R::Bool, {R::Boxed});
        break;
    case K::StringLength:
    case K::BufferLength:
        Match(R::I64, {R::Boxed});
        Require(N.Op == K::StringLength ? IR.Nodes[N.Inputs[0]].Fact.Tag == Bytecode::Kind::String
                                        : IR.Nodes[N.Inputs[0]].Op == K::GuardBuffer,
                "unchecked builtin receiver");
        break;
    case K::LoadStringByte:
    case K::LoadBufferByte:
        Match(R::I64, {R::Boxed, R::I64});
        Require(N.Op == K::LoadStringByte ? IR.Nodes[N.Inputs[0]].Fact.Tag == Bytecode::Kind::String
                                          : IR.Nodes[N.Inputs[0]].Op == K::GuardBuffer,
                "unchecked builtin receiver");
        break;
    case K::StoreBufferByte:
        Match(R::Void, {R::Boxed, R::I64, R::I64});
        Require(IR.Nodes[N.Inputs[0]].Op == K::GuardBuffer, "unchecked builtin receiver");
        break;
    case K::GuardClosure:
        Require(N.Target == N.Key && BodyOf(IR, N.Target).CaptureCount, "closure target");
        Match(R::Boxed, {R::Boxed});
        break;
    case K::LoadCapture:
    {
        Match(R::Boxed, {R::Boxed});
        const auto& Guard = IR.Nodes[N.Inputs.front()];
        Require(Guard.Op == K::GuardClosure && N.Key < BodyOf(IR, Guard.Target).CaptureCount,
                "unchecked closure capture");
        break;
    }
    case K::InlineArgument:
    case K::LoadExport:
    case K::GuardBool:
    case K::GuardBuffer:
    case K::GuardString:
    case K::GuardNonNull:
    case K::GuardNumber:
    case K::CheckValue:
    case K::CheckReturn:
        Match(R::Boxed, {R::Boxed});
        break;
    case K::GuardType:
        if (N.Inputs.size() == 2)
            Match(R::Boxed, {R::Boxed, R::Boxed});
        else
            Match(R::Boxed, {R::Boxed});
        break;
    case K::GuardBounds:
        Match(R::Void, {R::I64, R::I64});
        break;
    case K::GuardShape:
        Match(R::Boxed, {R::Boxed});
        break;
    case K::HomeStore:
        Match(R::Void, {R::Boxed});
        break;
    case K::LoadSlot:
        Match(StorageRepr(IR.Owner->FieldStorage(InstructionOf(IR, N).BC.C).Kind), {R::Boxed});
        break;
    case K::LoadDynField:
        Require(N.Type == R::Boxed || (N.Guarded && N.Type == R::F64), "named field load representation");
        Match(N.Type, {R::Boxed});
        break;
    case K::StoreSlot:
    {
        auto Input = IR.Nodes.at(N.Inputs.back()).Type;
        Require(Input == R::Boxed || Input == StorageRepr(IR.Owner->FieldStorage(InstructionOf(IR, N).BC.C).Kind),
                "primitive store representation");
        Match(R::Void, {R::Boxed, Input});
        break;
    }
    case K::StoreDynField:
        Match(R::Boxed, {R::Boxed, R::Boxed});
        break;
    case K::CheckStore:
    case K::WriteBarrier:
        Match(R::Void, {R::Boxed, R::Boxed});
        break;
    case K::GuardAppendCapacity:
        Match(R::I64, {R::Boxed});
        break;
    case K::ArrayAppend:
    {
        auto Input = IR.Nodes.at(N.Inputs.back()).Type;
        Require(Input == R::Boxed || Input == StorageRepr(N.Elements), "primitive store representation");
        Match(R::Void, {R::Boxed, R::I64, Input});
        break;
    }
    case K::ConcatStrings:
        Require(InstructionOf(IR, N).Code == Op::ConcatStrings && N.Type == R::Boxed &&
                    N.Inputs.size() == InstructionOf(IR, N).BC.C &&
                    std::ranges::all_of(N.Inputs, [&](auto V) { return IR.Nodes.at(V).Type == R::Boxed; }),
                "string concatenation signature");
        break;
    case K::TryConcat:
        Match(R::Boxed, {R::Boxed, R::Boxed});
        Require(std::ranges::all_of(N.Inputs, [&](auto V) { return IR.Nodes[V].Fact.Tag == Bytecode::Kind::String; }),
                "unchecked concatenation operands");
        break;
    case K::StringQuery:
    case K::StringSubstring:
    {
        const auto& I = InstructionOf(IR, N);
        Require(I.Code == Op::CallStringMethod && N.Key == I.BC.C && N.Key < std::size(StringMembers::Methods),
                "string method identity");
        const auto& M = StringMembers::Methods[N.Key];
        Require((N.Op == K::StringQuery ? M.IsQuery() : M.Action == StringMembers::Op::Substring) &&
                    M.AcceptsCount(I.Flags) && N.Inputs.size() == 1u + I.Flags && N.Type == R::Boxed &&
                    std::ranges::all_of(N.Inputs, [&](auto V) { return IR.Nodes.at(V).Type == R::Boxed; }),
                "string method signature");
        break;
    }
    case K::LookupStringSlot:
        Match(R::Ptr, {R::Boxed, R::Boxed});
        break;
    case K::LoadDictionaryValue:
        Match(R::Boxed, {R::Ptr});
        break;
    case K::StoreDictionaryValue:
        Match(R::Void, {R::Ptr, R::Boxed});
        break;
    case K::LoadArrayData:
    case K::LoadArrayLen:
        Match(N.Op == K::LoadArrayLen ? R::I64 : R::Ptr, {R::Boxed});
        break;
    case K::LoadArrayElem:
        Match(StorageRepr(N.Elements), {R::Boxed, R::Ptr, R::I64});
        break;
    case K::StoreArrayElem:
    {
        auto Input = IR.Nodes.at(N.Inputs.back()).Type;
        Require(Input == R::Boxed || Input == StorageRepr(N.Elements), "primitive store representation");
        Match(R::Void, {R::Boxed, R::Ptr, R::I64, Input});
        break;
    }
    case K::NewArray:
    case K::NewInstance:
    {
        auto OpCode = InstructionOf(IR, N).Code;
        Require(N.Op == K::NewArray ? OpCode == Op::NewArray
                                    : (OpCode == Op::NewInstance || OpCode == Op::NewTypedInstance),
                "allocation site opcode");
        if (N.Op == K::NewArray && N.Elements != StorageKind::Runtime)
            Require(IR.Owner->Types.at(N.Key).Kind == TypeKind::Dynamic && StorageRepr(N.Elements) != R::Boxed,
                    "invalid allocation storage hint");
        if (OpCode != Op::NewInstance && !IR.Owner->IsClosedType(static_cast<TypeId>(N.Key)) &&
            BodyOf(IR, N.Function).ParameterCount)
            Match(R::Boxed, {R::Boxed});
        else
            Match(R::Boxed, {});
        break;
    }
    case K::GuardAllocation:
        Require(N.Key <= MaxInlineDepth &&
                    (InstructionOf(IR, N).Code == Op::NewInstance ||
                     InstructionOf(IR, N).Code == Op::NewTypedInstance || InstructionOf(IR, N).Code == Op::NewArray),
                "scalar allocation guard");
        Match(R::Void, {});
        break;
    case K::InlineLeave:
    case K::SafepointPoll:
        Match(R::Void, {});
        break;
    case K::Projection:
        Require(N.Inputs.size() == 1 &&
                    (IR.Nodes.at(N.Inputs[0]).Op == K::RuntimeOp || IR.Nodes.at(N.Inputs[0]).Op == K::CallForeign),
                "projection");
        break;
    case K::ResolveScalar:
        Match(R::Ptr, {});
        break;
    case K::CallScalar:
    {
        const auto& I = InstructionOf(IR, N);
        const bool Bound = N.Inputs.size() == 1u + I.BC.C;
        Require(I.Code == Op::CallScalar && N.Key == I.BC.B && (Bound || N.Inputs.size() == 2u + I.BC.C),
                "native scalar signature");
        auto Scalar = [&](unsigned J)
        {
            return NativeScalarAbi::IsBool(I.BC.B, J) ? R::Bool : R::F64;
        };
        if (Bound)
        {
            const auto& Target = IR.Nodes.at(N.Inputs[0]);
            Require(N.Type == Scalar(0) && Target.Type == R::Ptr &&
                        (Target.Op == K::ResolveScalar || Target.Op == K::Phi),
                    "native scalar bound entry");
        }
        else
        {
            Require(N.Type == Scalar(0) && IR.Nodes.at(N.Inputs[0]).Type == R::Boxed &&
                        IR.Nodes.at(N.Inputs[1]).Type == R::Boxed,
                    "native scalar target");
        }
        const unsigned FirstArg = Bound ? 1u : 2u;
        for (unsigned J = 0; J < I.BC.C; ++J)
            Require(IR.Nodes.at(N.Inputs[FirstArg + J]).Type == Scalar(J + 1), "native scalar argument");
        break;
    }
    case K::ResolveForeign:
        Match(R::Ptr, {});
        break;
    case K::CallForeign:
    {
        auto Sig = Foreign::ParseSignature(IR.Owner->Constants.at(N.Key).Text);
        const auto& I = InstructionOf(IR, N);
        bool Direct = Sig.Direct(I.Flags);
        Require(N.Type == R::Boxed && N.Inputs.size() == Sig.Params.size() + Direct, "foreign call ABI");
        if (Direct)
        {
            auto& Target = IR.Nodes.at(N.Inputs.back());
            Require(Target.Type == R::Ptr && (Target.Op == K::ResolveForeign || Target.Op == K::Phi) &&
                        Target.Key == N.Key,
                    "foreign entry");
        }
        for (unsigned J = 0; J < Sig.Params.size(); ++J)
        {
            auto Type = IR.Nodes.at(N.Inputs[J]).Type;
            auto& P = Sig.Params[J];
            Require(Type == R::Boxed || (Direct && !P.ByRef && Type == R::I64 && Foreign::Integral(P.Base)),
                    "foreign argument");
        }
        break;
    }
    case K::CallDirect:
    case K::CallDynamic:
    case K::CallVirtual:
    case K::GuardCallable:
    case K::InlineEnter:
    case K::RuntimeOp:
        if (N.Op != K::RuntimeOp)
            Require(N.Type == (N.Op == K::GuardCallable || N.Op == K::InlineEnter ? R::Void : R::Boxed) ||
                        (IR.DeoptFree && N.Op == K::GuardCallable && N.Type == R::Bool),
                    "call ABI result");
        for (auto V : N.Inputs)
            Require(IR.Nodes.at(V).Type == R::Boxed, "boxed helper ABI");
        break;
    default:
        Require(false, "unknown opcode");
    }
}
} // namespace

namespace
{
using LiveSet = std::set<ValueId>;

// 通过反向数据流活跃性分析，为每个 MayGC 节点计算必须向 GC 报告的精确根集合。
std::vector<std::vector<ValueId>> RootMaps(const FunctionIR& IR)
{
    std::vector<std::vector<ValueId>> Result(IR.Nodes.size());
    std::vector<LiveSet> Entry(IR.Blocks.size());
    auto Use = [&](LiveSet& Live, ValueId V)
    {
        if (V == NoId)
            return;
        auto& N = IR.Nodes.at(V);
        if (N.Type == Repr::Ptr && N.Op != K::ResolveForeign && N.Op != K::ResolveScalar && N.Op != K::Phi)
            V = N.Inputs.at(0); // 内部存储指针需保持其所属数组/容器对象存活。
        auto& Owner = IR.Nodes[V];
        using T = Bytecode::Kind;
        if (Owner.Type == Repr::Boxed && Owner.Op != K::Absent && Owner.Fact.Tag != T::Number &&
            Owner.Fact.Tag != T::Null && Owner.Fact.Tag != T::Bool && Owner.Fact.Tag != T::Byte)
            Live.insert(V);
    };
    auto Snapshot = [&](LiveSet& Live, StateId S)
    {
        while (S != NoId)
        {
            auto& State = IR.States[S];
            for (auto& Slot : State.Slots)
                Use(Live, Slot.Value);
            for (auto V : State.Arguments)
                Use(Live, V);
            S = State.Caller;
        }
    };
    auto Scan = [&](BlockId Id, bool Save)
    {
        LiveSet Live;
        auto& Block = IR.Blocks[Id];
        for (auto& E : Block.End.Edges)
        {
            auto& Params = IR.Blocks[E.To].Params;
            for (auto V : Entry[E.To])
            {
                auto P = std::ranges::find(Params, V);
                Use(Live, P == Params.end() ? V : E.Args[P - Params.begin()]);
            }
            Snapshot(Live, E.State);
        }
        auto Exceptional = [&](ValueId V)
        {
            for (auto& E : Block.Exceptions)
                if (E.Site == V)
                {
                    Live.insert(Entry[E.Landing].begin(), Entry[E.Landing].end());
                    Snapshot(Live, E.State);
                }
        };
        Exceptional(NoId);
        Use(Live, Block.End.Input);
        Snapshot(Live, Block.End.State);
        for (auto I = Block.Code.rbegin(); I != Block.Code.rend(); ++I)
        {
            auto& N = IR.Nodes[*I];
            Snapshot(Live, N.Committed);
            Live.erase(*I);
            for (auto A : N.Inputs)
                Use(Live, A);
            Snapshot(Live, N.State);
            Exceptional(*I);
            if (Save && (N.Effects & MayGC))
            {
                auto Roots = Live;
                // 本地代码可能跨越安全点维持虚拟闭包；其捕获对象与已物化身份都必须保留为 GC 根。
                for (auto V : Live)
                    if (auto Source = IR.Nodes[V].VirtualClosure; Source != NoId)
                        for (auto Capture : IR.Nodes[LiteralDefinition(IR, Source)].Inputs)
                            Use(Roots, Capture);
                Result[*I].assign(Roots.begin(), Roots.end());
            }
        }
        return Live;
    };
    std::vector<BlockId> Work;
    std::vector<bool> Queued(IR.Blocks.size(), true);
    for (BlockId B = 0; B < IR.Blocks.size(); ++B)
        Work.push_back(B);
    while (!Work.empty())
    {
        auto B = Work.back();
        Work.pop_back();
        Queued[B] = false;
        auto Live = Scan(B, false);
        if (Live == Entry[B])
            continue;
        Entry[B] = std::move(Live);
        for (auto P : IR.Blocks[B].Pred)
            if (!Queued[P])
            {
                Work.push_back(P);
                Queued[P] = true;
            }
    }
    for (BlockId B = 0; B < IR.Blocks.size(); ++B)
        Scan(B, true);
    return Result;
}
} // namespace

void ComputeRoots(FunctionIR& IR)
{
    auto Maps = RootMaps(IR);
    for (ValueId I = 0; I < Maps.size(); ++I)
        IR.Nodes[I].Roots = std::move(Maps[I]);
}

// 全量校验 SSA IR 的结构与语义不变式：支配关系、异常切分、节点签名、守卫/屏障顺序、FrameState 与 GC 根图。
void VerifyIr(const FunctionIR& IR)
{
    Require(IR.Owner && !IR.Blocks.empty(), "missing owner or entry");
    BodyOf(IR, IR.Function);
    std::vector<std::vector<BlockId>> Pred(IR.Blocks.size());
    std::vector<BlockId> Def(IR.Nodes.size(), NoId);
    std::vector<unsigned> Pos(IR.Nodes.size());
    for (BlockId B = 0; B < IR.Blocks.size(); ++B)
    {
        const auto& Block = IR.Blocks[B];
        auto Define = [&](ValueId V, unsigned P)
        {
            Require(V < Def.size() && Def[V] == NoId, "duplicate definition");
            Def[V] = B;
            Pos[V] = P;
        };
        for (auto V : Block.Params)
        {
            Define(V, 0);
            Require(IR.Nodes[V].Op == K::Phi, "block parameter");
            Signature(IR, IR.Nodes[V]);
        }
        unsigned P = 0;
        ValueId Prev = NoId;
        for (auto V : Block.Code)
        {
            Define(V, ++P);
            const auto& N = IR.Nodes[V];
            Require(N.Op != K::Phi && N.Previous == (Ordered(N) ? Prev : NoId), "effect order");
            if (Ordered(N))
                Prev = V;
        }
        const auto& T = Block.End;
        Require(unsigned(T.Kind) <= unsigned(Exit::Deopt) &&
                    ((T.Kind == Exit::Jump || T.Kind == Exit::Deopt) == (T.Input == NoId)),
                "terminator operand");
        Require(T.Edges.size() == (T.Kind == Exit::Jump ? 1 : T.Kind == Exit::CondBranch ? 2 : 0), "terminator arity");
        for (auto& E : T.Edges)
        {
            Require(E.To < IR.Blocks.size() && E.Args.size() == IR.Blocks[E.To].Params.size(), "edge arguments");
            Require(IR.Blocks[E.To].CatchPc == NoId, "normal edge into unwinder");
            Pred[E.To].push_back(B);
        }
        for (auto& E : Block.Exceptions)
        {
            Require(E.Landing < IR.Blocks.size() && IR.Blocks[E.Landing].Params.empty(), "exception landing");
            Pred[E.Landing].push_back(B);
        }
    }
    Require(Pred[0].empty(), "entry predecessor");
    Require(std::ranges::find(Def, NoId) == Def.end(), "orphan SSA value");
    for (BlockId B = 0; B < Pred.size(); ++B)
        Require(Pred[B] == IR.Blocks[B].Pred, "predecessor mismatch");
    const auto Dom = Dominators(IR);
    // 基本块可能在最后一条定义之前就经由异常边跳至着陆块，
    // 单纯的块级支配关系不足以保证该定义在着陆块可用，需记录每对 (D, B) 的截断位置 Cut。
    std::map<std::pair<BlockId, BlockId>, unsigned> Cut;
    for (BlockId D = 0; D < IR.Blocks.size(); ++D)
        for (auto& E : IR.Blocks[D].Exceptions)
        {
            auto Limit = E.Site == NoId ? UINT32_MAX : Pos.at(E.Site);
            std::vector<BlockId> Work{E.Landing};
            std::set<BlockId> Seen;
            while (!Work.empty())
            {
                auto B = Work.back();
                Work.pop_back();
                if (B == D || !Seen.insert(B).second)
                    continue;
                auto [It, New] = Cut.emplace(std::pair{D, B}, Limit);
                if (!New)
                    It->second = std::min(It->second, Limit);
                for (auto& A : IR.Blocks[B].End.Edges)
                    Work.push_back(A.To);
                for (auto& A : IR.Blocks[B].Exceptions)
                    Work.push_back(A.Landing);
            }
        }
    for (BlockId B = 0; B < IR.Blocks.size(); ++B)
    {
        const auto& Block = IR.Blocks[B];
        auto Use = [&](ValueId V, unsigned P)
        {
            Require(V < Def.size() && Def[V] != NoId && IR.Nodes[V].Type != Repr::Void &&
                        (Def[V] == B ? Pos[V] < P : Dom.Dominates(Def[V], B)),
                    "non-dominating SSA use");
            auto It = Cut.find({Def[V], B});
            Require(It == Cut.end() || Pos[V] < It->second, "definition after exceptional edge");
        };
        auto State = [&](StateId Id, unsigned P, Phase Stage)
        {
            Require(Id < IR.States.size() && IR.States[Id].Stage == Stage, "state phase");
            unsigned Depth = 0;
            while (Id != NoId)
            {
                Require(++Depth <= IR.States.size(), "cyclic inline frames");
                auto& S = IR.States.at(Id);
                auto& F = BodyOf(IR, S.Function);
                if (S.Stage == Phase::Unwind)
                    Require(S.CatchPc < F.Code.size() && S.CatchRegister < F.LocalCount, "catch state");
                if (S.ReturnDest != NoId)
                    Require(S.ReturnDest < F.MaxRegisters, "return destination");
                Require(S.Pc < F.Code.size() || (S.Stage == Phase::AfterCommit && S.Pc == F.Code.size()), "resume PC");
                unsigned Last = NoId;
                for (auto& Slot : S.Slots)
                {
                    Require(Slot.Register < F.MaxRegisters && (Last == NoId || Slot.Register > Last), "frame slot");
                    Last = Slot.Register;
                    if (!Slot.Home)
                    {
                        Use(Slot.Value, P);
                        Require(IR.Nodes[Slot.Value].Type != Repr::Ptr, "interior pointer in frame");
                        if (Slot.Present != NoId)
                        {
                            Use(Slot.Present, P);
                            Require(IR.Nodes[Slot.Present].Type == Repr::Bool && IR.Nodes[Slot.Value].Type == Repr::F64,
                                    "optional numeric recovery");
                        }
                    }
                    else
                        Require(Slot.Value == NoId && Slot.Present == NoId &&
                                    IR.Owner->Verification(F).AddressTaken.contains(Last),
                                "byref home");
                }
                for (auto R : S.Byrefs)
                    Require(std::ranges::find(S.Slots, R, &FrameSlot::Register) != S.Slots.end(), "missing byref");
                const auto& Verified = IR.Owner->Verification(F);
                auto Slot = S.Slots.begin();
                for (unsigned R = 0; R < F.LocalCount && S.Pc < F.Code.size(); ++R)
                {
                    if (S.Stage == Phase::Unwind && R == S.CatchRegister)
                        continue;
                    if (Slot != S.Slots.end() && Slot->Register == R)
                        ++Slot;
                    else
                        Require(!Verified.Live(S.Pc, R), "missing live local in snapshot");
                }
                for (auto V : S.Arguments)
                {
                    Use(V, P);
                    Require(IR.Nodes[V].Type != Repr::Ptr && IR.Nodes[V].Type != Repr::Void, "original argument");
                }
                if (S.Caller == NoId)
                    Require(S.Function == IR.Function, "inline chain root");
                else
                {
                    auto& Parent = IR.States.at(S.Caller);
                    auto& Call = InstructionOf(IR, Parent);
                    Require(Parent.Stage == Phase::BeforeOp && Parent.ReturnDest == Call.A &&
                                Parent.Discard == bool(Call.Flags & Instruction::Discard) &&
                                (Bytecode::Describe(Call.Code).A == Bytecode::Role::Window ||
                                 Bytecode::Describe(Call.Code).B == Bytecode::Role::Window),
                            "inline continuation");
                    Require(S.Arguments.size() == F.ParameterCount, "inline argument count");
                }
                Id = S.Caller;
            }
        };
        unsigned P = 0;
        auto CheckHandler = [&](bool CanThrow, ValueId Site, StateId S)
        {
            if (!CanThrow)
                return;
            auto& Frame = IR.States.at(S);
            auto& H = BodyOf(IR, Frame.Function).Handlers;
            bool Protected = std::ranges::any_of(H, [&](auto& R) { return R.Start <= Frame.Pc && Frame.Pc < R.End; });
            Require(std::ranges::count(Block.Exceptions, Site, &ExceptionEdge::Site) == unsigned(Protected),
                    "exception edge coverage");
        };
        for (auto V : Block.Code)
        {
            ++P;
            auto& N = IR.Nodes[V];
            auto& I = InstructionOf(IR, N);
            const auto Expected = RequiredEffects(N, I);
            const bool EffectsOk =
                N.Effects == Expected || (IR.DeoptFree && (Expected & MayDeopt) && N.Effects == (Expected | MayThrow));
            Require(EffectsOk && N.Memory == AddressOf(N.Op), "effect signature");
            for (auto A : N.Inputs)
                Use(A, P);
            for (auto A : N.Roots)
                Use(A, P);
            Signature(IR, N);
            if (N.Type == Repr::F64)
                Require(N.Fact.Tag == Bytecode::Kind::Number, "floating point type fact");
            if (N.Op == K::GuardType)
                Require(N.Key == I.Bx && (I.Code == Op::CheckType || I.Code == Op::Cast) &&
                            N.Key < IR.Owner->Types.size() &&
                            N.Inputs.size() == 1u + (!IR.Owner->IsClosedType(static_cast<TypeId>(N.Key)) &&
                                                     BodyOf(IR, N.Function).ParameterCount != 0),
                        "type guard");
            if (N.Guarded && (N.Op == K::LoadDynField || N.Op == K::StoreDynField || N.Op == K::CheckStore))
            {
                auto A = N.Inputs.front();
                Require(IR.Nodes[A].Op == K::GuardShape && IR.Nodes[A].Key == N.Binding &&
                            MemoryAvailable(IR, Def[A], Pos[A], B, P - 1, IR.Nodes[A]),
                        "missing or invalidated shape guard");
            }
            if (I.Code == Op::CallVirtual && (N.Op == K::GuardCallable || N.Op == K::CallVirtual))
                Require(!N.Inputs.empty() && IR.Nodes[N.Inputs.front()].Fact.Tag == Bytecode::Kind::NonNullClass,
                        "unproven virtual receiver");
            if (N.Guarded && (N.Op == K::CallDirect || N.Op == K::InlineEnter))
            {
                Require(N.Previous != NoId && IR.Nodes[N.Previous].Op == K::GuardCallable &&
                            IR.Nodes[N.Previous].Key == N.Binding && IR.Nodes[N.Previous].Target == N.Target &&
                            IR.Nodes[N.Previous].Inputs == N.Inputs,
                        "missing callable guard");
            }
            Require(!N.Speculative || N.Op == K::GuardNonNull || N.Op == K::GuardBounds || N.Op == K::ResolveForeign ||
                        N.Op == K::ResolveScalar,
                    "speculative opcode");
            if (N.Op == K::CallDirect || N.Op == K::GuardCallable || N.Op == K::InlineEnter)
                BodyOf(IR, N.Target);
            if (N.Op == K::CallDirect || N.Op == K::CallDynamic || N.Op == K::CallVirtual)
                Require(N.Committed != NoId, "missing call continuation");
            if (N.Op == K::CallForeign)
                Require(I.Code == Op::CallForeign && I.BC.B == N.Key &&
                            N.Inputs.size() ==
                                I.BC.C + unsigned(!N.Inputs.empty() && IR.Nodes[N.Inputs.back()].Type == Repr::Ptr),
                        "foreign signature or argument window mismatch");
            if (N.Op == K::LoadSlot || N.Op == K::StoreSlot)
            {
                Require(I.Code == (N.Op == K::LoadSlot ? Op::LoadSlot : Op::StoreSlot) &&
                            N.Key == IR.Owner->FieldSlot(I.BC.C),
                        "unbound slot");
                auto Receiver = IR.Nodes[N.Inputs[0]].Fact;
                Require(Receiver.Tag == Bytecode::Kind::NonNullClass, "unproven slot receiver");
                const auto& Ref = IR.Owner->FieldRefs[I.BC.C];
                const auto& Class = IR.Owner->Classes.at(Receiver.Id);
                Require(Receiver.Id == Ref.Owner ||
                            std::ranges::find(Class.Supertypes, IR.Owner->Classes[Ref.Owner].Name) !=
                                Class.Supertypes.end(),
                        "wrong slot layout");
            }
            const bool BoundScalar = N.Op == K::CallScalar && !(N.Effects & MayDeopt);
            if (N.State != NoId || ((N.Effects & (MayDeopt | MayThrow | MayGC | MayCall)) && !BoundScalar))
            {
                State(N.State, P, Phase::BeforeOp);
                Require(IR.States[N.State].Pc == N.Pc && IR.States[N.State].Function == N.Function,
                        "node source state");
            }
            if (N.Committed != NoId)
            {
                State(N.Committed, P + 1, Phase::AfterCommit);
                Require(IR.States[N.Committed].Function == N.Function && IR.States[N.Committed].Pc == N.Pc + 1,
                        "commit PC");
            }
            CheckHandler(N.Effects & MayThrow, V, N.State);
            bool PreBarrier = I.Code == Op::ArrayAppend || I.Code == Op::ArraySet || I.Code == Op::SetIndex ||
                              (I.Code == Op::StoreSlot && !(I.Flags & Instruction::Proven));
            const bool DictionaryBarrier =
                N.Op == K::WriteBarrier && N.Previous != NoId && IR.Nodes[N.Previous].Op == K::StoreDictionaryValue;
            if (N.Op == K::LoadDictionaryValue || N.Op == K::StoreDictionaryValue)
            {
                const auto Slot = N.Inputs[0];
                const auto& Lookup = IR.Nodes[Slot];
                Require(Lookup.Op == K::LookupStringSlot && Def[Slot] == B &&
                            MemoryAvailable(IR, B, Pos[Slot], B, P - 1, Lookup),
                        "invalidated dictionary slot");
                if (N.Op == K::StoreDictionaryValue)
                {
                    const auto Barrier = P < Block.Code.size() ? Block.Code[P] : NoId;
                    Require(Barrier != NoId && IR.Nodes[Barrier].Op == K::WriteBarrier &&
                                Identity(IR, IR.Nodes[Barrier].Inputs.at(0)) == Identity(IR, Lookup.Inputs[0]) &&
                                IR.Nodes[Barrier].Inputs.at(1) == N.Inputs[1],
                            "dictionary store barrier");
                }
            }
            if (N.Op == K::WriteBarrier && PreBarrier && !DictionaryBarrier)
            {
                auto Check = N.Previous;
                if (I.Code == Op::ArrayAppend)
                {
                    Require(Check != NoId && IR.Nodes[Check].Op == K::GuardAppendCapacity &&
                                IR.Nodes[Check].Inputs.front() == N.Inputs.front(),
                            "missing append capacity");
                    Check = IR.Nodes[Check].Previous;
                }
                bool ProvenArray =
                    (I.Code == Op::ArrayAppend || I.Code == Op::ArraySet) && (I.Flags & Instruction::Proven);
                if (!ProvenArray)
                    Require(Check != NoId && IR.Nodes[Check].Op == K::CheckStore && IR.Nodes[Check].Inputs == N.Inputs,
                            "unchecked pre-barrier");
            }
            if ((N.Op == K::ArrayAppend || N.Op == K::StoreArrayElem || N.Op == K::LoadArrayElem) &&
                N.Elements != StorageKind::Runtime)
            {
                const auto& Self = IR.Nodes[Identity(IR, N.Inputs.front())];
                auto Expected = Self.Op == K::NewArray && Self.Elements != StorageKind::Runtime
                                    ? Self.Elements
                                    : ArrayStorageFor(*IR.Owner, Self.Fact);
                if (Expected != N.Elements)
                {
                    // 内联与 Phi 转发可能擦除 SSA 上的契约，但原始字节码位置验证过的接收者布局仍然精确。
                    auto R = N.Op == K::ArrayAppend ? I.A : I.BC.B;
                    Expected =
                        ArrayStorageFor(*IR.Owner, Bytecode::RegisterAt(*IR.Owner, BodyOf(IR, N.Function), N.Pc, R));
                }
                Require(Expected == N.Elements, "unproven array storage");
            }
            if (((N.Op == K::ArrayAppend || N.Op == K::StoreArrayElem) && StorageRepr(N.Elements) == Repr::Boxed) ||
                (N.Op == K::StoreSlot && StorageRepr(IR.Owner->FieldStorage(I.BC.C).Kind) == Repr::Boxed) ||
                (N.Op == K::StoreDynField && N.Guarded))
            {
                auto Barrier = PreBarrier ? N.Previous : P < Block.Code.size() ? Block.Code[P] : NoId;
                Require(Barrier != NoId && IR.Nodes[Barrier].Op == K::WriteBarrier &&
                            IR.Nodes[Barrier].Inputs == std::vector<ValueId>{N.Inputs.front(), N.Inputs.back()},
                        "store barrier order");
            }
            if (N.Op == K::ArrayAppend)
            {
                auto Guard = N.Inputs[1];
                const auto& Check = IR.Nodes[Guard];
                Require(Check.Op == K::GuardAppendCapacity && Check.Inputs.front() == N.Inputs.front() &&
                            Def[Guard] == B && MemoryAvailable(IR, B, Pos[Guard], B, P - 1, Check),
                        "invalidated append capacity");
            }
            if (N.Op == K::LoadArrayElem || N.Op == K::StoreArrayElem)
            {
                auto Data = N.Inputs[1];
                const auto& Load = IR.Nodes[Data];
                Require(Load.Op == K::LoadArrayData && Load.Inputs.front() == N.Inputs.front(), "array backing owner");
                Require(MemoryAvailable(IR, Def[Data], Pos[Data], B, P - 1, Load), "invalidated array backing");
            }
        }
        ++P;
        auto& T = Block.End;
        if (T.Input != NoId)
            Use(T.Input, P);
        if (T.Kind == Exit::CondBranch)
            Require(IR.Nodes.at(T.Input).Type == Repr::Bool, "branch condition");
        if (T.Kind == Exit::Return || T.Kind == Exit::Throw)
            Require(IR.Nodes.at(T.Input).Type == Repr::Boxed, "exit representation");
        if (T.Kind == Exit::Return || T.Kind == Exit::Throw || T.Kind == Exit::Deopt)
            State(T.State, P, Phase::BeforeOp);
        CheckHandler(T.Kind == Exit::Return || T.Kind == Exit::Throw, NoId, T.State);
        for (auto& E : T.Edges)
            if (E.State != NoId)
                State(E.State, P, Phase::AfterCommit);
        for (auto& E : T.Edges)
            for (unsigned J = 0; J < E.Args.size(); ++J)
            {
                Use(E.Args[J], P);
                auto& Phi = IR.Nodes[IR.Blocks[E.To].Params[J]];
                Require(IR.Nodes[E.Args[J]].Type == Phi.Type, "phi representation");
                if (Phi.Type == Repr::Ptr)
                {
                    const auto& A = IR.Nodes[E.Args[J]];
                    Require((A.Op == K::ResolveForeign || A.Op == K::ResolveScalar || A.Op == K::Phi) &&
                                A.Key == Phi.Key,
                            "foreign entry phi");
                }
                const auto& Input = IR.Nodes[E.Args[J]];
                if (Implies(*IR.Owner, Input, Phi.Fact))
                    continue;
                // 仅允许在被测值与 null 不等的分支边上收紧类或契约非空事实，并校验实际 SSA 操作数。
                auto Nullable = Phi.Fact;
                Nullable.Tag = Phi.Fact.Tag == Bytecode::Kind::NonNullClass ? Bytecode::Kind::Class
                                                                            : Bytecode::Kind::Contract;
                Require(T.Kind == Exit::CondBranch &&
                            (Phi.Fact.Tag == Bytecode::Kind::NonNullClass ||
                             Phi.Fact.Tag == Bytecode::Kind::NonNullContract) &&
                            Implies(*IR.Owner, Input, Nullable),
                        "phi semantic type");
                const auto& Test = IR.Nodes[T.Input];
                Require(Test.Op == K::RuntimeOp && Test.Inputs.size() == 2, "missing null test");
                auto Proof = Bytecode::TestNull(InstructionOf(IR, Test), IR.Nodes[Test.Inputs[0]].Fact.Tag,
                                                IR.Nodes[Test.Inputs[1]].Fact.Tag);
                // 内联也可能使两端均为 null，在死代码消除前导致不等分支不可达。
                Require(Proof && &E == &T.Edges[Proof->Edge] &&
                            (Test.Inputs[Proof->Operand] == E.Args[J] ||
                             IR.Nodes[Test.Inputs[Proof->Operand]].Fact.Tag == Bytecode::Kind::Null),
                        "invalid non-null edge");
            }
        for (auto& E : Block.Exceptions)
        {
            if (E.Site != NoId)
                Require(Def.at(E.Site) == B && IR.Nodes[E.Site].Effects & MayThrow, "throw site");
            State(E.State, E.Site == NoId ? P : Pos[E.Site], Phase::Unwind);
            auto& U = IR.States[E.State];
            auto Source = E.Site == NoId ? T.State : IR.Nodes[E.Site].State;
            auto& Fault = IR.States.at(Source);
            Require(U.Pc == Fault.Pc && U.Function == Fault.Function && U.Caller == Fault.Caller, "exception origin");
            auto& Landing = IR.Blocks[E.Landing];
            Require(Landing.CatchPc == U.CatchPc && Landing.CatchFunction == U.Function, "wrong landing pad");
            auto& H = BodyOf(IR, U.Function).Handlers;
            auto Region = std::find_if(H.rbegin(), H.rend(), [&](auto& R) { return R.Start <= U.Pc && U.Pc < R.End; });
            Require(Region != H.rend() && U.CatchPc == Region->CatchPc && U.CatchRegister == Region->CatchLocal,
                    "exception target");
        }
    }
    auto Maps = RootMaps(IR);
    for (ValueId I = 0; I < Maps.size(); ++I)
        Require(IR.Nodes[I].Roots == Maps[I], "GC root map");
}

std::string FormatIr(const FunctionIR& IR)
{
    std::ostringstream S;
    S << "function " << BodyOf(IR, IR.Function).DebugName << '\n';
    constexpr const char* Types[] = {"void", "f64", "i64", "bool", "ptr", "boxed"};
    constexpr const char* Exits[] = {"jump", "branch", "return", "throw", "deopt"};
    for (BlockId B = 0; B < IR.Blocks.size(); ++B)
    {
        auto& Block = IR.Blocks[B];
        S << "b" << B << "(";
        for (auto V : Block.Params)
            S << " %" << V;
        S << " )\n";
        for (auto V : Block.Code)
        {
            auto& N = IR.Nodes[V];
            S << "  %" << V << " = " << IrName(N.Op) << '.' << Types[unsigned(N.Type)] << "[" << N.Key << "]";
            for (auto A : N.Inputs)
                S << " %" << A;
            S << " @" << N.Function << '.' << N.Pc;
            if (N.Effects)
                S << " effects=" << N.Effects;
            if (N.Previous != NoId)
                S << " after=%" << N.Previous;
            if (N.Target != NoId)
                S << " target=" << N.Target;
            if (N.VirtualClosure != NoId)
                S << " virtual-closure=%" << N.VirtualClosure;
            if (N.Speculative)
                S << " speculative";
            if (N.State != NoId)
                S << " state=" << N.State;
            if (N.Committed != NoId)
                S << " commit=" << N.Committed;
            for (auto V : N.Roots)
                S << " root=%" << V;
            S << '\n';
        }
        S << "  " << Exits[unsigned(Block.End.Kind)];
        if (Block.End.Input != NoId)
            S << " %" << Block.End.Input;
        for (auto& E : Block.End.Edges)
        {
            S << " b" << E.To << "(";
            for (auto A : E.Args)
                S << " %" << A;
            S << " )";
            if (E.State != NoId)
                S << " state=" << E.State;
        }
        S << '\n';
        for (auto& E : Block.Exceptions)
            S << "  unwind " << E.Site << " -> b" << E.Landing << " state=" << E.State << '\n';
    }
    for (StateId I = 0; I < IR.States.size(); ++I)
    {
        auto& F = IR.States[I];
        constexpr const char* Stages[] = {"before", "committed", "unwind"};
        S << "s" << I << " @" << F.Function << '.' << F.Pc << ' ' << Stages[unsigned(F.Stage)];
        if (F.Caller != NoId)
            S << " caller=s" << F.Caller;
        if (F.ReturnDest != NoId)
            S << (F.Discard ? " discard r" : " return r") << F.ReturnDest;
        if (F.CatchPc != NoId)
            S << " catch @" << F.CatchPc << " r" << F.CatchRegister;
        for (auto V : F.Arguments)
            S << " arg=%" << V;
        for (auto R : F.Byrefs)
            S << " byref=r" << R;
        for (auto& R : F.Slots)
        {
            S << " r" << R.Register << "=" << (R.Home ? "home" : "%" + std::to_string(R.Value));
            if (R.Present != NoId)
                S << " if %" << R.Present;
        }
        S << '\n';
    }
    return S.str();
}
} // namespace Feather::Codegen
