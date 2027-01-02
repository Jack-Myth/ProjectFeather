// 实现 ProjectFeather 的 SSA IR 优化管线（OptimizeIr），依次涵盖：
// Phi 简化、函数/回调内联、局部数组与字段读特化、GVN/加载消除与守卫去重、LICM、
// 循环计数器与仿射归纳变量整数化、索引区间分析与边界检查消除、恢复 Phi 降级、SROA 与虚拟闭包识别。
#include "../TypeParameters.hpp"
#include "IrInternal.h"
#include "../ForeignAbi.hpp"
#include "../Bytecode/Instruction.h"
#include "../Vm/NumericBinary.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <numeric>

namespace Feather::Codegen
{
namespace
{
using K = IrOp;
using Values = std::vector<ValueId>;

// 并查集风格的 SSA 值重命名表，用于在优化 Pass 中高效合并与转发等价定义。
struct Renames
{
    Values Map;

    explicit Renames(size_t Count) : Map(Count)
    {
        std::iota(Map.begin(), Map.end(), 0u);
    }

    ValueId Get(ValueId V)
    {
        if (V == NoId)
            return V;
        while (Map[V] != V)
        {
            Map[V] = Map[Map[V]];
            V = Map[V];
        }
        return V;
    }

    void Apply(FunctionIR& IR)
    {
        for (auto& N : IR.Nodes)
            for (auto& V : N.Inputs)
                V = Get(V);
        for (auto& B : IR.Blocks)
        {
            B.End.Input = Get(B.End.Input);
            for (auto& E : B.End.Edges)
                for (auto& V : E.Args)
                    V = Get(V);
        }
        for (auto& S : IR.States)
        {
            for (auto& Slot : S.Slots)
            {
                Slot.Value = Get(Slot.Value);
                Slot.Present = Get(Slot.Present);
            }
            for (auto& V : S.Arguments)
                V = Get(V);
        }
    }
};

void RemoveNodes(FunctionIR& IR, const std::vector<bool>& Drop)
{
    for (auto& B : IR.Blocks)
    {
        std::erase_if(B.Code, [&](auto V) { return Drop[V]; });
        std::erase_if(B.Exceptions, [&](auto& E) { return E.Site != NoId && Drop[E.Site]; });
    }
    PruneBlocks(IR);
}

// 利用 Tarjan 强连通分量（SCC）消除自环与互递归的冗余 Phi：
// 仅当整个分量只有一个外部输入定义且类型事实蕴含目标 Phi 时，将其整体转发为该外部定义。
void SimplifyPhis(FunctionIR& IR)
{
    Renames R(IR.Nodes.size());
    std::vector<Values> Incoming(IR.Nodes.size());
    for (auto& B : IR.Blocks)
        for (auto& E : B.End.Edges)
            for (size_t J = 0; J < E.Args.size(); ++J)
            {
                auto P = IR.Blocks[E.To].Params[J], A = E.Args[J], Input = A;
                while (IR.Nodes[Input].Op == K::GuardNonNull || IR.Nodes[Input].Op == K::CheckValue ||
                       (IR.Nodes[Input].Op == K::GuardType && InstructionOf(IR, IR.Nodes[Input]).Code == Op::CheckType))
                    Input = IR.Nodes[Input].Inputs.front();
                Incoming[P].push_back(Input == P ? P : A);
            }
    int Next = 0;
    std::vector<int> Index(IR.Nodes.size(), -1), Low(IR.Nodes.size());
    Values Stack;
    std::vector<bool> Active(IR.Nodes.size());
    auto Visit = [&](auto& Self, ValueId V) -> void
    {
        Index[V] = Low[V] = Next++;
        Stack.push_back(V);
        Active[V] = true;
        for (auto A : Incoming[V])
            if (IR.Nodes[A].Op == K::Phi)
            {
                if (Index[A] < 0)
                {
                    Self(Self, A);
                    Low[V] = std::min(Low[V], Low[A]);
                }
                else if (Active[A])
                    Low[V] = std::min(Low[V], Index[A]);
            }
        if (Low[V] != Index[V])
            return;
        Values Group;
        do
        {
            Group.push_back(Stack.back());
            Stack.pop_back();
            Active[Group.back()] = false;
        } while (Group.back() != V);
        std::set<ValueId> External;
        for (auto P : Group)
            for (auto A : Incoming[P])
            {
                auto X = R.Get(A);
                if (std::ranges::find(Group, X) == Group.end())
                    External.insert(X);
            }
        // 即使单输入 Phi 也可能因前置判空测试收紧了类型事实，转发前必须检查 Implies。
        if (External.size() == 1)
            for (auto P : Group)
                if (Implies(*IR.Owner, IR.Nodes[*External.begin()], IR.Nodes[P].Fact))
                    R.Map[P] = *External.begin();
    };
    for (auto& B : IR.Blocks)
        for (auto V : B.Params)
            if (Index[V] < 0)
                Visit(Visit, V);
    R.Apply(IR);
    for (auto& B : IR.Blocks)
        for (auto& E : B.End.Edges)
        {
            Values Kept;
            auto& Params = IR.Blocks[E.To].Params;
            for (unsigned J = 0; J < Params.size(); ++J)
                if (R.Get(Params[J]) == Params[J])
                    Kept.push_back(E.Args[J]);
            E.Args = std::move(Kept);
        }
    for (auto& B : IR.Blocks)
        std::erase_if(B.Params, [&](auto V) { return R.Get(V) != V; });
}

// 在块 B 的 Offset 处展开被调函数 Child：拆分当前块并插入 InlineEnter/InlineLeave、
// 拼接内联 FrameState 调用链、重映射节点/基本块编号并将各返回路径经 CheckReturn 汇聚至原调用节点。
void InlineAt(FunctionIR& IR, BlockId B, unsigned Offset, FunctionIR Child, Values Actual, Values Captures,
              std::vector<Values>& Incoming)
{
    auto CallId = IR.Blocks[B].Code[Offset];
    auto Call = IR.Nodes[CallId];
    auto Outer = IR.States[Call.State];
    const auto& Inst = InstructionOf(IR, Call);
    auto Base = Bytecode::Describe(Inst.Code).A == Bytecode::Role::Window ? Inst.A : Inst.BC.B;
    std::erase_if(Outer.Slots, [&](auto& S) { return S.Register >= Base; });
    if (Inst.Code == Op::Call && BodyOf(IR, Call.Target).CaptureCount)
        Outer.Slots.push_back({Base, Call.Inputs.front()});
    std::erase_if(Outer.Byrefs, [&](auto R) { return R >= Base; });
    auto Parent = static_cast<StateId>(IR.States.size());
    IR.States.push_back(std::move(Outer));

    auto Cont = static_cast<BlockId>(IR.Blocks.size());
    auto First = Cont + 1;
    IrBlock Tail;
    auto& Original = IR.Blocks[B];
    Tail.Code.assign(Original.Code.begin() + Offset + 1, Original.Code.end());
    Tail.End = std::move(Original.End);
    Original.Code.resize(Offset);
    // InlineEnter 负责校验帧深度与形参契约，并保留调用入口处的 GC 语义。
    auto Enter = Call;
    Enter.Op = K::InlineEnter;
    Enter.Type = Repr::Void;
    Enter.Committed = NoId;
    Enter.Effects = RequiredEffects(Enter, Inst);
    Enter.Memory = Address::None;
    Original.Code.push_back(static_cast<ValueId>(IR.Nodes.size()));
    IR.Nodes.push_back(std::move(Enter));
    if (Captures.empty() && BodyOf(IR, Call.Target).CaptureCount)
    {
        // OSR 恢复入口可能传入该字面量的另一个闭包实例，需在校验闭包盒后再读取其不可变捕获环境。
        for (unsigned J = 0; J < BodyOf(IR, Call.Target).CaptureCount; ++J)
        {
            auto Id = static_cast<ValueId>(IR.Nodes.size());
            IR.Nodes.push_back({K::LoadCapture, Repr::Boxed, Call.Function, Call.Pc, {Call.Inputs.front()}, J});
            Original.Code.push_back(Id);
            Captures.push_back(Id);
        }
    }
    Original.End = {Exit::Jump, NoId, NoId, {{First, {}}}};
    IR.Nodes[CallId] = {K::Phi, Repr::Boxed, Call.Function, Call.Pc};
    IR.Nodes[CallId].Fact = Call.Fact;
    Tail.Params.push_back(CallId);
    IrNode Leave{K::InlineLeave, Repr::Void, Call.Function, Call.Pc};
    Leave.Committed = Call.Committed;
    Tail.Code.insert(Tail.Code.begin(), static_cast<ValueId>(IR.Nodes.size()));
    IR.Nodes.push_back(std::move(Leave));
    IR.Blocks.push_back(std::move(Tail));

    auto StateBase = static_cast<StateId>(IR.States.size());
    Values Map(Child.Nodes.size());
    for (ValueId V = 0; V < Map.size(); ++V)
    {
        auto& N = Child.Nodes[V];
        Map[V] = static_cast<ValueId>(IR.Nodes.size());
        IR.Nodes.push_back(N);
        if (N.Op == K::Parameter)
        {
            // InlineEnter 已校验被调入口契约，仅在被调帧内部暴露这些类型事实（即使调用者实参为 dynamic）。
            IR.Nodes.back().Op = K::InlineArgument;
            IR.Nodes.back().Inputs = {N.Key < Captures.size() ? Captures[N.Key] : Actual.at(N.Key - Captures.size())};
        }
    }
    for (ValueId V = 0; V < Map.size(); ++V)
        if (Child.Nodes[V].Op != K::Parameter)
        {
            auto& N = IR.Nodes[Map[V]];
            for (auto& A : N.Inputs)
                A = Map[A];
            if (N.State != NoId)
                N.State += StateBase;
            if (N.Committed != NoId)
                N.Committed += StateBase;
        }
    for (auto& S : Child.States)
    {
        for (auto& Slot : S.Slots)
        {
            if (!Slot.Home)
                Slot.Value = Map[Slot.Value];
            if (Slot.Present != NoId)
                Slot.Present = Map[Slot.Present];
        }
        S.Caller = Parent;
        S.Arguments = Actual;
        IR.States.push_back(std::move(S));
    }
    for (auto& C : Child.Blocks)
    {
        for (auto& V : C.Code)
            V = Map[V];
        for (auto& V : C.Params)
            V = Map[V];
        auto& T = C.End;
        for (auto& E : T.Edges)
        {
            E.To += First;
            if (E.State != NoId)
                E.State += StateBase;
            for (auto& A : E.Args)
                A = Map[A];
        }
        if (T.Input != NoId)
            T.Input = Map[T.Input];
        if (T.State != NoId)
            T.State += StateBase;
        if (T.Kind == Exit::Return)
        {
            auto& S = IR.States[T.State];
            IrNode Check{K::CheckReturn, Repr::Boxed, S.Function, S.Pc, {T.Input}};
            Check.Fact = IR.Nodes[T.Input].Fact;
            Check.State = T.State;
            Check.Effects = MayThrow;
            auto Result = static_cast<ValueId>(IR.Nodes.size());
            IR.Nodes.push_back(std::move(Check));
            Incoming[CallId].push_back(Result);
            C.Code.push_back(Result);
            T = {Exit::Jump, NoId, NoId, {{Cont, {Result}}}};
        }
        IR.Blocks.push_back(std::move(C));
    }
    RebuildLinks(IR);
}

// 沿保持对象身份的定义链回溯至具体 NewInstance，以精确去虚化 CallVirtual。
// 参数上的类契约仍允许子类传入，因此不能据此直接确定目标方法（即使本模块仅有单一覆写）。
unsigned ExactMethod(const FunctionIR& IR, const IrNode& Call, const std::vector<Values>& Incoming)
{
    const auto& I = InstructionOf(IR, Call);
    if (I.Code != Op::CallVirtual)
        return NoId;
    auto V = Call.Inputs.front();
    for (unsigned Steps = 0; Steps < 64; ++Steps)
    {
        const auto& N = IR.Nodes[V];
        if (N.Op == K::NewInstance && N.Fact.Tag == Bytecode::Kind::NonNullClass)
        {
            const auto& Layout = IR.Owner->Classes.at(N.Fact.Id);
            if (!Layout.ImportAlias.empty() || Layout.NativeModule)
                return NoId;
            const auto& Ref = IR.Owner->MethodRefs.at(I.BC.B);
            const auto It = Layout.Methods.find(Ref.Name);
            if (It == Layout.Methods.end() || IR.Owner->Constants[It->second].Type != Constant::Kind::Function)
                return NoId;
            return It->second;
        }
        if (N.Op == K::Phi && V < Incoming.size() && Incoming[V].size() == 1)
            V = Incoming[V].front();
        else if (N.Op == K::InlineArgument || N.Op == K::GuardNonNull || N.Op == K::CheckValue ||
                 N.Op == K::CheckReturn || (N.Op == K::GuardType && InstructionOf(IR, N).Code == Op::CheckType))
            V = N.Inputs.front();
        else
            break;
    }
    return NoId;
}

// 仅沿保持可调用体身份的节点回溯；入口槽、Home 与多态 Phi 保持动态。
ValueId CallableSource(const FunctionIR& IR, ValueId V)
{
    for (;;)
    {
        const auto& N = IR.Nodes[V];
        if (N.Op != K::InlineArgument && N.Op != K::CheckValue &&
            !(N.Op == K::GuardType && InstructionOf(IR, N).Code == Op::CheckType))
            return V;
        V = N.Inputs.front();
    }
}

bool LiteralClosure(const IrNode& N)
{
    return N.Op == K::RuntimeOp && N.Key == unsigned(Op::MakeClosure);
}

// 当 VM 循环 OSR 入口为原本字面量闭包的 Phi 引入了无约束 EntrySlot 时，识别唯一闭包目标以便插桩 GuardClosure。
unsigned ResumeClosureTarget(const FunctionIR& IR, const std::vector<Values>& Incoming, ValueId Head)
{
    Values Pending{Head};
    std::set<ValueId> Seen;
    unsigned Target = NoId;
    bool Resumed = false;
    while (!Pending.empty())
    {
        auto V = CallableSource(IR, Pending.back());
        Pending.pop_back();
        if (!Seen.insert(V).second)
            continue;
        const auto& N = IR.Nodes[V];
        if (N.Op == K::EntrySlot)
            Resumed = true;
        else if (LiteralClosure(N))
        {
            auto Id = InstructionOf(IR, N).BC.B;
            if (Target != NoId && Target != Id)
                return NoId;
            Target = Id;
        }
        else if (N.Op == K::Phi && V < Incoming.size() && !Incoming[V].empty())
            Pending.insert(Pending.end(), Incoming[V].begin(), Incoming[V].end());
        else
            return NoId;
    }
    return Resumed ? Target : NoId;
}

// 将可静态确定目标（函数常量、字面量闭包、OSR 闭包或模块内 def 绑定）的 CallDynamic 降级为 CallDirect。
void SpecializeCallable(FunctionIR& IR, BlockId B, unsigned& P, const std::vector<Values>& Incoming)
{
    auto& Code = IR.Blocks[B].Code;
    auto& Call = IR.Nodes[Code[P]];
    if (Call.Op != K::CallDynamic)
        return;
    const auto& I = InstructionOf(IR, Call);
    if (I.Code != Op::Call && I.Code != Op::CallGlobal)
        return;
    auto Head = CallableSource(IR, Call.Inputs.front());
    const auto& Value = IR.Nodes[Head];
    if (Value.Op == K::Constant && Value.Type == Repr::Boxed &&
        IR.Owner->Constants[Value.Key].Type == Constant::Kind::Function)
    {
        Call.Target = unsigned(Value.Key);
    }
    else if (auto Def = LiteralDefinition(IR, Head); Def != NoId)
    {
        const auto& Literal = IR.Nodes[Def];
        Call.Target = InstructionOf(IR, Literal).BC.B;
    }
    else if (Value.Op == K::Phi && I.Code == Op::Call)
    {
        auto Target = ResumeClosureTarget(IR, Incoming, Head);
        if (Target == NoId || !BodyOf(IR, Target).CaptureCount)
            return;
        IrNode Guard{K::GuardClosure, Repr::Boxed, Call.Function, Call.Pc, {Call.Inputs.front()}, Target};
        Guard.Target = Call.Target = Target;
        Guard.State = Call.State;
        Guard.Effects = RequiredEffects(Guard, I);
        Call.Op = K::CallDirect;
        Call.Inputs.front() = ValueId(IR.Nodes.size());
        Code.insert(Code.begin() + P++, Call.Inputs.front());
        IR.Nodes.push_back(std::move(Guard));
        return;
    }
    else if (Value.Op == K::LoadGlobal)
    {
        auto It = IR.Owner->Bindings.find(IR.Owner->Constants[Value.Key].Text);
        if (It == IR.Owner->Bindings.end() || It->second.Kind != BindingKind::Def)
            return;
        Call.Target = It->second.Target;
        Call.Guarded = true;
        Call.Binding = (uint64_t(Call.Function) << 32) | Call.Pc;
    }
    else
        return;
    Call.Op = K::CallDirect;
    if (Call.Guarded)
    {
        IrNode Guard{K::GuardCallable, Repr::Void, Call.Function, Call.Pc, Call.Inputs, Call.Binding};
        Guard.Target = Call.Target;
        Guard.State = Call.State;
        Guard.Effects = RequiredEffects(Guard, I);
        Code.insert(Code.begin() + P, ValueId(IR.Nodes.size()));
        ++P;
        IR.Nodes.push_back(std::move(Guard));
    }
}

// 为缺失可选实参的 CallDirect 补全默认参数字面量，同时保持原始字节码调用窗口不变。
void CompleteDefaults(FunctionIR& IR, BlockId B, unsigned& Offset)
{
    auto& Code = IR.Blocks[B].Code;
    auto Id = Code[Offset];
    const auto& Call = IR.Nodes[Id];
    if (Call.Op != K::CallDirect || Call.Target == NoId)
        return;
    const auto Function = Call.Function, Pc = Call.Pc, Target = Call.Target;
    const auto& I = BodyOf(IR, Function).Code[Pc];
    if (I.Code != Op::CallDirect && I.Code != Op::Call && I.Code != Op::CallGlobal)
        return;
    const auto& Body = BodyOf(IR, Target);
    auto Count = CallArguments(IR, Call).size();
    if (!Body.RestType.empty() || Count >= Body.ParameterCount ||
        !std::ranges::all_of(std::span(Body.Defaults).subspan(Count), [](auto& D) { return D.has_value(); }))
        return;
    const bool Guarded = Call.Guarded;
    Values Added, Defaults;
    auto Add = [&](IrNode N)
    {
        auto V = ValueId(IR.Nodes.size());
        IR.Nodes.push_back(std::move(N));
        Added.push_back(V);
        return V;
    };
    for (unsigned J = unsigned(Count); J < Body.ParameterCount; ++J)
    {
        const auto& D = *Body.Defaults[J];
        IrNode N{K::Constant, Repr::Boxed, Function, Pc};
        using T = Bytecode::Kind;
        switch (D.GetType())
        {
        case ValueType::Number:
            N.Type = Repr::F64;
            N.Key = std::bit_cast<uint64_t>(D.AsNumber());
            N.Fact = {T::Number};
            break;
        case ValueType::Byte:
            N.Type = Repr::I64;
            N.Key = D.AsByte();
            N.Fact = {T::Byte};
            break;
        case ValueType::Bool:
            N.Type = Repr::Bool;
            N.Key = D.AsBool();
            N.Fact = {T::Bool};
            break;
        case ValueType::Null:
            N.Op = K::Null;
            N.Fact = {T::Null};
            break;
        case ValueType::String:
            N.Op = K::StringDefault;
            N.Key = (uint64_t(Target) << 32) | J;
            N.Fact = {T::String};
            break;
        default:
            throw std::logic_error("invalid default literal");
        }
        auto V = Add(N);
        if (N.Type != Repr::Boxed)
        {
            IrNode Box{K::Box, Repr::Boxed, Function, Pc, {V}, unsigned(N.Type), N.Fact};
            Box.CanonicalNaN = N.Type == Repr::F64;
            V = Add(std::move(Box));
        }
        Defaults.push_back(V);
    }
    auto& Inputs = IR.Nodes[Id].Inputs;
    Inputs.insert(Inputs.end(), Defaults.begin(), Defaults.end());
    if (Guarded)
        IR.Nodes[Code[Offset - 1]].Inputs = Inputs;
    Code.insert(Code.begin() + Offset - unsigned(Guarded), Added.begin(), Added.end());
    Offset += unsigned(Added.size());
}

size_t InlineCost(const FunctionIR& Child, unsigned CallWeight)
{
    size_t Cost = 2 + std::ranges::count_if(Child.Blocks, [](const auto& C) { return C.End.Kind == Exit::Return; });
    for (const auto& N : Child.Nodes)
    {
        bool Heavy = N.Op == K::CallDynamic || N.Op == K::CallVirtual;
        if (!Heavy && N.Op == K::RuntimeOp)
        {
            auto OpCode = InstructionOf(Child, N).Code;
            Heavy = OpCode != Op::Equal && OpCode != Op::NotEqual && OpCode != Op::BranchEqual &&
                    OpCode != Op::BranchNotEqual && OpCode != Op::JumpIfTrue && OpCode != Op::JumpIfFalse;
        }
        Cost += Heavy ? CallWeight : 1;
    }
    return Cost;
}

// 按预算与内联深度限制执行函数/回调/精确方法内联，并在内联前尝试去虚化与默认参数补全。
void Inline(FunctionIR& IR, const IrProfile& Profile, const InlineOptions& Options, IrOptimizationStats& Stats)
{
    if (Options.MaxGrowth == 0 && Options.MaxCallbackGrowth == 0)
        return;
    size_t Growth = 0;
    std::vector<Values> Incoming(IR.Nodes.size());
    for (const auto& B : IR.Blocks)
        for (const auto& E : B.End.Edges)
            for (unsigned J = 0; J < E.Args.size(); ++J)
                Incoming[IR.Blocks[E.To].Params[J]].push_back(E.Args[J]);
    for (BlockId B = 0; B < IR.Blocks.size(); ++B)
    {
        for (unsigned P = 0; P < IR.Blocks[B].Code.size(); ++P)
        {
            SpecializeCallable(IR, B, P, Incoming);
            CompleteDefaults(IR, B, P);
            const auto CallId = IR.Blocks[B].Code[P];
            auto Kind = IR.Nodes[CallId].Op;
            if (Kind != K::CallDirect && Kind != K::CallVirtual)
                continue;
            auto N = IR.Nodes[CallId];
            auto Exact = ExactMethod(IR, N, Incoming);
            const auto& CallInst = InstructionOf(IR, N);
            const auto CallOp = CallInst.Code;
            bool GuardedLeafVirtual = false;
            if (CallOp == Op::CallVirtual && N.Op == K::CallDirect && N.Guarded && Exact == NoId)
            {
                const auto& Ref = IR.Owner->MethodRefs[CallInst.BC.B];
                auto Targets = PredictMethodTargets(*IR.Owner, Ref.Owner, Ref.Name, 1);
                if (Targets.size() == 1 && Targets[0] == N.Target)
                {
                    const auto& Callee = BodyOf(IR, N.Target);
                    auto IsCall = [](const Instruction& Op)
                    {
                        return Op.Code == Feather::Op::Call || Op.Code == Feather::Op::CallDirect ||
                               Op.Code == Feather::Op::CallVirtual || Op.Code == Feather::Op::CallMethod ||
                               Op.Code == Feather::Op::CallGlobal || Op.Code == Feather::Op::MakeClosure;
                    };
                    GuardedLeafVirtual =
                        IR.Nodes.size() <= 250 && Callee.Code.size() <= 32 && std::ranges::none_of(Callee.Code, IsCall);
                }
            }
            if ((CallOp == Op::CallVirtual || CallOp == Op::CallMethod) && Exact == NoId && !GuardedLeafVirtual)
                continue;
            if (Exact != NoId)
            {
                N.Op = K::CallDirect;
                N.Target = Exact;
                N.Guarded = false;
            }
            if (N.Target == NoId)
                continue;
            const auto& Parent = BodyOf(IR, N.Function);
            auto& Inst = Parent.Code[N.Pc];
            if (!Parent.Handlers.empty() || !IR.Blocks[B].Exceptions.empty())
                continue;
            auto Literal = [&](ValueId V)
            {
                auto Id = CallableSource(IR, V);
                const auto& Head = IR.Nodes[Id];
                return LiteralDefinition(IR, Id) != NoId ||
                       (Head.Op == K::Constant && Head.Type == Repr::Boxed &&
                        IR.Owner->Constants[Head.Key].Type == Constant::Kind::Function);
            };
            const bool Callback = std::ranges::any_of(CallArguments(IR, N), Literal) ||
                                  (Inst.Code == Op::Call && BodyOf(IR, N.Target).CaptureCount);
            if ((Inst.Flags & Instruction::Tail) && (N.Target == N.Function || (!Callback && Exact == NoId)))
                continue;
            auto& F = BodyOf(IR, N.Target);
            // 持有自身闭包字面量的 worker 应获得独立的遍历与回调内联预算，避免在大调用者中被部分展开后留下间接调用。
            if (!Callback && CanCallDirect(IR, N) &&
                std::ranges::any_of(F.Code, [](const auto& I) { return I.Code == Op::MakeClosure; }))
                continue;
            const auto HasInnerCall = std::ranges::any_of(
                F.Code,
                [](const auto& I)
                {
                    return I.Code == Feather::Op::Call || I.Code == Feather::Op::CallDirect ||
                           I.Code == Feather::Op::CallVirtual || I.Code == Feather::Op::CallMethod ||
                           I.Code == Feather::Op::CallGlobal;
                });
            const auto Budget =
                Callback ? Options.MaxCallbackNodes : (Exact != NoId ? Options.MaxExactMethodNodes : Options.MaxNodes);
            const auto GrowthLimit = Callback ? Options.MaxCallbackGrowth : Options.MaxGrowth;
            if (!HasDirectEntry(*IR.Owner, N.Target) || F.Code.size() > Budget || Growth >= GrowthLimit)
                continue;
            unsigned Depth = 0;
            unsigned Repetitions = 0;
            for (auto S = N.State; S != NoId; S = IR.States[S].Caller)
            {
                Repetitions += IR.States[S].Function == N.Target;
                ++Depth;
            }
            // 在现有深度与增长预算内允许展开小型直接递归，普通内联状态链会自动记录额外逻辑帧。
            if (Depth > (Callback ? MaxInlineDepth : OrdinaryInlineDepth) ||
                (Repetitions &&
                 (F.Code.size() > 24 || !CanCallDirect(IR, N) ||
                  std::ranges::any_of(
                      F.Code,
                      [](auto& Op) { return Op.Code == Feather::Op::CallDirect && (Op.Flags & Instruction::Tail); }))))
                continue;
            auto Inputs = CallArguments(IR, N);
            Values Args(Inputs.begin(), Inputs.end());
            if (Args.size() != F.ParameterCount)
                continue;
            Values Captures;
            if (F.CaptureCount)
            {
                if (Inst.Code != Op::Call || N.Guarded)
                    continue;
                auto Head = CallableSource(IR, N.Inputs.front());
                const auto& Source = IR.Nodes[Head];
                if (auto Def = LiteralDefinition(IR, Head); Def != NoId)
                    Captures = IR.Nodes[Def].Inputs;
                else if (Source.Op != K::GuardClosure || Source.Target != N.Target)
                    continue;
            }
            auto Child = BuildIr(IR.Owner, N.Target, IR.Owner->Verification(F), Profile);
            SimplifyPhis(Child);
            PackIr(Child, false);
            // 含循环且内部有调用的非回调 worker 应保留独立的内联/去虚化/SROA 预算，避免被外层吞并后打爆预算导致内层热调用退化。
            if (!Callback && CanCallDirect(IR, N) && HasInnerCall)
            {
                bool ChildHasLoop = false;
                for (BlockId CB = 0; CB < Child.Blocks.size() && !ChildHasLoop; ++CB)
                    for (const auto& E : Child.Blocks[CB].End.Edges)
                        if (E.To <= CB)
                            ChildHasLoop = true;
                if (ChildHasLoop)
                    continue;
            }
            // 估算展开成本：入口/出口节点、按本地展开权重加权的克隆定义，以及每条返回路径的契约检查。
            size_t Count = InlineCost(Child, Options.CallWeight);
            if (Count > Budget || Growth + Count > GrowthLimit)
                continue;
            Growth += Count;
            if (Options.DeoptFree && GuardedLeafVirtual)
            {
                if (P == 0 || IR.Nodes[IR.Blocks[B].Code[P - 1]].Op != K::GuardCallable)
                    continue;
                auto GuardId = IR.Blocks[B].Code[P - 1];
                IR.Nodes[GuardId].Type = Repr::Bool;

                auto SlowCallId = static_cast<ValueId>(IR.Nodes.size());
                auto SlowCall = N;
                SlowCall.Op = K::CallVirtual;
                SlowCall.Guarded = false;
                SlowCall.Target = NoId;
                SlowCall.Effects = RequiredEffects(SlowCall, Inst);
                if (SlowCall.Committed != NoId)
                {
                    auto CommittedCopy = IR.States[SlowCall.Committed];
                    for (auto& Slot : CommittedCopy.Slots)
                    {
                        if (!Slot.Home && Slot.Value == CallId)
                            Slot.Value = SlowCallId;
                        if (Slot.Present == CallId)
                            Slot.Present = SlowCallId;
                    }
                    for (auto& A : CommittedCopy.Arguments)
                        if (A == CallId)
                            A = SlowCallId;
                    SlowCall.Committed = static_cast<StateId>(IR.States.size());
                    IR.States.push_back(std::move(CommittedCopy));
                }
                IR.Nodes.push_back(std::move(SlowCall));

                auto SlowBlockId = static_cast<BlockId>(IR.Blocks.size());
                auto FastBlockId = SlowBlockId + 1;
                auto ContBlockId = FastBlockId + 1;

                Values TailCode(IR.Blocks[B].Code.begin() + P + 1, IR.Blocks[B].Code.end());
                auto TailEnd = std::move(IR.Blocks[B].End);
                IR.Blocks[B].Code.resize(P);
                IR.Blocks[B].End = {Exit::CondBranch, GuardId, NoId, {{SlowBlockId, {}}, {FastBlockId, {}}}};

                IrBlock SlowBlock;
                SlowBlock.Code.push_back(SlowCallId);
                SlowBlock.End = {Exit::Jump, NoId, NoId, {{ContBlockId, {SlowCallId}}}};
                IR.Blocks.push_back(std::move(SlowBlock));

                IrBlock FastBlock;
                FastBlock.Code.push_back(CallId);
                FastBlock.Code.insert(FastBlock.Code.end(), TailCode.begin(), TailCode.end());
                FastBlock.End = std::move(TailEnd);
                IR.Blocks.push_back(std::move(FastBlock));

                N.Guarded = false;
                IR.Nodes[CallId] = std::move(N);
                Incoming.resize(IR.Nodes.size());
                Incoming[CallId].push_back(SlowCallId);
                InlineAt(IR, FastBlockId, 0, std::move(Child), std::move(Args), Captures, Incoming);
                ++Stats.CallsInlined;
                break;
            }
            if (Exact != NoId && IR.Nodes[CallId].Guarded)
            {
                auto& Code = IR.Blocks[B].Code;
                --P;
                Code.erase(Code.begin() + P); // Allocation provenance supersedes this site's prediction.
            }
            IR.Nodes[CallId] = std::move(N);
            Incoming.resize(IR.Nodes.size());
            InlineAt(IR, B, P, std::move(Child), std::move(Args), Captures, Incoming);
            ++Stats.CallsInlined;
            break;
        }
    }
}

// 识别不逃逸的字面量闭包并标记 VirtualClosure，后端可延迟至冷路径帧物化时再真正分配闭包对象；
// 仅允许保身份检查、内联实参与恢复状态引用虚拟闭包（Phi 可能合并不同循环迭代，视为逃逸）。
void IdentifyVirtualClosures(FunctionIR& IR)
{
    std::vector<ValueId> Origin(IR.Nodes.size(), NoId);
    std::vector<bool> Escapes(IR.Nodes.size());
    for (ValueId V = 0; V < IR.Nodes.size(); ++V)
    {
        auto Source = CallableSource(IR, V);
        if (LiteralDefinition(IR, Source) != NoId)
            Origin[V] = Source;
    }
    auto Escape = [&](ValueId V)
    {
        if (V != NoId && Origin[V] != NoId)
            Escapes[Origin[V]] = true;
    };
    for (ValueId V = 0; V < IR.Nodes.size(); ++V)
    {
        const auto& N = IR.Nodes[V];
        for (unsigned J = 0; J < N.Inputs.size(); ++J)
            if (N.Op != K::InlineEnter &&
                !(J == 0 && Origin[V] != NoId && (V != Origin[V] || LiteralDefinition(IR, V) != V)))
                Escape(N.Inputs[J]);
    }
    for (const auto& B : IR.Blocks)
    {
        Escape(B.End.Input);
        for (const auto& E : B.End.Edges)
            for (auto V : E.Args)
                Escape(V);
    }
    for (ValueId V = 0; V < IR.Nodes.size(); ++V)
        if (Origin[V] == V && Escapes[V])
            Escapes[LiteralDefinition(IR, V)] = true;
    for (ValueId V = 0; V < IR.Nodes.size(); ++V)
        if (Origin[V] != NoId && !Escapes[Origin[V]])
            IR.Nodes[V].VirtualClosure = Origin[V];
}

bool Field(K O)
{
    return O == K::LoadSlot || O == K::LoadDynField || O == K::StoreSlot || O == K::StoreDynField;
}

bool Store(K O)
{
    return O == K::StoreSlot || O == K::StoreDynField || O == K::StoreArrayElem;
}

struct Location
{
    BlockId Block;
    unsigned Index;
};

// 封装支配树与节点位置索引，用于 GVN、加载消除和边界分析中的支配性与内存稳定性查询。
struct Scope
{
    const FunctionIR& IR;
    DominatorTree Dom;
    std::vector<Location> Loc;

    explicit Scope(const FunctionIR& F) : IR(F), Dom(Dominators(F)), Loc(F.Nodes.size())
    {
        RefreshLoc();
    }

    void Refresh()
    {
        Dom = Dominators(IR);
        Loc.assign(IR.Nodes.size(), {});
        RefreshLoc();
    }

    void RefreshLoc()
    {
        for (BlockId B = 0; B < IR.Blocks.size(); ++B)
        {
            for (auto V : IR.Blocks[B].Params)
                Loc[V] = {B, 0};
            unsigned P = 0;
            for (auto V : IR.Blocks[B].Code)
                Loc[V] = {B, ++P};
        }
    }

    bool Before(ValueId A, ValueId B) const
    {
        auto X = Loc[A], Y = Loc[B];
        if (X.Block == Y.Block)
            return X.Index < Y.Index;
        if (!Dom.Dominates(X.Block, Y.Block))
            return false;
        // 异常处理器可能在定义点之前就跳离生产块，需排除在定义之前发生的异常边。
        for (auto& E : IR.Blocks[X.Block].Exceptions)
            if (E.Site != NoId && Loc[E.Site].Index <= X.Index)
                return false;
        return true;
    }

    // 沿所有路径（含循环回边）回溯至支配生产者，确认内存未被失效；异常着陆块开启新的内存纪元。
    bool Stable(ValueId A, ValueId B, const IrNode& Read) const
    {
        auto X = Loc[A], Y = Loc[B];
        return MemoryAvailable(IR, X.Block, X.Index, Y.Block, Y.Index - 1, Read);
    }
};

// 对不逃逸且仅写入单一原始类型（bool/byte/number）的局部动态数组特化为紧凑非装箱存储，
// 并消除冗余的 CheckStore / WriteBarrier；恢复状态仍保留普通动态数组语义。
void SpecializeLocalArrays(FunctionIR& IR)
{
    using T = Bytecode::Kind;
    std::map<ValueId, StorageKind> Candidates;
    for (const auto& B : IR.Blocks)
        for (auto V : B.Code)
        {
            const auto& N = IR.Nodes[V];
            if (N.Op == K::NewArray && IR.Owner->Types.at(N.Key).Kind == TypeKind::Dynamic)
                Candidates.emplace(V, StorageKind::Runtime);
        }
    if (Candidates.empty())
        return;
    for (const auto& B : IR.Blocks)
    {
        Candidates.erase(B.End.Input);
        for (const auto& E : B.End.Edges)
            for (auto A : E.Args)
                Candidates.erase(A);
        for (auto V : B.Code)
        {
            const auto& N = IR.Nodes[V];
            for (size_t I = 0; I < N.Inputs.size(); ++I)
            {
                auto C = Candidates.find(N.Inputs[I]);
                if (C == Candidates.end())
                    continue;
                if (I == 0)
                {
                    switch (N.Op)
                    {
                    case K::LoadArrayData:
                    case K::LoadArrayLen:
                    case K::LoadArrayElem:
                    case K::GuardAppendCapacity:
                    case K::CheckStore:
                    case K::WriteBarrier:
                        continue;
                    case K::ArrayAppend:
                    case K::StoreArrayElem:
                    {
                        auto Tag = IR.Nodes[N.Inputs.back()].Fact.Tag;
                        auto Kind = Tag == T::Bool     ? StorageKind::Bool8
                                    : Tag == T::Byte   ? StorageKind::Byte8
                                    : Tag == T::Number ? StorageKind::Float64
                                                       : StorageKind::Boxed;
                        if (Kind != StorageKind::Boxed && (C->second == StorageKind::Runtime || C->second == Kind))
                        {
                            C->second = Kind;
                            continue;
                        }
                        break;
                    }
                    default:
                        break;
                    }
                }
                Candidates.erase(C);
            }
        }
    }
    std::erase_if(Candidates, [](const auto& C) { return C.second == StorageKind::Runtime; });
    if (Candidates.empty())
        return;
    for (auto [Id, Layout] : Candidates)
        IR.Nodes[Id].Elements = Layout;
    for (auto& B : IR.Blocks)
    {
        Values Code;
        for (auto V : B.Code)
        {
            auto& N = IR.Nodes[V];
            auto C = Candidates.find(N.Inputs.empty() ? NoId : N.Inputs.front());
            if (C != Candidates.end())
            {
                if (N.Op == K::CheckStore || N.Op == K::WriteBarrier)
                    continue;
                if (N.Op == K::ArrayAppend || N.Op == K::StoreArrayElem)
                {
                    N.Elements = C->second;
                    auto& Input = IR.Nodes[N.Inputs.back()];
                    if (Input.Op == K::Box)
                        N.Inputs.back() = Input.Inputs.front();
                }
                if (N.Op == K::LoadArrayElem)
                {
                    // 保留原节点 ID 作为装箱结果供所有使用者与去优化配方引用；后续标量传播会消除多余 Box。
                    auto Scalar = N;
                    Scalar.Type = StorageRepr(C->second);
                    Scalar.Elements = C->second;
                    Scalar.Fact = {Scalar.Type == Repr::F64    ? T::Number
                                   : Scalar.Type == Repr::Bool ? T::Bool
                                                               : T::Byte};
                    Scalar.Effects = 0;
                    Scalar.State = NoId;
                    auto Id = static_cast<ValueId>(IR.Nodes.size());
                    N = {K::Box, Repr::Boxed, Scalar.Function, Scalar.Pc, {Id}, unsigned(Scalar.Type), Scalar.Fact};
                    N.CanonicalNaN = Scalar.Type == Repr::F64;
                    Code.push_back(Id);
                    IR.Nodes.push_back(std::move(Scalar));
                }
            }
            Code.push_back(V);
        }
        B.Code = std::move(Code);
    }
    for (auto& B : IR.Blocks)
    {
        if (B.End.Kind != Exit::CondBranch)
            continue;
        auto& N = IR.Nodes[B.End.Input];
        if (N.Op != K::RuntimeOp || (N.Key != unsigned(Op::JumpIfTrue) && N.Key != unsigned(Op::JumpIfFalse)) ||
            IR.Nodes[N.Inputs.front()].Fact.Tag != T::Bool)
            continue;
        if (N.Key == unsigned(Op::JumpIfFalse))
            std::swap(B.End.Edges[0], B.End.Edges[1]);
        N = {K::Unbox, Repr::Bool, N.Function, N.Pc, N.Inputs, 0, {T::Bool}};
    }
    for (auto& B : IR.Blocks)
        std::erase_if(B.Exceptions, [&](auto E) { return E.Site != NoId && !(IR.Nodes[E.Site].Effects & MayThrow); });
    PruneBlocks(IR);
}

// 对已有受守卫字段写入的脚本对象，为其同对象的无守卫动态字段读取补充 GuardShape 快速路径。
void SpecializeScriptReads(FunctionIR& IR, bool DeoptFree = false)
{
    bool HasMetaIndex = false;
    if (DeoptFree)
    {
        for (const auto& Cls : IR.Owner->Classes)
            if (Cls.Methods.contains("meta:index"))
            {
                HasMetaIndex = true;
                break;
            }
    }
    auto SafeReceiver = [&](ValueId Id) -> bool
    {
        if (!HasMetaIndex)
            return true;
        const auto& Def = IR.Nodes[Id];
        if (Def.Op == K::RuntimeOp && InstructionOf(IR, Def).Code == Feather::Op::NewObject)
            return true;
        if ((Def.Fact.Tag == Bytecode::Kind::NonNullClass || Def.Fact.Tag == Bytecode::Kind::Class) &&
            Def.Fact.Id < IR.Owner->Classes.size())
        {
            const auto& Cls = IR.Owner->Classes[Def.Fact.Id];
            if (!Cls.Methods.contains("meta:index"))
                return true;
        }
        return false;
    };
    std::set<ValueId> Receivers;
    for (const auto& N : IR.Nodes)
        if (N.Op == K::StoreDynField && N.Guarded)
        {
            auto Id = Identity(IR, N.Inputs[0]);
            if (SafeReceiver(Id))
                Receivers.insert(Id);
        }
    if (Receivers.empty())
        return;
    for (auto& B : IR.Blocks)
    {
        Values Code;
        for (auto V : B.Code)
        {
            auto& N = IR.Nodes[V];
            if (N.Op == K::LoadDynField && !N.Guarded && Receivers.contains(Identity(IR, N.Inputs[0])))
            {
                const auto& I = InstructionOf(IR, N);
                if (DeoptFree)
                {
                    const auto& FieldName = IR.Owner->Constants[I.BC.C].Text;
                    if (FieldName == "Length" || FieldName == "ByteLength")
                    {
                        Code.push_back(V);
                        continue;
                    }
                }
                auto Key = (uint64_t(N.Function) << 32) | (uint64_t(I.BC.C) << 1);
                IrNode Guard{K::GuardShape, Repr::Boxed, N.Function, N.Pc, N.Inputs, Key};
                Guard.State = N.State;
                Guard.Effects = RequiredEffects(Guard, I);
                N.Guarded = true;
                N.Binding = Key;
                N.Effects = RequiredEffects(N, I);
                N.Inputs[0] = ValueId(IR.Nodes.size());
                Code.push_back(N.Inputs[0]);
                IR.Nodes.push_back(std::move(Guard));
            }
            Code.push_back(V);
        }
        B.Code = std::move(Code);
    }
    RebuildLinks(IR);
}

// 将后接 GuardNumber 或数值型 GuardType（如 `p.x as number`）的受守卫动态字段读取特化为直接返回 F64 并外包 Box，
// 以便跳过 4 路存储分发并在读取点提前发现类型失配。
void SpecializeNumericFieldReads(FunctionIR& IR)
{
    for (auto& B : IR.Blocks)
    {
        std::set<ValueId> Numbers;
        for (auto V : B.Code)
        {
            const auto& N = IR.Nodes[V];
            if (N.Op == K::GuardNumber || (N.Op == K::GuardType && N.Fact.Tag == Bytecode::Kind::Number))
                Numbers.insert(N.Inputs[0]);
        }
        if (Numbers.empty())
            continue;
        Values Code;
        for (auto V : B.Code)
        {
            if (IR.Nodes[V].Op == K::LoadDynField && IR.Nodes[V].Guarded && Numbers.contains(V))
            {
                // 恢复状态仍保留装箱视图；数值字段快速读取失配时会在原读取点（任何后续副作用之前）去优化。
                auto Read = IR.Nodes[V];
                Read.Type = Repr::F64;
                Read.Fact = {Bytecode::Kind::Number};
                auto Id = ValueId(IR.Nodes.size());
                IR.Nodes[V] = {K::Box, Repr::Boxed, Read.Function, Read.Pc, {Id}, unsigned(Repr::F64), Read.Fact};
                IR.Nodes[V].CanonicalNaN = true;
                IR.Nodes.push_back(std::move(Read));
                Code.push_back(Id);
                for (auto& E : B.Exceptions)
                    if (E.Site == V)
                        E.Site = Id;
            }
            Code.push_back(V);
        }
        B.Code = std::move(Code);
    }
    RebuildLinks(IR);
}

bool Guard(K O)
{
    return O == K::GuardBuffer || O == K::GuardString || O == K::GuardBool || O == K::GuardNumber ||
           O == K::GuardType || O == K::GuardBounds || O == K::GuardShape || O == K::GuardNonNull ||
           O == K::CheckValue || O == K::F64ToI64Checked || O == K::CounterStart;
}

// 全局值编号（GVN）与冗余消除：Guards == false 时消除纯计算与可复用内存读取（含写后读转发）；
// Guards == true 时消除已被支配定义或类型事实蕴含的冗余守卫。
void NumberValues(FunctionIR& IR, bool Guards, bool DeoptFree = false)
{
    Scope S(IR);
    Renames R(IR.Nodes.size());
    std::vector<bool> Drop(IR.Nodes.size());
    using Key = std::tuple<K, Repr, uint64_t, Values, bool, Bytecode::Kind, unsigned, unsigned>;
    std::map<Key, Values> Available;
    std::set<ValueId> PrimitiveStores;
    if (Guards)
        for (const auto& N : IR.Nodes)
        {
            if (N.Op != K::StoreDynField || !N.Guarded)
                continue;
            auto Tag = IR.Nodes[N.Inputs.back()].Fact.Tag;
            if (Tag == Bytecode::Kind::Number || Tag == Bytecode::Kind::Bool || Tag == Bytecode::Kind::Byte ||
                Tag == Bytecode::Kind::String)
                PrimitiveStores.insert(N.Inputs.front());
        }
    // 按支配树深度排序遍历，保证即使内联拆分了基本块，支配父块也始终先于子块处理。
    std::vector<BlockId> Order(IR.Blocks.size());
    std::iota(Order.begin(), Order.end(), 0u);
    std::ranges::stable_sort(Order, {}, [&](auto B) { return S.Dom.Depth[B]; });
    for (auto B : Order)
        for (auto V : IR.Blocks[B].Code)
        {
            auto& N = IR.Nodes[V];
            for (auto& A : N.Inputs)
                A = R.Get(A);
            if (!Guards && (N.Op == K::InlineArgument || N.Op == K::CheckReturn))
            {
                auto Input = N.Inputs[0];
                // 穿透内联保留调用者更强的类型事实，但绝不替换收紧类型的入口断言。
                if (N.Op == K::InlineArgument ? Implies(*IR.Owner, IR.Nodes[Input], N.Fact)
                                              : ProvenReturn(IR, N.Function, Input))
                {
                    R.Map[V] = Input;
                    Drop[V] = true;
                    continue;
                }
            }
            bool IsStore = Store(N.Op);
            bool Memory = N.Op == K::LookupStringSlot || Field(N.Op) || N.Op == K::LoadArrayData ||
                          N.Op == K::LoadArrayLen || N.Op == K::LoadArrayElem || N.Op == K::LoadBufferByte;
            if (Guards != Guard(N.Op))
                continue;
            if (Guards && !N.Inputs.empty())
            {
                auto Input = N.Inputs.front();
                auto Tag = IR.Nodes[Input].Fact.Tag;
                bool ExactContract = N.Op == K::GuardType && N.Fact.Tag != Bytecode::Kind::Dynamic &&
                                     N.Fact.Tag != Bytecode::Kind::Uninit &&
                                     IsLocalContract(*IR.Owner, static_cast<TypeId>(N.Key)) &&
                                     Implies(*IR.Owner, IR.Nodes[Input], N.Fact);
                if (ExactContract || (N.Op == K::GuardNumber && Tag == Bytecode::Kind::Number) ||
                    (N.Op == K::GuardBool && Tag == Bytecode::Kind::Bool) ||
                    (N.Op == K::GuardString && Tag == Bytecode::Kind::String) ||
                    (N.Op == K::GuardNonNull &&
                     (Tag == Bytecode::Kind::NonNullClass || Tag == Bytecode::Kind::NonNullContract)) ||
                    (N.Op == K::CheckValue && Bytecode::PlainValue(Tag)))
                {
                    R.Map[V] = Input;
                    Drop[V] = true;
                    continue;
                }
            }
            if (!Guards && !Memory &&
                (Ordered(N) || N.Op == K::Parameter || N.Op == K::EntrySlot || N.Op == K::Projection ||
                 N.Op == K::CatchSlot || N.Op == K::InlineArgument || N.Op == K::InlineLeave))
                continue;
            if (N.Effects & MayCall)
                continue;
            const auto InstCode = InstructionOf(IR, N).Code;
            const bool IsDynIndexOp = InstCode == Feather::Op::GetIndex ||
                                      InstCode == Feather::Op::GetIndexOffset ||
                                      InstCode == Feather::Op::SetIndex;
            if (N.Op == K::StoreArrayElem || N.Op == K::GuardCallable ||
                (DeoptFree && IsDynIndexOp &&
                 (N.Op == K::GuardShape || N.Op == K::F64ToI64Checked || N.Op == K::Unbox)))
                continue;
            auto Inputs = N.Inputs;
            if (Field(N.Op) || N.Op == K::LookupStringSlot || Guards)
                for (auto& A : Inputs)
                    A = Identity(IR, A);
            if (IsStore)
                Inputs.pop_back();
            auto Op = IsStore ? (N.Op == K::StoreSlot ? K::LoadSlot : K::LoadDynField) : N.Op;
            // 可复用的类型守卫必须跨帧且跨导入重绑定保持有效。
            if (N.Op == K::GuardType && !IsLocalContract(*IR.Owner, static_cast<TypeId>(N.Key)))
                continue;
            auto Binding = N.Key;
            if (N.Op == K::GuardShape)
            {
                const auto& Site = InstructionOf(IR, N);
                if (Site.Code == Feather::Op::GetField || Site.Code == Feather::Op::SetField)
                    Binding = Site.BC.C;
            }
            Key Signature{Op,
                          IsStore ? IR.Nodes[N.Inputs.back()].Type : N.Type,
                          Binding,
                          Inputs,
                          N.Guarded,
                          Memory ? Bytecode::Kind::Dynamic : N.Fact.Tag,
                          Memory ? 0 : N.Fact.Id,
                          Memory ? 0 : N.Fact.Application};
            auto& Candidates = Available[Signature];
            if (!IsStore)
                for (auto It = Candidates.rbegin(); It != Candidates.rend(); ++It)
                {
                    auto D = *It;
                    if (N.Op == K::GuardShape)
                    {
                        const auto& Prior = IR.Nodes[D];
                        const auto& PreviousSite = InstructionOf(IR, Prior);
                        const auto& Site = InstructionOf(IR, N);
                        // 读站点缓存与写站点缓存共享相同的字节偏移与原始类型契约；类对象写入仍需独立的写站点形状 PIC。
                        auto FieldSite = [](Feather::Op O)
                        {
                            return O == Op::GetField || O == Op::SetField;
                        };
                        bool ReadForStore = PreviousSite.Code == Op::GetField && Site.Code == Op::SetField &&
                                            PrimitiveStores.contains(V);
                        if ((FieldSite(PreviousSite.Code) || FieldSite(Site.Code)) &&
                            (PreviousSite.BC.C != Site.BC.C ||
                             (!ReadForStore && (PreviousSite.Code != Site.Code || Prior.Key != N.Key))))
                            continue;
                    }
                    if (N.Op == K::LookupStringSlot && S.Loc[D].Block != B)
                        continue;
                    if (!S.Before(D, V) ||
                        ((Memory || N.Op == K::GuardShape || N.Op == K::GuardType) && !S.Stable(D, V, N)))
                        continue;
                    auto Replacement = Store(IR.Nodes[D].Op) ? R.Get(IR.Nodes[D].Inputs.back()) : D;
                    if (IR.Nodes[Replacement].Type != N.Type)
                        continue;
                    if (N.Fact.Tag != Bytecode::Kind::Dynamic && N.Fact.Tag != Bytecode::Kind::Uninit &&
                        IR.Nodes[Replacement].Fact != N.Fact)
                        continue;
                    R.Map[V] = Replacement;
                    Drop[V] = true;
                    break;
                }
            if (!Drop[V])
                Candidates.push_back(V);
        }
    if (Guards)
        for (auto& N : IR.Nodes)
            if (N.Guarded && (N.Op == K::LoadDynField || N.Op == K::StoreDynField || N.Op == K::CheckStore))
                N.Binding = IR.Nodes[R.Get(N.Inputs.front())].Key;
    R.Apply(IR);
    RemoveNodes(IR, Drop);
}

// 循环不变量外提（LICM）：将循环不变的纯计算、稳定内存读取及可投机外提的 GuardNonNull/ResolveForeign 移至前置块。
void Hoist(FunctionIR& IR, IrOptimizationStats& Stats, bool DeoptFree = false)
{
    auto OriginalCount = IR.Blocks.size();
    auto Dom = Dominators(IR);
    for (BlockId Header = 0; Header < OriginalCount; ++Header)
    {
        std::set<BlockId> Loop{Header}, Outside;
        std::vector<BlockId> Work;
        for (auto P : IR.Blocks[Header].Pred)
        {
            if (Dom.Dominates(Header, P))
            {
                if (Loop.insert(P).second)
                    Work.push_back(P);
            }
            else
                Outside.insert(P);
        }
        if (Outside.empty() ||
            (Loop.size() == 1 && std::ranges::find(IR.Blocks[Header].Pred, Header) == IR.Blocks[Header].Pred.end()))
            continue;
        while (!Work.empty())
        {
            auto B = Work.back();
            Work.pop_back();
            for (auto P : IR.Blocks[B].Pred)
                if (Loop.insert(P).second)
                    Work.push_back(P);
        }
        if (Outside.size() > 1)
        {
            // 原生 OSR 循环入口会绕过源码前置块；在每条外部入边分别解析符号并通过循环头 Phi 传递。
            const auto& Pred = IR.Blocks[Header].Pred;
            if (IR.Blocks[Header].CatchPc != NoId || std::set<BlockId>(Pred.begin(), Pred.end()).size() != Pred.size())
                continue;
            for (auto B : Loop)
            {
                Values Code;
                for (auto V : IR.Blocks[B].Code)
                    if (IR.Nodes[V].Op == K::ResolveForeign || IR.Nodes[V].Op == K::ResolveScalar)
                        Code.push_back(V);
                for (auto V : Code)
                {
                    auto Target = IR.Nodes[V];
                    auto CanMove = [&](BlockId P)
                    {
                        auto& Edges = IR.Blocks[P].End.Edges;
                        auto E = std::ranges::find(Edges, Header, &Edge::To);
                        return E != Edges.end() && E->State != NoId &&
                               IR.States[E->State].Function == Target.Function &&
                               IR.States[E->State].Caller == IR.States[Target.State].Caller;
                    };
                    if (!std::ranges::all_of(Outside, CanMove))
                        continue;
                    for (auto P : IR.Blocks[Header].Pred)
                    {
                        for (auto& E : IR.Blocks[P].End.Edges)
                        {
                            if (E.To != Header)
                                continue;
                            if (!Outside.contains(P))
                            {
                                E.Args.push_back(V);
                                continue;
                            }
                            auto S = IR.States[E.State];
                            S.Stage = Phase::BeforeOp;
                            Target.State = StateId(IR.States.size());
                            Target.Pc = S.Pc;
                            Target.Speculative = true;
                            IR.States.push_back(std::move(S));
                            auto Id = ValueId(IR.Nodes.size());
                            IR.Nodes.push_back(Target);
                            E.Args.push_back(Id);
                            if (IR.Blocks[P].End.Edges.size() == 1)
                                IR.Blocks[P].Code.push_back(Id);
                            else
                            {
                                IrBlock Pad;
                                Pad.Code.push_back(Id);
                                Pad.End = {Exit::Jump, NoId, NoId, {E}};
                                E = {BlockId(IR.Blocks.size()), {}, E.State};
                                IR.Blocks.push_back(std::move(Pad));
                            }
                        }
                    }
                    std::erase(IR.Blocks[B].Code, V);
                    IR.Blocks[Header].Params.push_back(V);
                    IR.Nodes[V] = {K::Phi, Repr::Ptr, Target.Function, Target.Pc, {}, Target.Key};
                    ++Stats.GuardsHoisted;
                    RebuildLinks(IR);
                    Dom = Dominators(IR);
                    Outside.clear();
                    for (auto P : IR.Blocks[Header].Pred)
                        if (!Dom.Dominates(Header, P))
                            Outside.insert(P);
                }
            }
            continue;
        }
        auto Pre = *Outside.begin();
        auto Incoming = std::ranges::find(IR.Blocks[Pre].End.Edges, Header, &Edge::To);
        if (Incoming == IR.Blocks[Pre].End.Edges.end())
            continue;
        auto EntryState = Incoming->State;
        if (IR.Blocks[Pre].End.Edges.size() != 1)
        {
            auto Forward = *Incoming;
            Pre = static_cast<BlockId>(IR.Blocks.size());
            *Incoming = {Pre, {}, EntryState};
            IrBlock Pad;
            Pad.End = {Exit::Jump, NoId, NoId, {std::move(Forward)}};
            IR.Blocks.push_back(std::move(Pad));
            RebuildLinks(IR);
            Dom = Dominators(IR);
        }
        std::set<ValueId> Variant;
        for (auto B : Loop)
        {
            auto& C = IR.Blocks[B];
            Variant.insert(C.Params.begin(), C.Params.end());
            Variant.insert(C.Code.begin(), C.Code.end());
        }
        for (auto B : Loop)
        {
            auto& C = IR.Blocks[B];
            std::erase_if(C.Code,
                          [&](ValueId V)
                          {
                              auto& N = IR.Nodes[V];
                              if (std::ranges::any_of(N.Inputs, [&](auto A) { return Variant.contains(A); }))
                                  return false;
                              // 投机外提的守卫失败时仅物化循环入口状态，由原始字节码按正常顺序决定是否及何时抛出异常。
                              // 在 DeoptFree AOT 下 ResolveForeign / ResolveScalar 仅为纯表项加载（空指针由调用点慢路径兜底），可安全外提。
                              const bool SafeDeoptFreeHoist =
                                  N.Op == K::ResolveForeign || N.Op == K::ResolveScalar;
                              if ((!DeoptFree || SafeDeoptFreeHoist) &&
                                  (N.Op == K::GuardNonNull || N.Op == K::ResolveForeign || N.Op == K::ResolveScalar) &&
                                  !N.Speculative && EntryState != NoId && C.Exceptions.empty())
                              {
                                  auto S = IR.States[EntryState];
                                  if (S.Function != N.Function || S.Caller != IR.States[N.State].Caller)
                                      return false;
                                  S.Stage = Phase::BeforeOp;
                                  N.Pc = S.Pc;
                                  N.State = static_cast<StateId>(IR.States.size());
                                  IR.States.push_back(std::move(S));
                                  N.Speculative = true;
                                  N.Effects = MayDeopt;
                                  ++Stats.GuardsHoisted;
                              }
                              else if (N.Effects || N.State != NoId || N.Committed != NoId || N.Op == K::Projection ||
                                       N.Op == K::CatchSlot || N.Op == K::HomeLoad || N.Op == K::InlineArgument ||
                                       N.Op == K::InlineLeave)
                                  return false;
                              if (N.Memory != Address::None)
                                  for (auto L : Loop)
                                      for (auto W : IR.Blocks[L].Code)
                                          if (Invalidates(IR, IR.Nodes[W], N))
                                              return false;
                              Stats.LoadsHoisted += N.Memory != Address::None;
                              Variant.erase(V);
                              IR.Blocks[Pre].Code.push_back(V);
                              return true;
                          });
        }
    }
    RebuildLinks(IR);
}

// 规范化装箱/拆箱配对（Unbox(Box(x)) -> x），并将 FrameState 中仅用于恢复的 Box 替换为底层标量配方。
void Canonicalize(FunctionIR& IR)
{
    Renames R(IR.Nodes.size());
    for (auto& B : IR.Blocks)
        for (auto V : B.Code)
        {
            auto& N = IR.Nodes[V];
            if (N.Op == K::Unbox)
            {
                auto& Box = IR.Nodes[N.Inputs[0]];
                // 所有 Feather F64 生产者均保证产出规范化 NaN，可直接抵消 Box/Unbox；严禁对浮点做代数化简。
                if (Box.Op == K::Box && IR.Nodes[Box.Inputs[0]].Type == N.Type)
                    R.Map[V] = Box.Inputs[0];
            }
        }
    R.Apply(IR);
    SimplifyPhis(IR);
    // FrameState 以值的底层 Repr 作为物化配方；Box 是纯操作，标量无需在发布帧前占用 GC 根槽。
    auto Scalar = [&](ValueId V)
    {
        const auto& N = IR.Nodes[V];
        return N.Op == K::Box ? N.Inputs.front() : V;
    };
    for (auto& S : IR.States)
    {
        for (auto& Slot : S.Slots)
            if (!Slot.Home)
                Slot.Value = Scalar(Slot.Value);
        for (auto& V : S.Arguments)
            V = Scalar(V);
    }
}

ValueId AddNode(FunctionIR& IR, BlockId B, IrNode N, bool AtEntry = false)
{
    auto Id = static_cast<ValueId>(IR.Nodes.size());
    IR.Nodes.push_back(std::move(N));
    auto& Code = IR.Blocks[B].Code;
    if (AtEntry)
        Code.insert(Code.begin(), Id);
    else
        Code.push_back(Id);
    return Id;
}

std::optional<double> FloatLiteral(const FunctionIR& IR, ValueId V)
{
    const auto& N = IR.Nodes[V];
    if (N.Op == K::Constant && N.Type == Repr::F64)
        return std::bit_cast<double>(N.Key);
    return {};
}

constexpr int64_t MaxExact = INT64_C(1) << 53;

struct IntegerRange
{
    int64_t Min, Max;
};

using IntegerRanges = std::map<ValueId, IntegerRange>;

ValueId GuardInteger(FunctionIR& IR, BlockId Pre, const Edge& E, ValueId Input, IntegerRange Range)
{
    auto State = IR.States.at(E.State);
    State.Stage = Phase::BeforeOp;
    auto Lower = AddNode(IR, Pre, {K::Constant, Repr::I64, State.Function, State.Pc, {}, uint64_t(Range.Min)});
    IrNode Check{K::CounterStart, Repr::I64, State.Function, State.Pc, {Input, Lower}, uint64_t(Range.Max)};
    Check.State = static_cast<StateId>(IR.States.size());
    Check.Effects = MayDeopt;
    IR.States.push_back(std::move(State));
    return AddNode(IR, Pre, std::move(Check));
}

// 底部条件检测循环的精确整数计数器降级：非负精确入口与有限常量上界保证迭代不会溢出或出现 -0，
// 将浮点自增 Phi 改写为 I64 归纳变量并返回其精确整数区间。
IntegerRanges LowerCounters(FunctionIR& IR, IrOptimizationStats& Stats, bool DeoptFree = false)
{
    IntegerRanges Exact;
    Scope S(IR);
    for (BlockId H = 0; H < IR.Blocks.size(); ++H)
    {
        auto& Header = IR.Blocks[H];
        BlockId Latch = NoId;
        std::vector<BlockId> Outside;
        for (auto Pred : Header.Pred)
        {
            if (!S.Dom.Dominates(H, Pred))
                Outside.push_back(Pred);
            else if (Latch == NoId)
                Latch = Pred;
            else
            {
                Latch = NoId;
                break;
            }
        }
        if (Latch == NoId || Outside.empty())
            continue;
        auto& End = IR.Blocks[Latch].End;
        if (End.Kind != Exit::CondBranch || End.Edges[1].To != H || End.Edges[0].To == H)
            continue;
        auto Test = IR.Nodes[End.Input];
        if (Test.Op != K::F64Cmp || Test.Key != unsigned(Op::Less))
            continue;
        auto Limit = FloatLiteral(IR, Test.Inputs[1]);
        if (!Limit || !std::isfinite(*Limit) || *Limit > 9007199254740991.0)
            continue;
        auto NextId = Test.Inputs[0];
        auto Next = IR.Nodes[NextId];
        if (Next.Op != K::F64Bin || Next.Key != unsigned(Op::Add))
            continue;
        auto Step = FloatLiteral(IR, Next.Inputs[1]);
        if (!Step || !(*Step >= 1 && *Step < MaxExact) || std::floor(*Step) != *Step ||
            std::ceil(*Limit) > MaxExact - int64_t(*Step))
            continue;
        auto Input = IR.Nodes[Next.Inputs[0]];
        if (Input.Op != K::Unbox)
            continue;
        auto P = std::ranges::find(Header.Params, Input.Inputs[0]);
        if (P == Header.Params.end())
            continue;
        auto Col = static_cast<unsigned>(P - Header.Params.begin());
        auto Back = IR.Nodes[End.Edges[1].Args[Col]];
        if (Back.Op != K::Box || Back.Inputs[0] != NextId)
            continue;
        bool Valid = true;
        int64_t MinStart = MaxExact, MaxStart = 0;
        for (auto Pre : Outside)
        {
            auto E = std::ranges::find(IR.Blocks[Pre].End.Edges, H, &Edge::To);
            const auto& Initial = IR.Nodes[E->Args[Col]];
            if (Initial.Op == K::EntrySlot && E->State != NoId && !DeoptFree)
                continue;
            auto Start = Initial.Op == K::Box ? FloatLiteral(IR, Initial.Inputs[0]) : std::nullopt;
            if (!Start || !std::isfinite(*Start) || std::signbit(*Start) || std::floor(*Start) != *Start ||
                *Start > MaxExact - int64_t(*Step))
            {
                Valid = false;
                break;
            }
            MinStart = std::min(MinStart, int64_t(*Start));
            MaxStart = std::max(MaxStart, int64_t(*Start));
        }
        if (!Valid || MinStart == MaxExact)
            continue;
        IntegerRange Range{MinStart, std::max(MaxStart, int64_t(std::max(0., std::ceil(*Limit) - 1.0)))};
        auto Phi = *P;
        auto Src = IR.Nodes[Phi];
        for (auto Pre : Outside)
        {
            auto E = std::ranges::find(IR.Blocks[Pre].End.Edges, H, &Edge::To);
            auto V = E->Args[Col];
            const auto Initial = IR.Nodes[V];
            if (Initial.Op == K::EntrySlot)
            {
                E->Args[Col] = GuardInteger(IR, Pre, *E, V, Range);
            }
            else
            {
                auto Start = FloatLiteral(IR, Initial.Inputs[0]).value();
                E->Args[Col] = AddNode(IR, Pre, {K::Constant, Repr::I64, Src.Function, Src.Pc, {}, uint64_t(Start)});
            }
        }
        auto Stride = AddNode(IR, H, {K::Constant, Repr::I64, Src.Function, Src.Pc, {}, uint64_t(*Step)}, true);
        // Keep the original ValueId for boxed uses and all frame snapshots.
        *P = static_cast<ValueId>(IR.Nodes.size());
        auto Integer = *P;
        IR.Nodes.push_back({K::Phi, Repr::I64, Src.Function, Src.Pc});
        auto AsFloat = AddNode(
            IR, H, {K::I64ToF64, Repr::F64, Src.Function, Src.Pc, {Integer}, 0, {Bytecode::Kind::Number}}, true);
        IR.Nodes[Phi] = {
            K::Box, Repr::Boxed, Src.Function, Src.Pc, {AsFloat}, unsigned(Repr::F64), {Bytecode::Kind::Number}};
        IR.Nodes[Phi].CanonicalNaN = true;
        Header.Code.insert(Header.Code.begin() + 1, Phi);
        auto& Code = IR.Blocks[S.Loc[NextId].Block].Code;
        auto Increment = static_cast<ValueId>(IR.Nodes.size());
        IR.Nodes.push_back({K::I64Bin, Repr::I64, Next.Function, Next.Pc, {Integer, Stride}, unsigned(Op::Add)});
        Code.insert(std::ranges::find(Code, NextId), Increment);
        IR.Nodes[NextId] = {K::I64ToF64, Repr::F64, Next.Function, Next.Pc, {Increment}, 0, {Bytecode::Kind::Number}};
        End.Edges[1].Args[Col] = Increment;
        ++Stats.IntegerCounters;
        Exact[Integer] = Range;
        Exact[Increment] = {Range.Min + int64_t(*Step), Range.Max + int64_t(*Step)};
    }
    return Exact;
}

// 通过不动点传播在块参数环上推断纯数值 Phi，将装箱 Phi 降级为 F64 Phi 并在块首保留 Box 供装箱消费方使用。
void FloatPhis(FunctionIR& IR)
{
    using IncomingEdge = std::pair<BlockId, Edge*>;
    std::vector<std::vector<IncomingEdge>> Incoming(IR.Blocks.size());
    std::vector<Values> Users(IR.Nodes.size());
    std::vector<bool> Numeric(IR.Nodes.size());
    Values Unknown;
    for (auto& B : IR.Blocks)
        for (auto P : B.Params)
            Numeric[P] = IR.Nodes[P].Type == Repr::Boxed;
    for (BlockId B = 0; B < IR.Blocks.size(); ++B)
        for (auto& E : IR.Blocks[B].End.Edges)
        {
            Incoming[E.To].emplace_back(B, &E);
            for (size_t J = 0; J < E.Args.size(); ++J)
            {
                auto P = IR.Blocks[E.To].Params[J], V = E.Args[J];
                if (!Numeric[P] || IR.Nodes[V].Fact.Tag == Bytecode::Kind::Number)
                    continue;
                if (IR.Nodes[V].Op == K::Phi && IR.Nodes[V].Type == Repr::Boxed)
                    Users[V].push_back(P);
                else
                    Unknown.push_back(P);
            }
        }
    while (!Unknown.empty())
    {
        auto P = Unknown.back();
        Unknown.pop_back();
        if (!Numeric[P])
            continue;
        Numeric[P] = false;
        Unknown.insert(Unknown.end(), Users[P].begin(), Users[P].end());
    }
    const Bytecode::Fact Number{Bytecode::Kind::Number};
    const auto OriginalCount = IR.Nodes.size();
    Values Scalar(OriginalCount, NoId);
    for (auto& B : IR.Blocks)
        for (auto& P : B.Params)
        {
            if (!Numeric[P])
                continue;
            auto N = IR.Nodes[P];
            auto V = static_cast<ValueId>(IR.Nodes.size());
            IR.Nodes.push_back({K::Phi, Repr::F64, N.Function, N.Pc, {}, N.Key, Number});
            IR.Nodes[P] = {K::Box, Repr::Boxed, N.Function, N.Pc, {V}, unsigned(Repr::F64), Number};
            IR.Nodes[P].CanonicalNaN = true;
            B.Code.insert(B.Code.begin(), P);
            Scalar[P] = V;
            P = V;
        }
    for (BlockId B = 0; B < IR.Blocks.size(); ++B)
        for (auto [Pred, E] : Incoming[B])
            for (size_t J = 0; J < E->Args.size(); ++J)
            {
                auto P = IR.Blocks[B].Params[J];
                if (P < OriginalCount)
                    continue; // An unchanged parameter has its original edge representation.
                auto& V = E->Args[J];
                if (Scalar[V] != NoId)
                    V = Scalar[V];
                else if (IR.Nodes[V].Op == K::Box)
                    V = IR.Nodes[V].Inputs.front();
                else
                {
                    auto N = IR.Nodes[P];
                    V = AddNode(IR, Pred, {K::Unbox, Repr::F64, N.Function, N.Pc, {V}, 0, Number});
                }
            }
}

// 对仅被 FrameState 恢复引用、在部分边为 F64 且其余边为 Null/Absent 的块参数，
// 拆分为非装箱 F64 Phi 与布尔存在性掩码（Present），推迟装箱至真正去优化时。
void LowerRecoveryPhis(FunctionIR& IR)
{
    std::vector<bool> Executed(IR.Nodes.size());
    std::vector<std::vector<std::pair<BlockId, Edge*>>> Incoming(IR.Blocks.size());
    for (auto& N : IR.Nodes)
        for (auto V : N.Inputs)
            Executed[V] = true;
    for (BlockId B = 0; B < IR.Blocks.size(); ++B)
    {
        auto& T = IR.Blocks[B].End;
        if (T.Input != NoId)
            Executed[T.Input] = true;
        for (auto& E : T.Edges)
        {
            Incoming[E.To].emplace_back(B, &E);
            for (auto V : E.Args)
                Executed[V] = true;
        }
    }
    std::vector<ValueId> Presence(IR.Nodes.size(), NoId);
    for (auto& S : IR.States)
        for (auto V : S.Arguments)
            Executed[V] = true;
    for (BlockId B = 0; B < IR.Blocks.size(); ++B)
    {
        auto& Params = IR.Blocks[B].Params;
        std::map<std::vector<bool>, ValueId> Masks;
        auto Count = Params.size();
        for (unsigned J = 0; J < Count; ++J)
        {
            auto Phi = Params[J];
            auto N = IR.Nodes[Phi];
            if (Executed[Phi] || N.Type != Repr::Boxed)
                continue;
            std::vector<bool> Mask;
            for (auto [Pred, E] : Incoming[B])
            {
                auto& Arg = IR.Nodes[E->Args[J]];
                bool Number = Arg.Op == K::Box && IR.Nodes[Arg.Inputs[0]].Type == Repr::F64;
                if (!Number && Arg.Op != K::Null && Arg.Op != K::Absent)
                    break;
                Mask.push_back(Number);
            }
            if (Mask.size() != Incoming[B].size() || std::ranges::find(Mask, true) == Mask.end())
                continue;
            bool Optional = std::ranges::find(Mask, false) != Mask.end();
            bool NewMask = Optional && !Masks.contains(Mask);
            if (NewMask)
            {
                Masks[Mask] = static_cast<ValueId>(IR.Nodes.size());
                Params.push_back(Masks[Mask]);
                IR.Nodes.push_back({K::Phi, Repr::Bool, N.Function, N.Pc, {}, 0, {Bytecode::Kind::Bool}});
            }
            IR.Nodes[Phi].Type = Repr::F64;
            IR.Nodes[Phi].Fact = {Bytecode::Kind::Number};
            if (Optional)
                Presence[Phi] = Masks.at(Mask);
            for (unsigned I = 0; I < Mask.size(); ++I)
            {
                auto [Pred, E] = Incoming[B][I];
                E->Args[J] = Mask[I]
                                 ? IR.Nodes[E->Args[J]].Inputs[0]
                                 : AddNode(IR, Pred,
                                           {K::Constant, Repr::F64, N.Function, N.Pc, {}, 0, {Bytecode::Kind::Number}});
                if (NewMask)
                    E->Args.push_back(AddNode(
                        IR, Pred,
                        {K::Constant, Repr::Bool, N.Function, N.Pc, {}, uint64_t(Mask[I]), {Bytecode::Kind::Bool}}));
            }
        }
    }
    for (auto& S : IR.States)
        for (auto& Slot : S.Slots)
            if (!Slot.Home)
                Slot.Present = Presence[Slot.Value];
}

// 前向声明：为单入口自然循环生成无去优化快/慢双版本（定义位于 GuardIndexWindows 之前）。
struct VersionedLoop
{
    std::map<BlockId, BlockId> Blocks;
    std::map<ValueId, ValueId> Values;
};
std::optional<VersionedLoop> VersionLoop(FunctionIR& IR, BlockId Pre, BlockId Header,
                                         const std::set<BlockId>& LoopBlocks, const Values& Conds);

// 顶部检测仿射循环的整数化降级：允许运行时初值、上界与正不变步长，入口处通过 CounterStart
// 限制在 binary64 精确整数范围的一半以内，确保末次加法仍精确；同时识别单步次级游标。
void LowerAffineLoops(FunctionIR& IR, IntegerRanges& Exact, IrOptimizationStats& Stats, bool DeoptFree = false)
{
    constexpr int64_t Half = MaxExact / 2 - 1;
    Scope S(IR);
    const BlockId OriginalBlocks = static_cast<BlockId>(IR.Blocks.size());
    for (BlockId H = 0; H < OriginalBlocks; ++H)
    {
        auto& Header = IR.Blocks[H];
        if (Header.End.Kind != Exit::CondBranch || Header.Pred.size() != 2)
            continue;
        auto TestId = Header.End.Input;
        const auto Test = IR.Nodes[TestId];
        if (Test.Op != K::F64Cmp || S.Loc[TestId].Block != H ||
            (Test.Key != unsigned(Op::Less) && Test.Key != unsigned(Op::LessEqual)))
            continue;
        auto Pre = Header.Pred[0], Latch = Header.Pred[1];
        if (S.Dom.Dominates(H, Pre))
            std::swap(Pre, Latch);
        if (S.Dom.Dominates(H, Pre) || !S.Dom.Dominates(H, Latch) || IR.Blocks[Pre].End.Edges.size() != 1 ||
            IR.Blocks[Latch].End.Edges.size() != 1)
            continue;
        auto& Entry = IR.Blocks[Pre].End.Edges[0];
        auto& Back = IR.Blocks[Latch].End.Edges[0];
        auto Body = Header.End.Edges[1].To;
        if (Entry.State == NoId || Entry.To != H || Back.To != H || IR.Blocks[Body].Pred.size() != 1 ||
            !S.Dom.Dominates(Body, Latch))
            continue;
        auto Counter = Test.Inputs[0], Limit = Test.Inputs[1];
        auto P = std::ranges::find(Header.Params, Counter);
        if (P == Header.Params.end())
            continue;
        auto Col = size_t(P - Header.Params.begin());
        const auto Next = IR.Nodes[Back.Args[Col]];
        if (Next.Op != K::F64Bin || Next.Key != unsigned(Op::Add) || Next.Inputs[0] != Counter ||
            !S.Dom.Dominates(Body, S.Loc[Back.Args[Col]].Block))
            continue;
        auto Step = Next.Inputs[1];
        auto ExactNonNeg = [&](ValueId V) -> ValueId
        {
            const auto& N = IR.Nodes[V];
            if (N.Op == K::I64ToF64 && !N.Inputs.empty())
            {
                auto InOp = IR.Nodes[N.Inputs[0]].Op;
                if (InOp == K::LoadArrayLen || InOp == K::StringLength || InOp == K::BufferLength)
                    return N.Inputs[0];
            }
            if (N.Op == K::ByteToF64 && !N.Inputs.empty())
                return N.Inputs[0];
            return NoId;
        };
        auto StaticExact = [&](ValueId V, int64_t Min) -> bool
        {
            if (auto K = FloatLiteral(IR, V))
                return !std::signbit(*K) && *K >= Min && *K <= Half && std::floor(*K) == *K;
            return Min == 0 && ExactNonNeg(V) != NoId && V < S.Loc.size() && S.Dom.Dominates(S.Loc[V].Block, Pre) &&
                   IR.Blocks[S.Loc[V].Block].Exceptions.empty();
        };
        auto Invariant = [&](ValueId V, int64_t Min)
        {
            if (auto K = FloatLiteral(IR, V))
                return !std::signbit(*K) && *K >= Min && *K <= Half && std::floor(*K) == *K;
            return V < S.Loc.size() && S.Dom.Dominates(S.Loc[V].Block, Pre) &&
                   IR.Blocks[S.Loc[V].Block].Exceptions.empty();
        };
        if (!Invariant(Step, 1) || !Invariant(Limit, 0) || !Invariant(Entry.Args[Col], 0))
            continue;
        if (DeoptFree && (!StaticExact(Step, 1) || !StaticExact(Limit, 0) || !StaticExact(Entry.Args[Col], 0)))
        {
            // 收集自然循环体并收集可整数化的游标列。
            std::set<BlockId> LoopBlocks{H};
            std::vector<BlockId> Work{Latch};
            while (!Work.empty())
            {
                auto Cur = Work.back();
                Work.pop_back();
                if (!LoopBlocks.insert(Cur).second)
                    continue;
                for (auto Pred : IR.Blocks[Cur].Pred)
                    Work.push_back(Pred);
            }
            if (LoopBlocks.size() > 24)
                continue;
            const auto Unit = FloatLiteral(IR, Step) == 1.0;
            struct CursorPlan
            {
                size_t Col;
                std::map<ValueId, bool> Family;
            };
            std::vector<CursorPlan> Plans;
            for (size_t J = 0; J < Header.Params.size(); ++J)
            {
                auto Phi = Header.Params[J];
                if (IR.Nodes[Phi].Type != Repr::F64 || (J != Col && !Unit) || !Invariant(Entry.Args[J], 0))
                    continue;
                std::map<ValueId, bool> Family;
                std::map<std::pair<ValueId, bool>, bool> Proved;
                auto Trace = [&](auto& Self, ValueId V, bool CanAdd) -> bool
                {
                    if (V == Phi)
                        return true;
                    if (V >= S.Loc.size() || !S.Dom.Dominates(Body, S.Loc[V].Block))
                        return false;
                    auto [Proof, New] = Proved.try_emplace({V, CanAdd}, false);
                    if (!New)
                        return Proof->second;
                    const auto& N = IR.Nodes[V];
                    if (N.Op == K::F64Bin && N.Key == unsigned(Op::Add) && CanAdd &&
                        (J == Col ? N.Inputs[1] == Step : FloatLiteral(IR, N.Inputs[1]) == 1.0))
                    {
                        if (!Self(Self, N.Inputs[0], false))
                            return false;
                        Family[V] = true;
                        Proof->second = true;
                        return true;
                    }
                    if (N.Op != K::Phi)
                        return false;
                    const auto& Blk = IR.Blocks[S.Loc[V].Block];
                    auto Idx = std::ranges::find(Blk.Params, V) - Blk.Params.begin();
                    for (auto Pred : Blk.Pred)
                        for (const auto& E : IR.Blocks[Pred].End.Edges)
                            if (E.To == S.Loc[V].Block && !Self(Self, E.Args[Idx], CanAdd))
                                return false;
                    Family[V] = false;
                    Proof->second = true;
                    return true;
                };
                if (!Trace(Trace, Back.Args[J], true) || Family.empty())
                    continue;
                Family[Phi] = false;
                Plans.push_back({J, std::move(Family)});
            }
            if (std::ranges::none_of(Plans, [&](const auto& P) { return P.Col == Col; }))
                continue;
            // 在 Pre 中发射非去优化 CounterStart 与下界检查。
            auto State = IR.States[Entry.State];
            Values Conds;
            auto CheckAtEntry = [&](ValueId V, int64_t Min) -> ValueId
            {
                if (auto Number = FloatLiteral(IR, V))
                    return AddNode(IR, Pre, {K::Constant, Repr::I64, Test.Function, Test.Pc, {}, uint64_t(*Number)});
                if (Min == 0)
                    if (auto E = ExactNonNeg(V); E != NoId)
                        return E;
                auto Low = AddNode(IR, Pre, {K::Constant, Repr::I64, State.Function, State.Pc, {}, uint64_t(Min)});
                auto CntState = State;
                CntState.Stage = Phase::BeforeOp;
                IrNode Cnt{K::CounterStart, Repr::I64, State.Function, State.Pc, {V, Low}, uint64_t(Half)};
                Cnt.State = static_cast<StateId>(IR.States.size());
                IR.States.push_back(std::move(CntState));
                Cnt.Effects = MayDeopt;
                Cnt.Speculative = false;
                auto Id = AddNode(IR, Pre, std::move(Cnt));
                auto Ok = AddNode(IR, Pre,
                                  {K::I64Cmp, Repr::Bool, State.Function, State.Pc, {Low, Id}, unsigned(Op::LessEqual)});
                Conds.push_back(Ok);
                return Id;
            };
            auto Stride = CheckAtEntry(Step, 1);
            auto Bound = CheckAtEntry(Limit, 0);
            Values EntryArgsCopy = Entry.Args;
            std::vector<ValueId> Seeds;
            Seeds.reserve(Plans.size());
            for (const auto& Plan : Plans)
                Seeds.push_back(CheckAtEntry(EntryArgsCopy[Plan.Col], 0));
            auto Ver = VersionLoop(IR, Pre, H, LoopBlocks, Conds);
            if (!Ver)
                continue;
            // 找到连向快速循环入口的唯一非循环内前驱边。
            std::set<BlockId> FastBlocks;
            for (auto [OrigB, FastB] : Ver->Blocks)
                FastBlocks.insert(FastB);
            BlockId FastH = Ver->Blocks.at(H);
            Edge* FastEntry = nullptr;
            for (auto Pred : IR.Blocks[FastH].Pred)
                if (!FastBlocks.contains(Pred))
                    for (auto& E : IR.Blocks[Pred].End.Edges)
                        if (E.To == FastH)
                            FastEntry = &E;
            if (!FastEntry)
                continue;
            for (size_t Pi = 0; Pi < Plans.size(); ++Pi)
            {
                const auto& Plan = Plans[Pi];
                std::map<ValueId, ValueId> Integer;
                for (auto [OrigV, Add] : Plan.Family)
                {
                    auto FastV = Ver->Values.at(OrigV);
                    auto N = IR.Nodes[FastV];
                    Integer[FastV] = static_cast<ValueId>(IR.Nodes.size());
                    IR.Nodes.push_back({Add ? K::I64Bin : K::Phi, Repr::I64, N.Function, N.Pc});
                    Exact[Integer[FastV]] = {0, MaxExact};
                }
                auto Seed = Seeds[Pi];
                for (auto [OrigV, Add] : Plan.Family)
                {
                    auto FastV = Ver->Values.at(OrigV);
                    auto Id = Integer.at(FastV);
                    BlockId BlkId = Ver->Blocks.at(S.Loc[OrigV].Block);
                    auto& Blk = IR.Blocks[BlkId];
                    auto N = IR.Nodes[FastV];
                    if (Add)
                    {
                        IR.Nodes[Id].Inputs = {Integer.at(N.Inputs[0]), Stride};
                        IR.Nodes[Id].Key = unsigned(Op::Add);
                        Blk.Code.insert(std::ranges::find(Blk.Code, FastV), Id);
                    }
                    else
                    {
                        auto Param = std::ranges::find(Blk.Params, FastV);
                        auto Index = Param - Blk.Params.begin();
                        *Param = Id;
                        for (auto Pred : Blk.Pred)
                            for (auto& E : IR.Blocks[Pred].End.Edges)
                                if (E.To == BlkId)
                                    E.Args[Index] = &E == FastEntry ? Seed : Integer.at(E.Args[Index]);
                        Blk.Code.insert(Blk.Code.begin(), FastV);
                    }
                    IR.Nodes[FastV] = {K::I64ToF64, Repr::F64, N.Function, N.Pc, {Id}, 0, {Bytecode::Kind::Number}};
                }
                if (Plan.Col == Col)
                {
                    auto FastTest = Ver->Values.at(TestId);
                    auto& Compare = IR.Nodes[FastTest];
                    Compare.Op = K::I64Cmp;
                    Compare.Inputs = {Integer.at(Ver->Values.at(Counter)), Bound};
                }
                ++Stats.IntegerCounters;
            }
            S.Refresh();
            continue;
        }
        auto AtEntry = [&](ValueId V, int64_t Min)
        {
            if (auto Number = FloatLiteral(IR, V))
                return AddNode(IR, Pre, {K::Constant, Repr::I64, Test.Function, Test.Pc, {}, uint64_t(*Number)});
            if (DeoptFree)
                return ExactNonNeg(V);
            return GuardInteger(IR, Pre, Entry, V, {Min, Half});
        };
        auto Stride = AtEntry(Step, 1), Bound = AtEntry(Limit, 0), Initial = AtEntry(Entry.Args[Col], 0);
        const auto Unit = FloatLiteral(IR, Step) == 1.0;
        // A secondary cursor can advance by one on either arm, at most once
        // per iteration of the controlling unit-stride loop.
        for (size_t J = 0; J < Header.Params.size(); ++J)
        {
            auto Phi = Header.Params[J];
            if (IR.Nodes[Phi].Type != Repr::F64 || (J != Col && !Unit) ||
                !(DeoptFree ? StaticExact(Entry.Args[J], 0) : Invariant(Entry.Args[J], 0)))
                continue;
            std::map<ValueId, bool> Family;
            std::map<std::pair<ValueId, bool>, bool> Proved;
            auto Trace = [&](auto& Self, ValueId V, bool CanAdd) -> bool
            {
                if (V == Phi)
                    return true;
                if (V >= S.Loc.size() || !S.Dom.Dominates(Body, S.Loc[V].Block))
                    return false;
                auto [Proof, New] = Proved.try_emplace({V, CanAdd}, false);
                if (!New)
                    return Proof->second;
                const auto& N = IR.Nodes[V];
                if (N.Op == K::F64Bin && N.Key == unsigned(Op::Add) && CanAdd &&
                    (J == Col ? N.Inputs[1] == Step : FloatLiteral(IR, N.Inputs[1]) == 1.0))
                {
                    if (!Self(Self, N.Inputs[0], false))
                        return false;
                    Family[V] = true;
                    Proof->second = true;
                    return true;
                }
                if (N.Op != K::Phi || N.Type != Repr::F64)
                    return false;
                auto B = S.Loc[V].Block;
                const auto& Block = IR.Blocks[B];
                auto Pos = std::ranges::find(Block.Params, V) - Block.Params.begin();
                // Only acyclic joins dominated by the body entry participate.
                for (auto Pred : Block.Pred)
                {
                    if (S.Dom.Dominates(B, Pred))
                        return false;
                    for (auto& E : IR.Blocks[Pred].End.Edges)
                        if (E.To == B && !Self(Self, E.Args[Pos], CanAdd))
                            return false;
                }
                Family[V] = false;
                Proof->second = true;
                return true;
            };
            if (!Trace(Trace, Back.Args[J], true) || Family.empty())
                continue;
            Family[Phi] = false;
            std::map<ValueId, ValueId> Integer;
            for (auto [V, Add] : Family)
            {
                auto N = IR.Nodes[V];
                Integer[V] = static_cast<ValueId>(IR.Nodes.size());
                IR.Nodes.push_back({Add ? K::I64Bin : K::Phi, Repr::I64, N.Function, N.Pc});
                auto Upper = MaxExact;
                if (J == Col)
                {
                    auto Seed = FloatLiteral(IR, Entry.Args[J]);
                    auto Bound = FloatLiteral(IR, Limit);
                    auto Stride = FloatLiteral(IR, Step);
                    if (Seed && Bound && Stride)
                        Upper = std::max(int64_t(*Seed), int64_t(*Bound) + int64_t(*Stride));
                }
                Exact[Integer[V]] = {0, Upper};
            }
            auto Seed = J == Col ? Initial : AtEntry(Entry.Args[J], 0);
            for (auto [V, Add] : Family)
            {
                auto Id = Integer.at(V);
                auto& Block = IR.Blocks[S.Loc[V].Block];
                auto N = IR.Nodes[V];
                if (Add)
                {
                    IR.Nodes[Id].Inputs = {Integer.at(N.Inputs[0]), Stride};
                    IR.Nodes[Id].Key = unsigned(Op::Add);
                    Block.Code.insert(std::ranges::find(Block.Code, V), Id);
                }
                else
                {
                    auto Param = std::ranges::find(Block.Params, V);
                    auto Index = Param - Block.Params.begin();
                    *Param = Id;
                    for (auto Pred : Block.Pred)
                        for (auto& E : IR.Blocks[Pred].End.Edges)
                            if (E.To == S.Loc[V].Block)
                                E.Args[Index] = &E == &Entry ? Seed : Integer.at(E.Args[Index]);
                    Block.Code.insert(Block.Code.begin(), V);
                }
                IR.Nodes[V] = {K::I64ToF64, Repr::F64, N.Function, N.Pc, {Id}, 0, {Bytecode::Kind::Number}};
            }
            if (J == Col)
            {
                auto& Compare = IR.Nodes[TestId];
                Compare.Op = K::I64Cmp;
                Compare.Inputs = {Integer.at(Phi), Bound};
            }
            ++Stats.IntegerCounters;
        }
    }
}

// 化简 ToIntegerBits（折叠常量或直接穿透精确整数/32 位位运算结果）并记录字节与位掩码的精确区间。
void SimplifyBitwise(FunctionIR& IR, IntegerRanges& Exact)
{
    Renames R(IR.Nodes.size());
    for (auto& Block : IR.Blocks)
    {
        for (auto V : Block.Code)
        {
            auto& N = IR.Nodes[V];
            if (N.Op == K::ToIntegerBits)
            {
                auto Input = N.Inputs.front();
                const auto& Source = IR.Nodes[Input];
                if (auto Literal = FloatLiteral(IR, Input))
                {
                    N = {K::Constant, Repr::I64, N.Function, N.Pc, {}, IntegerBits(*Literal)};
                }
                else if (Source.Op == K::ByteToF64 || Source.Op == K::I64ToF64)
                {
                    auto Id = Source.Inputs[0];
                    const auto& Producer = IR.Nodes[Id];
                    bool Signed32 = Producer.Op == K::I64Bin && Producer.Key >= unsigned(Op::BitAnd) &&
                                    Producer.Key <= unsigned(Op::ShiftRight);
                    if (Source.Op == K::ByteToF64 || Signed32 || Exact.contains(Id))
                        R.Map[V] = Id;
                }
            }
            else if (N.Op == K::ByteToF64)
            {
                Exact[N.Inputs[0]] = {0, 255};
            }
            else if (N.Op == K::I64Bin && N.Key == unsigned(Op::BitAnd))
            {
                for (auto Id : N.Inputs)
                {
                    const auto& Mask = IR.Nodes[Id];
                    if (Mask.Op == K::Constant && Mask.Key <= INT32_MAX)
                        Exact[V] = {0, int64_t(Mask.Key)};
                }
            }
        }
    }
    R.Apply(IR);
}

void LowerIntegerCompare(FunctionIR& IR, ValueId V, const IntegerRanges& Exact, Values& Code)
{
    const auto N = IR.Nodes[V];
    ValueId Inputs[2] = {NoId, NoId};
    bool BothExact = true, Interior = false;
    for (unsigned J = 0; J < 2; ++J)
    {
        const auto& A = IR.Nodes[N.Inputs[J]];
        if (A.Op == K::I64ToF64 || A.Op == K::ByteToF64)
        {
            Inputs[J] = A.Inputs[0];
            auto It = Exact.find(Inputs[J]);
            if (It == Exact.end())
                BothExact = false;
            else if (It->second.Min > -MaxExact && It->second.Max < MaxExact)
                Interior = true;
        }
        else
        {
            auto C = FloatLiteral(IR, N.Inputs[J]);
            if (!C || !(std::abs(*C) <= MaxExact && std::trunc(*C) == *C))
                return;
            Interior |= std::abs(*C) < MaxExact;
        }
    }
    // 任意有符号 I64 舍入为 binary64 时不会跨越严格位于 (-2^53, 2^53) 内的整数；边界端点处需两端均精确。
    if (!BothExact && !Interior)
        return;
    for (unsigned J = 0; J < 2; ++J)
    {
        if (Inputs[J] != NoId)
            continue;
        auto Literal = int64_t(*FloatLiteral(IR, N.Inputs[J]));
        Inputs[J] = ValueId(IR.Nodes.size());
        IR.Nodes.push_back({K::Constant, Repr::I64, N.Function, N.Pc, {}, uint64_t(Literal)});
        Code.push_back(Inputs[J]);
    }
    IR.Nodes[V].Op = K::I64Cmp;
    IR.Nodes[V].Inputs = {Inputs[0], Inputs[1]};
}

// 将精确整数区间内的浮点比较与加/减/2 的幂取模运算降级为原生 I64Cmp / I64Bin。
void LowerOffsets(FunctionIR& IR, IntegerRanges& Exact)
{
    for (auto& B : IR.Blocks)
    {
        Values Code;
        for (auto V : B.Code)
        {
            const auto N = IR.Nodes[V];
            if (N.Op == K::F64Cmp)
                LowerIntegerCompare(IR, V, Exact, Code);
            if (N.Op == K::F64Bin)
            {
                auto OpCode = static_cast<Op>(N.Key);
                const auto& L = IR.Nodes[N.Inputs[0]];
                const auto& R = IR.Nodes[N.Inputs[1]];
                auto C = FloatLiteral(IR, N.Inputs[1]);
                if (L.Op == K::I64ToF64 && Exact.contains(L.Inputs[0]))
                {
                    auto Left = L.Inputs[0];
                    auto Range = Exact.at(Left);
                    ValueId Right = NoId;
                    int64_t Imm = 0;
                    if ((OpCode == Op::Add || OpCode == Op::Sub) && C && std::abs(*C) <= MaxExact &&
                        std::trunc(*C) == *C)
                    {
                        Imm = int64_t(*C);
                        auto Delta = OpCode == Op::Add ? Imm : -Imm;
                        Range = {Range.Min + Delta, Range.Max + Delta};
                    }
                    else if (OpCode == Op::Add && R.Op == K::I64ToF64 && Exact.contains(R.Inputs[0]))
                    {
                        Right = R.Inputs[0];
                        auto Offset = Exact.at(Right);
                        Range = {Range.Min + Offset.Min, Range.Max + Offset.Max};
                    }
                    else if (OpCode == Op::Mod && Range.Min >= 0 && C && *C >= 1 && *C <= 0x1p31 &&
                             std::trunc(*C) == *C && std::has_single_bit(uint64_t(*C)))
                    {
                        // BitAnd produces a signed 32-bit result. This mask clears its sign bit.
                        OpCode = Op::BitAnd;
                        Imm = int64_t(*C) - 1;
                        Range = {0, std::min(Range.Max, Imm)};
                    }
                    else
                    {
                        Code.push_back(V);
                        continue;
                    }
                    if (Range.Min >= 0 && Range.Max <= MaxExact)
                    {
                        if (Right == NoId)
                        {
                            Right = ValueId(IR.Nodes.size());
                            IR.Nodes.push_back({K::Constant, Repr::I64, N.Function, N.Pc, {}, uint64_t(Imm)});
                            Code.push_back(Right);
                        }
                        auto Result = ValueId(IR.Nodes.size());
                        IR.Nodes.push_back({K::I64Bin, Repr::I64, N.Function, N.Pc, {Left, Right}, unsigned(OpCode)});
                        Code.push_back(Result);
                        Exact[Result] = Range;
                        IR.Nodes[V] = {K::I64ToF64, Repr::F64, N.Function, N.Pc, {Result}, 0, {Bytecode::Kind::Number}};
                    }
                }
            }
            Code.push_back(V);
        }
        B.Code = std::move(Code);
    }
}

struct IndexLoop
{
    BlockId Header, Pre;
    std::set<BlockId> Blocks;
};

// 追踪循环头比较为 false 时（含短路布尔块参数传递）必然经过的失败路径集合，用于推导循环体内的索引上界。
std::set<BlockId> FailedPath(const FunctionIR& IR, const IndexLoop& Loop)
{
    auto& Header = IR.Blocks[Loop.Header];
    std::set<BlockId> Seen{Loop.Header};
    std::map<ValueId, bool> Known{{Header.End.Input, false}};
    for (auto V : Header.Code)
    {
        const auto& N = IR.Nodes[V];
        if (N.Op == K::Box && N.Inputs[0] == Header.End.Input)
            Known[V] = false;
    }
    auto E = &Header.End.Edges[0];
    while (Loop.Blocks.contains(E->To) && E->To != Loop.Header)
    {
        auto B = E->To;
        if (!Seen.insert(B).second)
            return Loop.Blocks;
        auto& Block = IR.Blocks[B];
        std::map<ValueId, bool> Incoming;
        for (size_t J = 0; J < E->Args.size(); ++J)
            if (Known.contains(E->Args[J]))
                Incoming[Block.Params[J]] = Known.at(E->Args[J]);
        for (auto P : Block.Params)
            Known.erase(P);
        Known.merge(Incoming);
        for (auto V : Block.Code)
        {
            const auto& N = IR.Nodes[V];
            if ((N.Op == K::Box || N.Op == K::Unbox) && Known.contains(N.Inputs[0]))
                Known[V] = Known.at(N.Inputs[0]);
            else if (N.Op == K::Constant && N.Type == Repr::Bool)
                Known[V] = N.Key != 0;
        }
        if (Block.End.Kind == Exit::Jump)
            E = &Block.End.Edges[0];
        else if (Block.End.Kind == Exit::CondBranch && Known.contains(Block.End.Input))
            E = &Block.End.Edges[Known.at(Block.End.Input)];
        else
            return Loop.Blocks;
    }
    return Seen;
}

std::vector<IndexLoop> FindIndexLoops(const FunctionIR& IR, const Scope& S, const std::vector<bool>& Needed,
                                      std::map<std::pair<BlockId, ValueId>, int64_t>& Upper,
                                      std::set<int64_t>& Thresholds)
{
    std::vector<IndexLoop> Loops;
    for (BlockId H = 0; H < IR.Blocks.size(); ++H)
    {
        const auto& Header = IR.Blocks[H];
        if (Header.End.Kind != Exit::CondBranch)
            continue;
        const auto& Test = IR.Nodes[Header.End.Input];
        if ((Test.Op != K::F64Cmp && Test.Op != K::I64Cmp) ||
            (Test.Key != unsigned(Op::Less) && Test.Key != unsigned(Op::LessEqual)))
            continue;
        auto P = Test.Inputs[0];
        if (IR.Nodes[P].Op != K::Phi || S.Loc[P].Block != H)
            continue;
        if (Test.Op == K::F64Cmp && !Needed[P])
            continue;
        IndexLoop Loop{H, NoId, {H}};
        Values Back;
        for (auto Pred : Header.Pred)
        {
            if (S.Dom.Dominates(H, Pred))
                Back.push_back(Pred);
            else if (Loop.Pre == NoId)
                Loop.Pre = Pred;
            else
            {
                Loop.Pre = NoId;
                break;
            }
        }
        if (Back.empty() || Loop.Pre == NoId)
            continue;
        while (!Back.empty())
        {
            auto B = Back.back();
            Back.pop_back();
            if (!Loop.Blocks.insert(B).second)
                continue;
            for (auto Pred : IR.Blocks[B].Pred)
                Back.push_back(Pred);
        }
        if (std::ranges::any_of(Loop.Blocks, [&](auto B) { return !IR.Blocks[B].Exceptions.empty(); }))
            continue;
        auto& Pre = IR.Blocks[Loop.Pre];
        if (Pre.End.Edges.size() != 1 || Pre.End.Edges[0].To != H || Pre.End.Edges[0].State == NoId)
            continue;
        // Already-lowered counters have exact ranges, but their loops still
        // provide an entry point for guarding invariant index expressions.
        if (Test.Op == K::F64Cmp)
        {
            auto C = FloatLiteral(IR, Test.Inputs[1]);
            if (!C || !(std::abs(*C) < MaxExact))
                continue;
            auto Max = int64_t(Test.Key == unsigned(Op::Less) ? std::ceil(*C) - 1 : std::floor(*C));
            auto Failed = FailedPath(IR, Loop);
            for (auto B : Loop.Blocks)
                if (!Failed.contains(B))
                    Upper[{B, P}] = Max;
            Thresholds.insert(Max + 1);
        }
        Loops.push_back(std::move(Loop));
    }
    return Loops;
}

// 为单入口自然循环生成无去优化快/慢双版本：Pre 中所有 Conds 均成立时进入克隆的快速循环，
// 任一条件不成立时走原循环。若循环内部定义的值逃逸至循环外，仅在唯一出口块且其前驱均在循环内时自动补充出口 Phi。
std::optional<VersionedLoop> VersionLoop(FunctionIR& IR, BlockId Pre, BlockId Header,
                                         const std::set<BlockId>& LoopBlocks, const Values& Conds)
{
    if (Conds.empty() || LoopBlocks.empty() || LoopBlocks.size() > 24 || !LoopBlocks.contains(Header))
        return std::nullopt;
    auto& PreBlock = IR.Blocks[Pre];
    if (PreBlock.End.Kind != Exit::Jump || PreBlock.End.Edges.size() != 1 || PreBlock.End.Edges[0].To != Header)
        return std::nullopt;
    for (auto B : LoopBlocks)
    {
        if (!IR.Blocks[B].Exceptions.empty())
            return std::nullopt;
        if (B != Header)
            for (auto Pred : IR.Blocks[B].Pred)
                if (!LoopBlocks.contains(Pred))
                    return std::nullopt;
    }

    std::set<ValueId> DefinedInLoop;
    std::set<BlockId> ExitBlocks;
    std::set<StateId> LoopStates;
    auto RecordState = [&](StateId S)
    {
        if (S != NoId)
            LoopStates.insert(S);
    };
    for (auto B : LoopBlocks)
    {
        const auto& Blk = IR.Blocks[B];
        DefinedInLoop.insert(Blk.Params.begin(), Blk.Params.end());
        DefinedInLoop.insert(Blk.Code.begin(), Blk.Code.end());
        for (auto V : Blk.Code)
        {
            RecordState(IR.Nodes[V].State);
            RecordState(IR.Nodes[V].Committed);
        }
        RecordState(Blk.End.State);
        for (const auto& E : Blk.End.Edges)
        {
            RecordState(E.State);
            if (!LoopBlocks.contains(E.To))
                ExitBlocks.insert(E.To);
        }
    }

    // 收集被循环外使用的循环内定义值。
    std::set<ValueId> Escaping;
    auto CheckVal = [&](ValueId V)
    {
        if (DefinedInLoop.contains(V))
            Escaping.insert(V);
    };
    auto CheckState = [&](StateId S)
    {
        if (S == NoId)
            return;
        for (StateId Cur = S; Cur != NoId; Cur = IR.States[Cur].Caller)
        {
            const auto& St = IR.States[Cur];
            for (const auto& Slot : St.Slots)
            {
                if (!Slot.Home)
                    CheckVal(Slot.Value);
                if (Slot.Present != NoId)
                    CheckVal(Slot.Present);
            }
            for (auto A : St.Arguments)
                CheckVal(A);
        }
    };
    for (BlockId B = 0; B < IR.Blocks.size(); ++B)
    {
        if (LoopBlocks.contains(B))
            continue;
        const auto& Blk = IR.Blocks[B];
        for (auto V : Blk.Code)
        {
            const auto& N = IR.Nodes[V];
            for (auto A : N.Inputs)
                CheckVal(A);
            CheckState(N.State);
            CheckState(N.Committed);
        }
        if (Blk.End.Input != NoId)
            CheckVal(Blk.End.Input);
        CheckState(Blk.End.State);
        for (const auto& E : Blk.End.Edges)
        {
            for (auto A : E.Args)
                CheckVal(A);
            CheckState(E.State);
        }
    }

    if (!Escaping.empty())
    {
        if (ExitBlocks.size() != 1)
            return std::nullopt;
        BlockId ExitB = *ExitBlocks.begin();
        for (auto Pred : IR.Blocks[ExitB].Pred)
            if (!LoopBlocks.contains(Pred))
                return std::nullopt;

        std::map<ValueId, ValueId> ExitPhi;
        for (auto V : Escaping)
        {
            auto PhiId = static_cast<ValueId>(IR.Nodes.size());
            IrNode Phi{K::Phi, IR.Nodes[V].Type, IR.Nodes[V].Function, IR.Nodes[V].Pc};
            Phi.Fact = IR.Nodes[V].Fact;
            IR.Nodes.push_back(std::move(Phi));
            IR.Blocks[ExitB].Params.push_back(PhiId);
            ExitPhi[V] = PhiId;
        }
        for (auto B : LoopBlocks)
            for (auto& E : IR.Blocks[B].End.Edges)
                if (E.To == ExitB)
                    for (auto V : Escaping)
                        E.Args.push_back(V);

        auto ReplaceOutVal = [&](ValueId& V)
        {
            if (auto It = ExitPhi.find(V); It != ExitPhi.end())
                V = It->second;
        };
        std::map<StateId, StateId> OutStateClone;
        auto RemapOutState = [&](StateId& S)
        {
            if (S == NoId)
                return;
            if (auto It = OutStateClone.find(S); It != OutStateClone.end())
            {
                S = It->second;
                return;
            }
            bool Needs = false;
            for (StateId Cur = S; Cur != NoId && !Needs; Cur = IR.States[Cur].Caller)
            {
                const auto& St = IR.States[Cur];
                for (const auto& Slot : St.Slots)
                {
                    if (!Slot.Home && ExitPhi.contains(Slot.Value))
                        Needs = true;
                    if (Slot.Present != NoId && ExitPhi.contains(Slot.Present))
                        Needs = true;
                }
                for (auto A : St.Arguments)
                    if (ExitPhi.contains(A))
                        Needs = true;
            }
            if (!Needs)
                return;
            // 仅克隆最外层或整条链，避免修改循环内部仍在使用的状态。
            auto CloneChain = [&](auto&& Self, StateId Cur) -> StateId
            {
                if (Cur == NoId)
                    return NoId;
                if (auto It = OutStateClone.find(Cur); It != OutStateClone.end())
                    return It->second;
                auto Copy = IR.States[Cur];
                Copy.Caller = Self(Self, Copy.Caller);
                for (auto& Slot : Copy.Slots)
                {
                    if (!Slot.Home)
                        ReplaceOutVal(Slot.Value);
                    if (Slot.Present != NoId)
                        ReplaceOutVal(Slot.Present);
                }
                for (auto& A : Copy.Arguments)
                    ReplaceOutVal(A);
                auto NewId = static_cast<StateId>(IR.States.size());
                IR.States.push_back(std::move(Copy));
                OutStateClone[Cur] = NewId;
                return NewId;
            };
            S = CloneChain(CloneChain, S);
        };
        for (BlockId B = 0; B < IR.Blocks.size(); ++B)
        {
            if (LoopBlocks.contains(B))
                continue;
            auto& Blk = IR.Blocks[B];
            for (auto V : Blk.Code)
            {
                auto& N = IR.Nodes[V];
                for (auto& A : N.Inputs)
                    ReplaceOutVal(A);
                RemapOutState(N.State);
                RemapOutState(N.Committed);
            }
            if (Blk.End.Input != NoId)
                ReplaceOutVal(Blk.End.Input);
            RemapOutState(Blk.End.State);
            for (auto& E : Blk.End.Edges)
            {
                for (auto& A : E.Args)
                    ReplaceOutVal(A);
                RemapOutState(E.State);
            }
        }
    }

    VersionedLoop Result;
    for (auto B : LoopBlocks)
    {
        auto NewB = static_cast<BlockId>(IR.Blocks.size());
        Result.Blocks[B] = NewB;
        IR.Blocks.push_back({});
    }
    for (auto V : DefinedInLoop)
    {
        auto NewV = static_cast<ValueId>(IR.Nodes.size());
        Result.Values[V] = NewV;
        IR.Nodes.push_back(IR.Nodes[V]);
    }
    auto MapV = [&](ValueId V) -> ValueId
    {
        auto It = Result.Values.find(V);
        return It != Result.Values.end() ? It->second : V;
    };
    std::map<StateId, StateId> StateMap;
    auto MapS = [&](auto&& Self, StateId S) -> StateId
    {
        if (S == NoId)
            return NoId;
        if (auto It = StateMap.find(S); It != StateMap.end())
            return It->second;
        auto Copy = IR.States[S];
        Copy.Caller = Self(Self, Copy.Caller);
        for (auto& Slot : Copy.Slots)
        {
            if (!Slot.Home)
                Slot.Value = MapV(Slot.Value);
            if (Slot.Present != NoId)
                Slot.Present = MapV(Slot.Present);
        }
        for (auto& A : Copy.Arguments)
            A = MapV(A);
        auto NewS = static_cast<StateId>(IR.States.size());
        IR.States.push_back(std::move(Copy));
        StateMap[S] = NewS;
        return NewS;
    };
    for (auto B : LoopBlocks)
    {
        auto& Src = IR.Blocks[B];
        auto& Dst = IR.Blocks[Result.Blocks.at(B)];
        for (auto P : Src.Params)
            Dst.Params.push_back(MapV(P));
        for (auto V : Src.Code)
        {
            auto NewV = MapV(V);
            auto& N = IR.Nodes[NewV];
            for (auto& A : N.Inputs)
                A = MapV(A);
            N.State = MapS(MapS, N.State);
            N.Committed = MapS(MapS, N.Committed);
            Dst.Code.push_back(NewV);
        }
        Dst.End = Src.End;
        if (Dst.End.Input != NoId)
            Dst.End.Input = MapV(Dst.End.Input);
        Dst.End.State = MapS(MapS, Dst.End.State);
        for (auto& E : Dst.End.Edges)
        {
            if (auto It = Result.Blocks.find(E.To); It != Result.Blocks.end())
                E.To = It->second;
            for (auto& A : E.Args)
                A = MapV(A);
            E.State = MapS(MapS, E.State);
        }
    }

    auto OrigEdge = IR.Blocks[Pre].End.Edges[0];
    auto FastEdge = OrigEdge;
    FastEdge.To = Result.Blocks.at(Header);
    BlockId Cur = Pre;
    for (size_t J = 0; J < Conds.size(); ++J)
    {
        if (J + 1 == Conds.size())
        {
            IR.Blocks[Cur].End = {Exit::CondBranch, Conds[J], NoId, {OrigEdge, FastEdge}};
        }
        else
        {
            auto Next = static_cast<BlockId>(IR.Blocks.size());
            IR.Blocks.push_back({});
            IR.Blocks[Cur].End = {Exit::CondBranch, Conds[J], NoId, {OrigEdge, {Next, {}}}};
            Cur = Next;
        }
    }
    RebuildLinks(IR);
    return Result;
}

void GuardIndexWindows(FunctionIR& IR, IntegerRanges& Exact, const std::vector<IndexLoop>& Loops,
                       bool DeoptFree = false)
{
    Scope Lowered(IR);
    auto Source = [&](ValueId V)
    {
        const auto& N = IR.Nodes[V];
        return N.Op == K::I64ToF64 || N.Op == K::ByteToF64 ? N.Inputs.front() : V;
    };
    // 对来自任意数值（含数组读取）的循环不变基址在入口处做一次精确性与最大偏移边界守卫，
    // 只要数组长度在入口可用且整个循环期间内存稳定，即可消除循环体内的逐次 GuardBounds。
    std::vector<bool> Drop(IR.Nodes.size());
    for (auto& Loop : Loops)
    {
        auto Pre = Loop.Pre;
        auto& Entry = IR.Blocks[Pre].End.Edges.front();
        if (DeoptFree)
        {
            // 若 Base 是循环内仅透传单一外部不变量的 Phi 环（如 Compress 中 pos），追溯其外部入口值。
            auto InvariantBase = [&](ValueId V) -> ValueId
            {
                if (V < Lowered.Loc.size() && !Loop.Blocks.contains(Lowered.Loc[V].Block) &&
                    Lowered.Dom.Dominates(Lowered.Loc[V].Block, Pre) &&
                    IR.Blocks[Lowered.Loc[V].Block].Exceptions.empty())
                    return V;
                if (IR.Nodes[V].Op != K::Phi || !Loop.Blocks.contains(Lowered.Loc[V].Block))
                    return NoId;
                std::set<ValueId> Visited;
                std::vector<ValueId> Work{V};
                ValueId Ext = NoId;
                while (!Work.empty())
                {
                    auto Cur = Work.back();
                    Work.pop_back();
                    if (!Visited.insert(Cur).second)
                        continue;
                    if (Cur >= Lowered.Loc.size())
                        return NoId;
                    BlockId BId = Lowered.Loc[Cur].Block;
                    if (!Loop.Blocks.contains(BId))
                    {
                        if (!Lowered.Dom.Dominates(BId, Pre) || !IR.Blocks[BId].Exceptions.empty())
                            return NoId;
                        if (Ext == NoId)
                            Ext = Cur;
                        else if (Ext != Cur)
                            return NoId;
                        continue;
                    }
                    if (IR.Nodes[Cur].Op != K::Phi)
                        return NoId;
                    const auto& Blk = IR.Blocks[BId];
                    auto It = std::ranges::find(Blk.Params, Cur);
                    if (It == Blk.Params.end())
                        return NoId;
                    auto Idx = size_t(It - Blk.Params.begin());
                    for (auto Pred : Blk.Pred)
                        for (const auto& E : IR.Blocks[Pred].End.Edges)
                            if (E.To == BId && Idx < E.Args.size())
                                Work.push_back(E.Args[Idx]);
                }
                return Ext;
            };
            struct WindowCandidate
            {
                ValueId GuardV;
                ValueId LocalBase;
                ValueId ExtBase;
                ValueId Offset;
                int64_t Max;
                ValueId Length;
                unsigned Function;
                unsigned Pc;
            };
            std::vector<WindowCandidate> Candidates;
            for (auto B : Loop.Blocks)
                for (auto V : IR.Blocks[B].Code)
                {
                    auto N = IR.Nodes[V];
                    if (N.Op != K::GuardBounds)
                        continue;
                    auto Index = IR.Nodes[N.Inputs[0]];
                    if (Index.Op != K::F64ToI64Checked)
                        continue;
                    auto Sum = IR.Nodes[Index.Inputs[0]];
                    if (Sum.Op != K::F64Bin || Sum.Key != unsigned(Op::Add))
                        continue;
                    auto Base = Source(Sum.Inputs[0]), Offset = Source(Sum.Inputs[1]);
                    if (Base >= Lowered.Loc.size() || Offset >= Lowered.Loc.size())
                        continue;
                    if (!Exact.contains(Offset) || !Loop.Blocks.contains(Lowered.Loc[Offset].Block))
                        std::swap(Base, Offset);
                    if (!Exact.contains(Offset) || Exact.at(Offset).Min < 0 || Exact.at(Offset).Max >= MaxExact ||
                        !Loop.Blocks.contains(Lowered.Loc[Offset].Block))
                        continue;
                    auto ExtBase = InvariantBase(Base);
                    if (ExtBase == NoId)
                        continue;
                    auto Length = N.Inputs[1];
                    if (IR.Nodes[Length].Op != K::LoadArrayLen ||
                        !Lowered.Dom.Dominates(Lowered.Loc[Length].Block, Pre) ||
                        !IR.Blocks[Lowered.Loc[Length].Block].Exceptions.empty() ||
                        !std::ranges::all_of(Loop.Blocks,
                                             [&](auto L)
                                             {
                                                 return std::ranges::none_of(
                                                     IR.Blocks[L].Code, [&](auto A)
                                                     { return Invalidates(IR, IR.Nodes[A], IR.Nodes[Length]); });
                                             }))
                        continue;
                    Candidates.push_back({V, Base, ExtBase, Offset, Exact.at(Offset).Max, Length, Sum.Function, Sum.Pc});
                }
            if (Candidates.empty())
                continue;
            // 在 Pre 中发射非去优化的 CounterStart（失败返回 -1）与上界 I64Cmp，再通过 VersionLoop 克隆快速循环。
            auto State = IR.States[Entry.State];
            Values Conds;
            std::map<ValueId, ValueId> CheckedF64;
            std::map<ValueId, ValueId> CheckedI64;
            auto Zero = AddNode(IR, Pre, {K::Constant, Repr::I64, State.Function, State.Pc, {}, 0});
            for (const auto& C : Candidates)
            {
                ValueId BaseI64 = NoId;
                if (auto It = CheckedI64.find(C.ExtBase); It != CheckedI64.end())
                {
                    BaseI64 = It->second;
                }
                else
                {
                    auto Limit = uint64_t(MaxExact - 1 - C.Max);
                    auto Low = AddNode(IR, Pre, {K::Constant, Repr::I64, State.Function, State.Pc, {}, 0});
                    auto CntState = State;
                    CntState.Stage = Phase::BeforeOp;
                    IrNode Cnt{K::CounterStart, Repr::I64, State.Function, State.Pc, {C.ExtBase, Low}, Limit};
                    Cnt.State = static_cast<StateId>(IR.States.size());
                    IR.States.push_back(std::move(CntState));
                    Cnt.Effects = MayDeopt;
                    Cnt.Speculative = false;
                    BaseI64 = AddNode(IR, Pre, std::move(Cnt));
                    auto BaseF64 = AddNode(
                        IR, Pre,
                        {K::I64ToF64, Repr::F64, C.Function, C.Pc, {BaseI64}, 0, {Bytecode::Kind::Number}});
                    auto NonNeg = AddNode(
                        IR, Pre,
                        {K::I64Cmp, Repr::Bool, State.Function, State.Pc, {Zero, BaseI64}, unsigned(Op::LessEqual)});
                    Conds.push_back(NonNeg);
                    CheckedI64[C.ExtBase] = BaseI64;
                    CheckedF64[C.ExtBase] = BaseF64;
                }
                auto End = AddNode(IR, Pre, {K::Constant, Repr::I64, State.Function, State.Pc, {}, uint64_t(C.Max)});
                auto Last =
                    AddNode(IR, Pre, {K::I64Bin, Repr::I64, State.Function, State.Pc, {BaseI64, End}, unsigned(Op::Add)});
                auto InBounds = AddNode(
                    IR, Pre,
                    {K::I64Cmp, Repr::Bool, State.Function, State.Pc, {Last, C.Length}, unsigned(Op::Less)});
                Conds.push_back(InBounds);
            }
            auto Ver = VersionLoop(IR, Pre, Loop.Header, Loop.Blocks, Conds);
            if (!Ver)
                continue;
            // 在快速循环中记录精确区间、替换 Base 并删除已证明安全的 GuardBounds。
            for (const auto& C : Candidates)
            {
                auto BaseI64 = CheckedI64.at(C.ExtBase);
                Exact[BaseI64] = {0, MaxExact - 1 - C.Max};
            }
            for (auto [OrigV, FastV] : Ver->Values)
                if (auto It = Exact.find(OrigV); It != Exact.end())
                    Exact[FastV] = It->second;
            std::map<std::pair<ValueId, ValueId>, ValueId> FastSums;
            Drop.resize(IR.Nodes.size());
            for (const auto& C : Candidates)
            {
                auto FastBase = Ver->Values.contains(C.LocalBase) ? Ver->Values.at(C.LocalBase) : C.LocalBase;
                auto FastOff = Ver->Values.contains(C.Offset) ? Ver->Values.at(C.Offset) : C.Offset;
                FastSums[{FastBase, FastOff}] = CheckedF64.at(C.ExtBase);
                Drop[Ver->Values.at(C.GuardV)] = true;
            }
            for (auto [OrigB, FastB] : Ver->Blocks)
                for (auto V : IR.Blocks[FastB].Code)
                {
                    auto& N = IR.Nodes[V];
                    if (N.Op != K::F64Bin || N.Key != unsigned(Op::Add))
                        continue;
                    auto L = Source(N.Inputs[0]), R = Source(N.Inputs[1]);
                    if (auto I = FastSums.find({L, R}); I != FastSums.end())
                        N.Inputs[0] = I->second;
                    else if (auto J = FastSums.find({R, L}); J != FastSums.end())
                        N.Inputs = {J->second, N.Inputs[0]};
                }
            Lowered.Refresh();
            continue;
        }
        std::map<ValueId, ValueId> Checked;
        std::map<std::pair<ValueId, ValueId>, ValueId> Sums;
        for (auto B : Loop.Blocks)
            for (auto V : IR.Blocks[B].Code)
            {
                auto N = IR.Nodes[V];
                if (N.Op != K::GuardBounds)
                    continue;
                auto Index = IR.Nodes[N.Inputs[0]];
                if (Index.Op != K::F64ToI64Checked)
                    continue;
                auto Sum = IR.Nodes[Index.Inputs[0]];
                if (Sum.Op != K::F64Bin || Sum.Key != unsigned(Op::Add))
                    continue;
                auto Base = Source(Sum.Inputs[0]), Offset = Source(Sum.Inputs[1]);
                if (Base >= Lowered.Loc.size() || Offset >= Lowered.Loc.size())
                    continue;
                if (!Loop.Blocks.contains(Lowered.Loc[Offset].Block))
                    std::swap(Base, Offset);
                if (!Exact.contains(Offset) || Exact.at(Offset).Min < 0 || Exact.at(Offset).Max >= MaxExact ||
                    !Loop.Blocks.contains(Lowered.Loc[Offset].Block) ||
                    !Lowered.Dom.Dominates(Lowered.Loc[Base].Block, Pre) ||
                    !IR.Blocks[Lowered.Loc[Base].Block].Exceptions.empty())
                    continue;
                auto Max = Exact.at(Offset).Max;
                auto Length = N.Inputs[1];
                // Share a guarded projection with other uses of the same base.
                auto I = Checked.find(Base);
                if (I == Checked.end())
                {
                    auto Id = GuardInteger(IR, Pre, Entry, Base, {0, MaxExact - 1 - Max});
                    auto F = AddNode(IR, Pre,
                                     {K::I64ToF64, Repr::F64, Sum.Function, Sum.Pc, {Id}, 0, {Bytecode::Kind::Number}});
                    Exact[Id] = {0, MaxExact - 1 - Max};
                    I = Checked.emplace(Base, F).first;
                }
                auto Id = IR.Nodes[I->second].Inputs[0];
                if (Exact.at(Id).Max > MaxExact - Max)
                    continue;
                Sums[{Base, Offset}] = I->second;
                if (IR.Nodes[Length].Op != K::LoadArrayLen || !Lowered.Dom.Dominates(Lowered.Loc[Length].Block, Pre) ||
                    !IR.Blocks[Lowered.Loc[Length].Block].Exceptions.empty() ||
                    !std::ranges::all_of(Loop.Blocks,
                                         [&](auto L)
                                         {
                                             return std::ranges::none_of(
                                                 IR.Blocks[L].Code, [&](auto A)
                                                 { return Invalidates(IR, IR.Nodes[A], IR.Nodes[Length]); });
                                         }))
                    continue;
                auto State = IR.States[Entry.State];
                State.Stage = Phase::BeforeOp;
                auto End = AddNode(IR, Pre, {K::Constant, Repr::I64, State.Function, State.Pc, {}, uint64_t(Max)});
                auto Last =
                    AddNode(IR, Pre, {K::I64Bin, Repr::I64, State.Function, State.Pc, {Id, End}, unsigned(Op::Add)});
                IrNode Guard{K::GuardBounds, Repr::Void, State.Function, State.Pc, {Last, Length}};
                Guard.State = StateId(IR.States.size());
                Guard.Effects = MayDeopt;
                Guard.Speculative = true;
                IR.States.push_back(std::move(State));
                AddNode(IR, Pre, std::move(Guard));
                Drop[V] = true;
            }
        for (auto B : Loop.Blocks)
            for (auto V : IR.Blocks[B].Code)
            {
                auto& N = IR.Nodes[V];
                if (N.Op != K::F64Bin || N.Key != unsigned(Op::Add))
                    continue;
                auto L = Source(N.Inputs[0]), R = Source(N.Inputs[1]);
                if (auto I = Sums.find({L, R}); I != Sums.end())
                    N.Inputs[0] = I->second;
                else if (auto J = Sums.find({R, L}); J != Sums.end())
                    N.Inputs = {J->second, N.Inputs[0]};
            }
    }
    Drop.resize(IR.Nodes.size());
    RemoveNodes(IR, Drop);
}

// 面向受检索引（F64ToI64Checked）的区间抽象解释与拓宽（Widening）：
// 将证明始终位于 [-2^53, 2^53] 内的浮点索引 Phi 与加减运算降级为 I64，并外提不变基址的索引窗口守卫。
void LowerIndexPhis(FunctionIR& IR, IntegerRanges& Exact, bool DeoptFree = false)
{
    Scope S(IR);
    std::vector<Values> Incoming(IR.Nodes.size());
    for (auto& B : IR.Blocks)
        for (auto& E : B.End.Edges)
            for (size_t J = 0; J < E.Args.size(); ++J)
                Incoming[IR.Blocks[E.To].Params[J]].push_back(E.Args[J]);

    std::vector<bool> Needed(IR.Nodes.size());
    Values Work;
    for (auto& B : IR.Blocks)
        for (auto V : B.Code)
            if (IR.Nodes[V].Op == K::F64ToI64Checked)
                Work.push_back(IR.Nodes[V].Inputs[0]);
    if (Work.empty())
        return;
    auto Arithmetic = [](const IrNode& N)
    {
        return N.Op == K::F64Bin && (N.Key == unsigned(Op::Add) || N.Key == unsigned(Op::Sub));
    };
    while (!Work.empty())
    {
        auto V = Work.back();
        Work.pop_back();
        if (Needed[V])
            continue;
        Needed[V] = true;
        const auto& N = IR.Nodes[V];
        if (N.Op != K::Phi && !Arithmetic(N))
            continue;
        auto& Inputs = N.Op == K::Phi ? Incoming[V] : N.Inputs;
        Work.insert(Work.end(), Inputs.begin(), Inputs.end());
    }
    std::map<std::pair<BlockId, ValueId>, int64_t> Upper;
    std::set<int64_t> Thresholds{-MaxExact, 0, MaxExact};
    auto Loops = FindIndexLoops(IR, S, Needed, Upper, Thresholds);

    // Bottom 表示尚未到达的输入；Top 包含非整数与 -0，无法仅凭比较收紧为精确整数。
    const IntegerRange Bottom{1, 0}, Top{-MaxExact - 1, MaxExact + 1};
    auto Valid = [](IntegerRange R)
    {
        return R.Min <= R.Max && R.Min >= -MaxExact && R.Max <= MaxExact;
    };
    auto Join = [](IntegerRange A, IntegerRange B)
    {
        if (A.Min > A.Max)
            return B;
        if (B.Min > B.Max)
            return A;
        return IntegerRange{std::min(A.Min, B.Min), std::max(A.Max, B.Max)};
    };
    std::vector<IntegerRange> Ranges(IR.Nodes.size(), Bottom);
    std::vector<Values> Users(IR.Nodes.size());
    for (ValueId V = 0; V < IR.Nodes.size(); ++V)
    {
        if (!Needed[V])
            continue;
        const auto& N = IR.Nodes[V];
        if (N.Op == K::Phi || Arithmetic(N))
        {
            for (auto A : N.Op == K::Phi ? Incoming[V] : N.Inputs)
                Users[A].push_back(V);
        }
        else if (auto C = FloatLiteral(IR, V);
                 C && std::abs(*C) <= MaxExact && std::trunc(*C) == *C && (*C != 0 || !std::signbit(*C)))
        {
            Ranges[V] = {int64_t(*C), int64_t(*C)};
        }
        else if ((N.Op == K::I64ToF64 || N.Op == K::ByteToF64) && Exact.contains(N.Inputs[0]))
        {
            Ranges[V] = Exact.at(N.Inputs[0]);
        }
        else
            Ranges[V] = Top;
        Work.push_back(V);
    }
    while (!Work.empty())
    {
        auto V = Work.back();
        Work.pop_back();
        const auto& N = IR.Nodes[V];
        auto Old = Ranges[V], R = Old;
        if (N.Op == K::Phi)
        {
            for (auto A : Incoming[V])
                R = Join(R, Ranges[A]);
            if (Valid(Old) && Valid(R))
            {
                if (R.Max > Old.Max)
                    R.Max = *Thresholds.lower_bound(R.Max);
                if (R.Min < Old.Min)
                    R.Min = *std::prev(Thresholds.upper_bound(R.Min));
            }
        }
        else if (Arithmetic(N))
        {
            auto At = [&](ValueId A)
            {
                auto R = Ranges[A];
                auto It = Upper.find({S.Loc[V].Block, A});
                if (Valid(R) && It != Upper.end() && R.Min <= It->second)
                    R.Max = std::min(R.Max, It->second);
                return R;
            };
            auto L = At(N.Inputs[0]), Right = At(N.Inputs[1]);
            if (L.Min > L.Max || Right.Min > Right.Max)
                continue;
            if (!Valid(L) || !Valid(Right))
                R = Top;
            else
            {
                R = N.Key == unsigned(Op::Add) ? IntegerRange{L.Min + Right.Min, L.Max + Right.Max}
                                               : IntegerRange{L.Min - Right.Max, L.Max - Right.Min};
                if (!Valid(R))
                    R = Top;
            }
            R = Join(Old, R);
        }
        if (R.Min == Old.Min && R.Max == Old.Max)
            continue;
        Ranges[V] = R;
        Work.insert(Work.end(), Users[V].begin(), Users[V].end());
    }

    Values Int(IR.Nodes.size(), NoId);
    auto New = [&](IrNode N)
    {
        auto V = ValueId(IR.Nodes.size());
        IR.Nodes.push_back(std::move(N));
        return V;
    };
    for (ValueId V = 0; V < Int.size(); ++V)
    {
        if (!Valid(Ranges[V]))
            continue;
        auto N = IR.Nodes[V];
        if (N.Op == K::I64ToF64 || N.Op == K::ByteToF64)
            Int[V] = N.Inputs[0];
        else
        {
            auto Op = N.Op == K::Phi ? K::Phi : Arithmetic(N) ? K::I64Bin : K::Constant;
            Int[V] = New({Op, Repr::I64, N.Function, N.Pc, {}, Op == K::Constant ? uint64_t(Ranges[V].Min) : N.Key});
            Exact[Int[V]] = Ranges[V];
        }
    }
    for (auto& B : IR.Blocks)
    {
        Values Code;
        for (auto& P : B.Params)
        {
            if (Int[P] == NoId)
                continue;
            auto V = P;
            P = Int[V];
            auto& N = IR.Nodes[V];
            N = {K::I64ToF64, Repr::F64, N.Function, N.Pc, {P}, 0, {Bytecode::Kind::Number}};
            Code.push_back(V);
        }
        for (auto V : B.Code)
        {
            auto& N = IR.Nodes[V];
            if (Int[V] != NoId && (Arithmetic(N) || N.Op == K::Constant))
            {
                if (Arithmetic(N))
                    IR.Nodes[Int[V]].Inputs = {Int.at(N.Inputs[0]), Int.at(N.Inputs[1])};
                Code.push_back(Int[V]);
                N = {K::I64ToF64, Repr::F64, N.Function, N.Pc, {Int[V]}, 0, {Bytecode::Kind::Number}};
            }
            Code.push_back(V);
        }
        B.Code = std::move(Code);
    }
    for (auto& B : IR.Blocks)
        for (auto& E : B.End.Edges)
            for (size_t J = 0; J < E.Args.size(); ++J)
                if (IR.Blocks[E.To].Params[J] >= Int.size())
                    E.Args[J] = Int.at(E.Args[J]);

    SimplifyPhis(IR);
    GuardIndexWindows(IR, Exact, Loops, DeoptFree);
}

// 若传给直调 FFI 函数的整数参数已知在目标 C 整数类型范围内，则直接传入非装箱 I64。
void LowerForeignIntegers(FunctionIR& IR, const IntegerRanges& Exact)
{
    for (auto& Block : IR.Blocks)
    {
        Values Code;
        for (auto V : Block.Code)
        {
            if (IR.Nodes[V].Op == K::CallForeign)
            {
                auto Sig = Foreign::ParseSignature(IR.Owner->Constants[IR.Nodes[V].Key].Text);
                if (IR.Nodes[V].Inputs.size() > Sig.Params.size())
                {
                    for (unsigned J = 0; J < Sig.Params.size(); ++J)
                    {
                        auto Kind = Sig.Params[J].Base;
                        if (Sig.Params[J].ByRef || !Foreign::Integral(Kind))
                            continue;
                        auto Box = IR.Nodes[V].Inputs[J];
                        if (IR.Nodes[Box].Op != K::Box)
                            continue;
                        auto Scalar = IR.Nodes[Box].Inputs[0];
                        auto [Low, High] = Foreign::IntegerBounds(Kind);
                        if (auto X = FloatLiteral(IR, Scalar))
                        {
                            if (!(*X >= Low && *X <= High && std::trunc(*X) == *X))
                                continue;
                            auto Id = ValueId(IR.Nodes.size());
                            IR.Nodes.push_back({K::Constant,
                                                Repr::I64,
                                                IR.Nodes[V].Function,
                                                IR.Nodes[V].Pc,
                                                {},
                                                uint64_t(int64_t(*X))});
                            Code.push_back(Id);
                            IR.Nodes[V].Inputs[J] = Id;
                        }
                        else if (IR.Nodes[Scalar].Op == K::I64ToF64)
                        {
                            auto Id = IR.Nodes[Scalar].Inputs[0];
                            auto R = Exact.find(Id);
                            if (R != Exact.end() && R->second.Min >= Low && R->second.Max <= High)
                                IR.Nodes[V].Inputs[J] = Id;
                        }
                    }
                }
            }
            Code.push_back(V);
        }
        Block.Code = std::move(Code);
    }
}

// 基于支配分支上的有符号整数序关系与精确区间，消除冗余的 F64ToI64Checked 与 GuardBounds，
// 并将循环内单调上界对应的边界检查外提至循环前置块。
void SimplifyBounds(FunctionIR& IR, const IntegerRanges& Exact, bool DeoptFree = false)
{
    Scope S(IR);
    Renames R(IR.Nodes.size());
    std::vector<bool> Drop(IR.Nodes.size());
    // Results of checked conversions are exact. Range checks must use the
    // same length SSA value, including its memory epoch, on the taken edge.
    std::vector<std::set<std::pair<ValueId, ValueId>>> Orders(IR.Blocks.size());
    for (BlockId B = 0; B < IR.Blocks.size(); ++B)
    {
        // Keep signed order facts only on the arm that established them. A
        // failed integer comparison also establishes the reversed relation.
        auto& OrderedPairs = Orders[B];
        if (std::ranges::none_of(IR.Blocks[B].Code, [&](auto V)
                                 { return IR.Nodes[V].Op == K::GuardBounds || IR.Nodes[V].Op == K::F64ToI64Checked; }))
            continue;
        for (const auto& C : IR.Blocks)
        {
            if (C.End.Kind != Exit::CondBranch)
                continue;
            const auto& Test = IR.Nodes[C.End.Input];
            if (Test.Op != K::I64Cmp || (Test.Key != unsigned(Op::Less) && Test.Key != unsigned(Op::LessEqual)))
                continue;
            for (unsigned Arm = 0; Arm != 2; ++Arm)
            {
                auto To = C.End.Edges[Arm].To;
                if (IR.Blocks[To].Pred.size() == 1 && S.Dom.Dominates(To, B))
                    OrderedPairs.emplace(Test.Inputs[1 - Arm], Test.Inputs[Arm]);
            }
        }
    }
    auto Nonnegative = [&](BlockId B, ValueId V)
    {
        auto PositiveRange = [&](ValueId A)
        {
            const auto& N = IR.Nodes[A];
            return N.Op == K::Constant ? int64_t(N.Key) >= 0 : Exact.contains(A) && Exact.at(A).Min >= 0;
        };
        return PositiveRange(V) ||
               std::ranges::any_of(Orders[B], [&](auto Pair) { return Pair.second == V && PositiveRange(Pair.first); });
    };
    for (BlockId B = 0; B < IR.Blocks.size(); ++B)
        for (auto V : IR.Blocks[B].Code)
        {
            auto& N = IR.Nodes[V];
            if (N.Op != K::F64ToI64Checked)
                continue;
            auto& A = IR.Nodes[N.Inputs[0]];
            if (A.Op == K::ByteToF64 ||
                (A.Op == K::I64ToF64 && Exact.contains(A.Inputs[0]) && Nonnegative(B, A.Inputs[0])))
            {
                R.Map[V] = A.Inputs[0];
                Drop[V] = true;
            }
        }
    R.Apply(IR);
    std::set<std::tuple<BlockId, ValueId, ValueId, bool, StateId>> EntryChecks;
    struct BoundsVersionGroup
    {
        BlockId Header;
        Values Guards;
        std::set<std::tuple<ValueId, ValueId, bool>> Checks;
        std::set<std::pair<int64_t, ValueId>> ConstChecks;
    };
    std::map<BlockId, BoundsVersionGroup> VersionGroups;
    for (BlockId B = 0; B < IR.Blocks.size(); ++B)
    {
        const auto& OrderedPairs = Orders[B];
        auto AtMost = [&](ValueId A, ValueId Limit)
        {
            if (A == Limit || OrderedPairs.contains({A, Limit}))
                return true;
            auto& L = IR.Nodes[A];
            auto& R = IR.Nodes[Limit];
            if (!Exact.contains(A) || !Exact.contains(Limit) || L.Op != K::I64Bin || R.Op != K::I64Bin ||
                L.Key != unsigned(Op::Add) || R.Key != L.Key)
                return false;
            for (unsigned I = 0; I < 2; ++I)
                for (unsigned J = 0; J < 2; ++J)
                    if (L.Inputs[I] == R.Inputs[J] && (L.Inputs[1 - I] == R.Inputs[1 - J] ||
                                                       OrderedPairs.contains({L.Inputs[1 - I], R.Inputs[1 - J]})))
                        return true;
            return false;
        };
        for (auto V : IR.Blocks[B].Code)
        {
            auto& N = IR.Nodes[V];
            if (N.Op != K::GuardBounds || !Nonnegative(B, N.Inputs[0]))
                continue;
            auto Range = Exact.find(N.Inputs[0]);
            const auto& Limit = IR.Nodes[N.Inputs[1]];
            if (Range != Exact.end() && Limit.Op == K::Constant && uint64_t(Range->second.Max) < Limit.Key)
            {
                Drop[V] = true;
                continue;
            }
            bool Handled = false;
            for (auto& C : IR.Blocks)
            {
                auto& T = C.End;
                if (T.Kind != Exit::CondBranch || IR.Blocks[T.Edges[1].To].Pred.size() != 1 ||
                    !S.Dom.Dominates(T.Edges[1].To, B))
                    continue;
                auto& Cmp = IR.Nodes[T.Input];
                if (Cmp.Op == K::I64Cmp && AtMost(N.Inputs[0], Cmp.Inputs[0]) &&
                    (Cmp.Key == unsigned(Op::Less) || Cmp.Key == unsigned(Op::LessEqual)))
                {
                    auto Limit = Cmp.Inputs[1], Length = N.Inputs[1];
                    bool Inclusive = Cmp.Key == unsigned(Op::LessEqual);
                    const auto& Cap = IR.Nodes[Limit];
                    if (!Inclusive &&
                        (Limit == Length || (Cap.Op == K::CounterStart && IR.Nodes[Cap.Inputs[0]].Op == K::I64ToF64 &&
                                             IR.Nodes[Cap.Inputs[0]].Inputs[0] == Length)))
                    {
                        Drop[V] = true;
                        Handled = true;
                        break;
                    }
                    auto H = S.Loc[T.Input].Block;
                    if (&IR.Blocks[H] != &C || C.Pred.size() != 2 || IR.Nodes[Length].Op != K::LoadArrayLen)
                        continue;
                    auto Pre = C.Pred.front();
                    if (S.Dom.Dominates(H, Pre))
                        Pre = C.Pred.back();
                    const auto& Edges = IR.Blocks[Pre].End.Edges;
                    if (S.Dom.Dominates(H, Pre) || Edges.size() != 1 || Edges[0].To != H || Edges[0].State == NoId ||
                        !S.Dom.Dominates(S.Loc[Limit].Block, Pre) || !S.Dom.Dominates(S.Loc[Length].Block, Pre) ||
                        !IR.Blocks[S.Loc[Length].Block].Exceptions.empty() || !S.Stable(Length, V, IR.Nodes[Length]))
                        continue;
                    if (DeoptFree)
                    {
                        if (Cap.Op != K::Constant && Cap.Op != K::CounterStart &&
                            (!Exact.contains(Limit) || Exact.at(Limit).Min < 0))
                            continue;
                        auto& Group = VersionGroups[Pre];
                        Group.Header = H;
                        Group.Guards.push_back(V);
                        Group.Checks.emplace(Limit, Length, Inclusive);
                        Handled = true;
                        break;
                    }
                    if (Cap.Op != K::Constant && Cap.Op != K::CounterStart)
                        continue;
                    EntryChecks.emplace(Pre, Limit, Length, Inclusive, Edges[0].State);
                    Drop[V] = true;
                    Handled = true;
                    break;
                }
                if (Cmp.Key != unsigned(Op::Less))
                    continue;
                if (Cmp.Op == K::F64Cmp)
                {
                    auto& L = IR.Nodes[Cmp.Inputs[0]];
                    auto& Len = IR.Nodes[Cmp.Inputs[1]];
                    if (L.Op == K::I64ToF64 && Len.Op == K::I64ToF64 && L.Inputs[0] == N.Inputs[0] &&
                        Len.Inputs[0] == N.Inputs[1])
                    {
                        Drop[V] = true;
                        Handled = true;
                    }
                }
            }
            // 无去优化 AOT 下支持底测循环：当索引静态上界 Exact.Max 已知且数组长度在循环前置块外提稳定时，
            // 对循环进行双版本化并在快速路径消除循环内 GuardBounds。
            if (DeoptFree && !Handled && Range != Exact.end() && Range->second.Max < MaxExact &&
                Limit.Op == K::LoadArrayLen && IR.Blocks[S.Loc[N.Inputs[1]].Block].Exceptions.empty() &&
                S.Stable(N.Inputs[1], V, Limit))
            {
                auto Length = N.Inputs[1];
                BlockId BestH = NoId, BestPre = NoId;
                for (BlockId H = 0; H < IR.Blocks.size(); ++H)
                {
                    if (!S.Dom.Dominates(H, B))
                        continue;
                    const auto& Blk = IR.Blocks[H];
                    if (Blk.Pred.size() != 2)
                        continue;
                    auto Pre = Blk.Pred.front();
                    auto Back = Blk.Pred.back();
                    if (S.Dom.Dominates(H, Pre))
                        std::swap(Pre, Back);
                    if (S.Dom.Dominates(H, Pre) || !S.Dom.Dominates(H, Back))
                        continue;
                    const auto& Edges = IR.Blocks[Pre].End.Edges;
                    if (Edges.size() != 1 || Edges[0].To != H || Edges[0].State == NoId ||
                        !S.Dom.Dominates(S.Loc[Length].Block, Pre))
                        continue;
                    if (BestH == NoId || S.Dom.Depth[H] > S.Dom.Depth[BestH])
                    {
                        BestH = H;
                        BestPre = Pre;
                    }
                }
                if (BestH != NoId)
                {
                    auto& Group = VersionGroups[BestPre];
                    Group.Header = BestH;
                    Group.Guards.push_back(V);
                    Group.ConstChecks.emplace(Range->second.Max, Length);
                }
            }
        }
    }
    for (auto [Pre, Limit, Length, Inclusive, Snapshot] : EntryChecks)
    {
        auto State = IR.States[Snapshot];
        State.Stage = Phase::BeforeOp;
        auto Last = Limit;
        if (!Inclusive)
        {
            auto MinusOne = AddNode(IR, Pre, {K::Constant, Repr::I64, State.Function, State.Pc, {}, UINT64_MAX});
            Last =
                AddNode(IR, Pre, {K::I64Bin, Repr::I64, State.Function, State.Pc, {Last, MinusOne}, unsigned(Op::Add)});
        }
        IrNode Guard{K::GuardBounds, Repr::Void, State.Function, State.Pc, {Last, Length}};
        Guard.Speculative = true;
        Guard.Effects = MayDeopt;
        Guard.State = static_cast<StateId>(IR.States.size());
        IR.States.push_back(std::move(State));
        AddNode(IR, Pre, std::move(Guard));
    }
    if (DeoptFree && !VersionGroups.empty())
    {
        for (const auto& [Pre, Group] : VersionGroups)
        {
            if (IR.Blocks[Pre].End.Kind != Exit::Jump || IR.Blocks[Pre].End.Edges.size() != 1 ||
                IR.Blocks[Pre].End.Edges[0].To != Group.Header)
                continue;
            // 收集 Header 的自然循环体。
            std::set<BlockId> LoopBlocks{Group.Header};
            std::vector<BlockId> Work;
            for (auto Pred : IR.Blocks[Group.Header].Pred)
                if (S.Dom.Dominates(Group.Header, Pred))
                    Work.push_back(Pred);
            while (!Work.empty())
            {
                auto Cur = Work.back();
                Work.pop_back();
                if (!LoopBlocks.insert(Cur).second)
                    continue;
                for (auto Pred : IR.Blocks[Cur].Pred)
                    Work.push_back(Pred);
            }
            if (!std::ranges::all_of(Group.Guards, [&](ValueId G) { return LoopBlocks.contains(S.Loc[G].Block); }))
                continue;
            const auto& Entry = IR.Blocks[Pre].End.Edges[0];
            auto State = IR.States[Entry.State];
            Values Conds;
            for (auto [Limit, Length, Inclusive] : Group.Checks)
            {
                auto CmpOp = Inclusive ? unsigned(Op::Less) : unsigned(Op::LessEqual);
                auto Ok = AddNode(IR, Pre, {K::I64Cmp, Repr::Bool, State.Function, State.Pc, {Limit, Length}, CmpOp});
                Conds.push_back(Ok);
            }
            for (auto [MaxVal, Length] : Group.ConstChecks)
            {
                auto MaxNode = AddNode(IR, Pre, {K::Constant, Repr::I64, State.Function, State.Pc, {}, uint64_t(MaxVal)});
                auto Ok = AddNode(IR, Pre,
                                  {K::I64Cmp, Repr::Bool, State.Function, State.Pc, {MaxNode, Length}, unsigned(Op::Less)});
                Conds.push_back(Ok);
            }
            auto Ver = VersionLoop(IR, Pre, Group.Header, LoopBlocks, Conds);
            if (!Ver)
                continue;
            const auto OldSize = Drop.size();
            Drop.resize(IR.Nodes.size());
            for (auto [OrigV, FastV] : Ver->Values)
                if (OrigV < OldSize && Drop[OrigV])
                    Drop[FastV] = true;
            for (auto G : Group.Guards)
                Drop[Ver->Values.at(G)] = true;
        }
    }
    Drop.resize(IR.Nodes.size());
    RemoveNodes(IR, Drop);
}

// 当 ResolveScalar 对应的 LoadExport（及其输入 LoadGlobal）无其他外部使用者时，
// 消除已冗余的全局/导出表查表与守卫（包括循环外提后被支配，以及同基本块内无副作用紧邻两种情况）。
void EliminateBoundScalarLookups(FunctionIR& IR, bool DeoptFree = false)
{
    std::vector<ValueId> Resolvers;
    for (ValueId V = 0; V < IR.Nodes.size(); ++V)
        if (IR.Nodes[V].Op == K::ResolveScalar)
            Resolvers.push_back(V);
    if (Resolvers.empty())
        return;
    // 在 DeoptFree 下，绑定导入的 CallScalar 快慢路径均直接由 ExportSite 恢复，不读取 FrameState 中被消费的
    // 窗口槽位 A+1（LoadExport 结果）；剔除该死窗口槽位可解除对已外提或紧邻 ResolveScalar 的 LoadExport/LoadGlobal 锁死。
    if (DeoptFree)
    {
        for (ValueId V = 0; V < IR.Nodes.size(); ++V)
        {
            auto& N = IR.Nodes[V];
            if (N.Op != K::CallScalar || N.State == NoId || N.Inputs.empty())
                continue;
            const auto& First = IR.Nodes[N.Inputs[0]];
            if (First.Op != K::ResolveScalar)
                continue;
            const auto& CallI = InstructionOf(IR, N);
            const unsigned TargetReg = CallI.A + 1;
            const auto& OrigState = IR.States[N.State];
            bool HasDeadExportSlot = false;
            for (const auto& Slot : OrigState.Slots)
            {
                if (Slot.Register == TargetReg && !Slot.Home && Slot.Value != NoId &&
                    IR.Nodes[Slot.Value].Op == K::LoadExport && IR.Nodes[Slot.Value].Function == First.Function &&
                    IR.Nodes[Slot.Value].Pc == First.Key)
                {
                    HasDeadExportSlot = true;
                    break;
                }
            }
            if (!HasDeadExportSlot)
                continue;
            auto Cloned = OrigState;
            std::erase_if(Cloned.Slots,
                          [&](const FrameSlot& Slot)
                          {
                              return Slot.Register == TargetReg && !Slot.Home && Slot.Value != NoId &&
                                     IR.Nodes[Slot.Value].Op == K::LoadExport &&
                                     IR.Nodes[Slot.Value].Function == First.Function &&
                                     IR.Nodes[Slot.Value].Pc == First.Key;
                          });
            N.State = static_cast<StateId>(IR.States.size());
            IR.States.push_back(std::move(Cloned));
        }
    }
    Scope S(IR);
    std::vector<unsigned> Uses(IR.Nodes.size());
    std::vector<unsigned> StateUses(IR.Nodes.size());
    auto CountState = [&](StateId Sid, int Delta)
    {
        for (; Sid != NoId; Sid = IR.States[Sid].Caller)
        {
            for (const auto& Slot : IR.States[Sid].Slots)
            {
                if (Slot.Value != NoId)
                    StateUses[Slot.Value] += Delta;
                if (Slot.Present != NoId)
                    StateUses[Slot.Present] += Delta;
            }
            for (auto A : IR.States[Sid].Arguments)
                if (A != NoId)
                    StateUses[A] += Delta;
        }
    };
    for (ValueId V = 0; V < IR.Nodes.size(); ++V)
    {
        const auto& N = IR.Nodes[V];
        for (auto A : N.Inputs)
            ++Uses[A];
        CountState(N.State, 1);
        CountState(N.Committed, 1);
    }
    for (const auto& B : IR.Blocks)
    {
        if (B.End.Input != NoId)
            ++Uses[B.End.Input];
        CountState(B.End.State, 1);
        for (const auto& E : B.End.Edges)
        {
            for (auto A : E.Args)
                ++Uses[A];
            CountState(E.State, 1);
        }
        for (const auto& E : B.Exceptions)
            CountState(E.State, 1);
    }
    auto SideEffectFreeBetween = [&](BlockId B, unsigned FirstOrder, unsigned LastOrder)
    {
        const auto& Code = IR.Blocks[B].Code;
        for (unsigned I = FirstOrder; I + 1 < LastOrder; ++I)
        {
            const auto& Mid = IR.Nodes[Code[I]];
            if (Mid.Effects & (MayThrow | MayGC | MayCall | MayWrite | MayDeopt))
                return false;
        }
        return true;
    };
    auto IsExceptionSite = [&](ValueId Id)
    {
        if (Id >= S.Loc.size())
            return false;
        const auto& Exc = IR.Blocks[S.Loc[Id].Block].Exceptions;
        return std::ranges::any_of(Exc, [&](const ExceptionEdge& Edge) { return Edge.Site == Id; });
    };
    std::vector<bool> Drop(IR.Nodes.size());
    for (ValueId E = 0; E < IR.Nodes.size(); ++E)
    {
        const auto& N = IR.Nodes[E];
        if (N.Op != K::LoadExport || Uses[E] != 0 || IsExceptionSite(E))
            continue;
        CountState(N.State, -1);
        bool Dominated = std::ranges::any_of(Resolvers, [&](ValueId R)
                                             {
                                                 const auto& RN = IR.Nodes[R];
                                                 return RN.Function == N.Function && RN.Key == N.Pc && S.Before(R, E);
                                             });
        if (Dominated && StateUses[E] == 0)
        {
            Drop[E] = true;
            if (!N.Inputs.empty())
            {
                ValueId G = N.Inputs[0];
                --Uses[G];
                if (IR.Nodes[G].Op == K::LoadGlobal && Uses[G] == 0 && !IsExceptionSite(G))
                {
                    CountState(IR.Nodes[G].State, -1);
                    if (StateUses[G] == 0 &&
                        std::ranges::any_of(Resolvers, [&](ValueId R)
                                            {
                                                const auto& RN = IR.Nodes[R];
                                                return RN.Function == N.Function && RN.Key == N.Pc && S.Before(R, G);
                                            }))
                        Drop[G] = true;
                    else
                        CountState(IR.Nodes[G].State, 1);
                }
            }
            continue;
        }
        // 非循环路径：若同基本块内存在对应 ResolveScalar 且与 LoadGlobal/LoadExport 间无副作用，
        // 将 ResolveScalar 的 deopt 状态回退到 LoadGlobal 之前，从而彻底消除死查表与冗余 deopt 点。
        if (!N.Inputs.empty())
        {
            ValueId G = N.Inputs[0];
            auto It = std::ranges::find_if(Resolvers, [&](ValueId R)
                                           {
                                               const auto& RN = IR.Nodes[R];
                                               return RN.Function == N.Function && RN.Key == N.Pc &&
                                                      S.Loc[R].Block == S.Loc[E].Block &&
                                                      S.Loc[R].Index > S.Loc[E].Index && RN.State != NoId &&
                                                      SideEffectFreeBetween(S.Loc[E].Block, S.Loc[E].Index,
                                                                            S.Loc[R].Index);
                                           });
            if (It != Resolvers.end())
            {
                ValueId R = *It;
                StateId OldState = IR.Nodes[R].State;
                bool CanDropG = IR.Nodes[G].Op == K::LoadGlobal && Uses[G] == 1 && !IsExceptionSite(G) &&
                                S.Loc[G].Block == S.Loc[E].Block && S.Loc[G].Index < S.Loc[E].Index &&
                                IR.Nodes[G].State != NoId &&
                                SideEffectFreeBetween(S.Loc[E].Block, S.Loc[G].Index, S.Loc[E].Index);
                StateId TargetState = CanDropG ? IR.Nodes[G].State : N.State;
                if (TargetState != NoId && IR.States[TargetState].Function == IR.Nodes[R].Function)
                {
                    CountState(OldState, -1);
                    CountState(TargetState, 1);
                    if (StateUses[E] == 0)
                    {
                        IR.Nodes[R].State = TargetState;
                        IR.Nodes[R].Pc = IR.States[TargetState].Pc;
                        IR.Nodes[R].Speculative = true;
                        Drop[E] = true;
                        --Uses[G];
                        if (CanDropG)
                        {
                            CountState(IR.Nodes[G].State, -1);
                            if (StateUses[G] == 0)
                                Drop[G] = true;
                            else
                                CountState(IR.Nodes[G].State, 1);
                        }
                        continue;
                    }
                    CountState(TargetState, -1);
                    CountState(OldState, 1);
                }
            }
        }
        CountState(N.State, 1);
    }
    if (std::ranges::any_of(Drop, std::identity{}))
        RemoveNodes(IR, Drop);
}

// 消除同接收者同一 GuardShape 上已被支配的冗余动态字段 CheckStore：
// 1. 已被同 ShapeSite 的 LoadDynField.f64 证明接受 Number；
// 2. 已被同 ShapeSite 且同原始类型契约的更早 CheckStore 支配。
void EliminateRedundantCheckStores(FunctionIR& IR)
{
    std::vector<ValueId> Checks, NumericReads;
    for (ValueId V = 0; V < IR.Nodes.size(); ++V)
    {
        const auto& N = IR.Nodes[V];
        if (!N.Guarded || N.Inputs.empty() || IR.Nodes[N.Inputs[0]].Op != K::GuardShape)
            continue;
        if (N.Op == K::LoadDynField && N.Type == Repr::F64)
            NumericReads.push_back(V);
        else if (N.Op == K::CheckStore && N.Inputs.size() == 2 && InstructionOf(IR, N).Code == Op::SetField &&
                 Bytecode::PrimitiveValueType(IR.Nodes[N.Inputs[1]].Fact.Tag).has_value())
            Checks.push_back(V);
    }
    if (Checks.empty())
        return;
    Scope S(IR);
    std::vector<bool> Drop(IR.Nodes.size());
    for (ValueId V : Checks)
    {
        const auto& N = IR.Nodes[V];
        const ValueId Shape = N.Inputs[0];
        const auto ValTag = IR.Nodes[N.Inputs[1]].Fact.Tag;
        if (ValTag == Bytecode::Kind::Number &&
            std::ranges::any_of(NumericReads, [&](ValueId R)
                                { return IR.Nodes[R].Inputs[0] == Shape && S.Before(R, V); }))
        {
            Drop[V] = true;
            continue;
        }
        if (std::ranges::any_of(Checks, [&](ValueId D)
                                {
                                    return D != V && !Drop[D] && IR.Nodes[D].Inputs[0] == Shape &&
                                           IR.Nodes[D].Inputs[1] != NoId &&
                                           IR.Nodes[IR.Nodes[D].Inputs[1]].Fact.Tag == ValTag && S.Before(D, V);
                                }))
            Drop[V] = true;
    }
    if (std::ranges::any_of(Drop, std::identity{}))
        RemoveNodes(IR, Drop);
}
} // namespace

void ForwardValues(FunctionIR& IR, const std::vector<std::pair<ValueId, ValueId>>& Copies)
{
    Renames R(IR.Nodes.size());
    for (auto [From, To] : Copies)
        R.Map[From] = To;
    R.Apply(IR);
}

// 标记可达的节点与 FrameState 并压缩重编号；EliminateDead 为 true 时同时剔除无副作用死节点与死 Phi。
void PackIr(FunctionIR& IR, bool EliminateDead)
{
    std::vector<bool> Live(IR.Nodes.size()), StateLive(IR.States.size());
    std::vector<Values> Incoming(IR.Nodes.size());
    Values Work;
    auto Use = [&](ValueId V)
    {
        if (V != NoId && !Live[V])
        {
            Live[V] = true;
            Work.push_back(V);
        }
    };
    auto State = [&](StateId S)
    {
        while (S != NoId && !StateLive[S])
        {
            StateLive[S] = true;
            for (auto& Slot : IR.States[S].Slots)
            {
                Use(Slot.Value);
                Use(Slot.Present);
            }
            for (auto A : IR.States[S].Arguments)
                Use(A);
            S = IR.States[S].Caller;
        }
    };
    for (auto& B : IR.Blocks)
    {
        if (!EliminateDead)
            for (auto P : B.Params)
                Use(P);
        for (auto V : B.Code)
            if (!EliminateDead || IR.Nodes[V].Effects || IR.Nodes[V].Committed != NoId)
                Use(V);
        for (auto& E : B.End.Edges)
        {
            State(E.State);
            auto& Params = IR.Blocks[E.To].Params;
            for (unsigned J = 0; J < Params.size(); ++J)
                Incoming[Params[J]].push_back(E.Args[J]);
        }
        Use(B.End.Input);
        State(B.End.State);
        for (auto& E : B.Exceptions)
            State(E.State);
    }
    while (!Work.empty())
    {
        auto V = Work.back();
        Work.pop_back();
        auto& N = IR.Nodes[V];
        for (auto A : N.Inputs)
            Use(A);
        for (auto A : Incoming[V])
            Use(A);
        State(N.State);
        State(N.Committed);
    }
    Values Map(Live.size(), NoId), States(StateLive.size(), NoId);
    std::vector<IrNode> Nodes;
    std::vector<FrameState> Kept;
    for (ValueId V = 0; V < Live.size(); ++V)
        if (Live[V])
        {
            Map[V] = static_cast<ValueId>(Nodes.size());
            Nodes.push_back(std::move(IR.Nodes[V]));
        }
    for (StateId S = 0; S < StateLive.size(); ++S)
        if (StateLive[S])
        {
            States[S] = static_cast<StateId>(Kept.size());
            Kept.push_back(std::move(IR.States[S]));
        }
    auto Remap = [](auto& Map, auto& Id)
    {
        if (Id != NoId)
            Id = Map.at(Id);
    };
    for (auto& N : Nodes)
    {
        for (auto& A : N.Inputs)
            Remap(Map, A);
        Remap(States, N.State);
        Remap(States, N.Committed);
    }
    for (auto& S : Kept)
    {
        Remap(States, S.Caller);
        for (auto& Slot : S.Slots)
        {
            Remap(Map, Slot.Value);
            Remap(Map, Slot.Present);
        }
        for (auto& A : S.Arguments)
            Remap(Map, A);
    }
    for (auto& B : IR.Blocks)
        for (auto& E : B.End.Edges)
        {
            Values KeptArgs;
            auto& Params = IR.Blocks[E.To].Params;
            for (unsigned J = 0; J < Params.size(); ++J)
                if (Live[Params[J]])
                    KeptArgs.push_back(Map[E.Args[J]]);
            E.Args = std::move(KeptArgs);
        }
    for (auto& B : IR.Blocks)
    {
        std::erase_if(B.Code, [&](auto V) { return !Live[V]; });
        std::erase_if(B.Params, [&](auto V) { return !Live[V]; });
        for (auto& V : B.Code)
            Remap(Map, V);
        for (auto& V : B.Params)
            Remap(Map, V);
        Remap(Map, B.End.Input);
        Remap(States, B.End.State);
        for (auto& E : B.End.Edges)
            Remap(States, E.State);
        for (auto& E : B.Exceptions)
        {
            Remap(Map, E.Site);
            Remap(States, E.State);
        }
    }
    IR.Nodes = std::move(Nodes);
    IR.States = std::move(Kept);
    RebuildLinks(IR);
}

// 消除无值使用者、无帧状态引用的只读顶层 def 全局加载（如 CallGlobal 内联/直调后残留的 LoadGlobal），
// 避免其伪 MayThrow/MayDeopt 副作用阻碍循环内标量替换与代码清理。
void EliminateDeadDefGlobals(FunctionIR& IR)
{
    if (IR.Owner->DeclarationInitializer && IR.Function == *IR.Owner->DeclarationInitializer)
        return;
    bool AnyLoadGlobal = false;
    for (const auto& N : IR.Nodes)
        if (N.Op == K::LoadGlobal)
        {
            AnyLoadGlobal = true;
            break;
        }
    if (!AnyLoadGlobal)
        return;
    std::vector<unsigned> Uses(IR.Nodes.size());
    std::vector<unsigned> StateUses(IR.Nodes.size());
    auto CountState = [&](StateId Sid, int Delta)
    {
        for (; Sid != NoId; Sid = IR.States[Sid].Caller)
        {
            for (const auto& Slot : IR.States[Sid].Slots)
            {
                if (Slot.Value != NoId)
                    StateUses[Slot.Value] += Delta;
                if (Slot.Present != NoId)
                    StateUses[Slot.Present] += Delta;
            }
            for (auto A : IR.States[Sid].Arguments)
                if (A != NoId)
                    StateUses[A] += Delta;
        }
    };
    for (const auto& N : IR.Nodes)
    {
        for (auto A : N.Inputs)
            ++Uses[A];
        CountState(N.State, 1);
        CountState(N.Committed, 1);
    }
    for (const auto& B : IR.Blocks)
    {
        if (B.End.Input != NoId)
            ++Uses[B.End.Input];
        CountState(B.End.State, 1);
        for (const auto& E : B.End.Edges)
        {
            for (auto A : E.Args)
                ++Uses[A];
            CountState(E.State, 1);
        }
        for (const auto& E : B.Exceptions)
            CountState(E.State, 1);
    }
    std::vector<bool> Drop(IR.Nodes.size());
    bool Changed = false;
    for (ValueId V = 0; V < IR.Nodes.size(); ++V)
    {
        const auto& N = IR.Nodes[V];
        if (N.Op != K::LoadGlobal || Uses[V] != 0)
            continue;
        if (IR.Owner->DeclarationInitializer && N.Function == *IR.Owner->DeclarationInitializer)
            continue;
        if (N.Key >= IR.Owner->Constants.size() || IR.Owner->Constants[N.Key].Type != Constant::Kind::String)
            continue;
        const auto& Name = IR.Owner->Constants[N.Key].Text;
        auto It = IR.Owner->Bindings.find(Name);
        if (It == IR.Owner->Bindings.end() || It->second.Kind != BindingKind::Def)
            continue;
        CountState(N.State, -1);
        if (StateUses[V] == 0)
        {
            Drop[V] = true;
            Changed = true;
        }
        else
            CountState(N.State, 1);
    }
    if (Changed)
        RemoveNodes(IR, Drop);
}

// SSA IR 主优化管线入口：按阶段编排内联、特化、GVN、LICM、循环整数化、边界消除、SROA 与根图计算，并在首尾校验 IR。
IrOptimizationStats OptimizeIr(FunctionIR& IR, const IrProfile& Profile, const InlineOptions& Inlining)
{
    IrOptimizationStats Stats;
    VerifyIr(IR);
    SimplifyPhis(IR);
    Inline(IR, Profile, Inlining, Stats);
    PruneBlocks(IR);
    SimplifyPhis(IR);
    SpecializeLocalArrays(IR);
    const bool DeoptFree = Inlining.DeoptFree;
    SpecializeScriptReads(IR, DeoptFree);
    NumberValues(IR, false, DeoptFree);
    SpecializeNumericFieldReads(IR);
    Hoist(IR, Stats, DeoptFree);
    NumberValues(IR, true, DeoptFree);
    PruneBlocks(IR);
    Canonicalize(IR);
    auto Exact = LowerCounters(IR, Stats, DeoptFree);
    FloatPhis(IR);
    Canonicalize(IR);
    SimplifyPhis(IR);
    LowerAffineLoops(IR, Exact, Stats, DeoptFree);
    SimplifyBitwise(IR, Exact);
    LowerOffsets(IR, Exact);
    LowerIndexPhis(IR, Exact, DeoptFree);
    LowerOffsets(IR, Exact);
    LowerForeignIntegers(IR, Exact);
    SimplifyBounds(IR, Exact, DeoptFree);
    NumberValues(IR, false, DeoptFree);
    NumberValues(IR, true, DeoptFree);
    Canonicalize(IR);
    EliminateBoundScalarLookups(IR, DeoptFree);
    EliminateDeadDefGlobals(IR);
    EliminateRedundantCheckStores(IR);
    PackIr(IR, true);
    LowerRecoveryPhis(IR);
    PackIr(IR, true);
    Stats.ObjectsReplaced = ReplaceLocalObjects(IR, DeoptFree);
    if (Stats.ObjectsReplaced)
    {
        SimplifyPhis(IR);
        PackIr(IR, true);
    }
    IdentifyVirtualClosures(IR);
    ComputeRoots(IR);
    VerifyIr(IR);
    return Stats;
}
} // namespace Feather::Codegen
