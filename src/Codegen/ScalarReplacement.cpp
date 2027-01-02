// 实现局部对象与局部数组的标量替换优化（SROA / Escape-free Allocation Elision），
// 将不逃逸的堆分配降级为 SSA 标量与 GuardAllocation 守卫，消除运行时堆分配开销。
#include "IrInternal.h"
#include "../TypeParameters.hpp"
#include <algorithm>
#include <bit>

namespace Feather::Codegen
{
namespace
{
using K = IrOp;
using T = Bytecode::Kind;
using Location = std::pair<BlockId, size_t>;

bool Allocation(const IrNode& N)
{
    return N.Op == K::NewInstance || N.Op == K::NewArray;
}

// 追踪每个分配对象的全部直接与隐式使用者（包括内联帧物化、异常延续、边参数与内部指针），
// 绝不仅凭类契约推断对象身份。
struct ObjectUses
{
    std::vector<ValueId> Origin;
    std::vector<std::vector<ValueId>> Users;
    std::vector<std::vector<Edge*>> Metadata;
    std::vector<Location> Position;
    DominatorTree Dom;

    bool Available(const FunctionIR& IR, ValueId V, Location At) const
    {
        const auto [Block, Pos] = Position[V];
        if (Block != At.first)
            return Dom.Dominates(Block, At.first);
        return IR.Nodes[V].Op == K::Phi || Pos < At.second;
    }

    explicit ObjectUses(FunctionIR& IR)
        : Origin(IR.Nodes.size(), NoId), Users(IR.Nodes.size()), Metadata(IR.Nodes.size()), Position(IR.Nodes.size()),
          Dom(Dominators(IR))
    {
        std::vector<bool> Known(IR.Nodes.size());
        std::vector<ValueId> Path;
        for (ValueId V = 0; V < IR.Nodes.size(); ++V)
        {
            auto A = V;
            while (!Known[A])
            {
                Known[A] = true;
                const auto& N = IR.Nodes[A];
                if (Allocation(N))
                    Origin[A] = A;
                if (N.Op != K::GuardNonNull && N.Op != K::InlineArgument && N.Op != K::CheckValue &&
                    N.Op != K::CheckReturn)
                    break;
                Path.push_back(A);
                A = N.Inputs.front();
            }
            for (auto Alias : Path)
                Origin[Alias] = Origin[A];
            Path.clear();
        }
        std::vector<std::vector<ValueId>> StateObjects(IR.States.size());
        auto Add = [&](std::vector<ValueId>& Objects, ValueId V)
        {
            if (V != NoId && Origin[V] != NoId)
                Objects.push_back(Origin[V]);
        };
        for (StateId S = 0; S < IR.States.size(); ++S)
        {
            auto& Objects = StateObjects[S];
            for (auto& Slot : IR.States[S].Slots)
                Add(Objects, Slot.Value);
            for (auto A : IR.States[S].Arguments)
                Add(Objects, A);
        }
        // 节点使用者按 ValueId 升序追加，末尾用 NoId 哨兵表示被终结符或控制流边使用。
        auto Record = [&](ValueId Object, ValueId User)
        {
            auto& List = Users[Object];
            if (List.empty() || List.back() != User)
                List.push_back(User);
        };
        auto Observe = [&](StateId S, ValueId User)
        {
            for (; S != NoId; S = IR.States[S].Caller)
                for (auto Object : StateObjects[S])
                    Record(Object, User);
        };
        auto Use = [&](ValueId V, ValueId User)
        {
            if (V != NoId && Origin[V] != NoId)
                Record(Origin[V], User);
        };
        for (ValueId V = 0; V < IR.Nodes.size(); ++V)
        {
            const auto& N = IR.Nodes[V];
            for (auto A : N.Inputs)
                Use(A, V);
            Observe(N.State, V);
            Observe(N.Committed, V);
        }
        for (BlockId Id = 0; Id < IR.Blocks.size(); ++Id)
        {
            auto& B = IR.Blocks[Id];
            for (auto P : B.Params)
                Position[P] = {Id, 0};
            for (size_t I = 0; I < B.Code.size(); ++I)
                Position[B.Code[I]] = {Id, I};
            Use(B.End.Input, NoId);
            Observe(B.End.State, NoId);
            for (auto& E : B.End.Edges)
            {
                for (auto A : E.Args)
                    Use(A, NoId);
                // 最后一轮循环变换后，普通边仅传递 SSA 参数，两个后端均直接跳转；异常边仍需发布快照。
                for (auto S = E.State; S != NoId; S = IR.States[S].Caller)
                    for (auto Object : StateObjects[S])
                        Metadata[Object].push_back(&E);
            }
            for (const auto& E : B.Exceptions)
                Observe(E.State, NoId);
        }
    }
};

// 仅允许构造过程不涉及导入类、泛型替换、复合初始化器或运行时默认值校验的简单本地类参与 SROA。
bool SimpleConstruction(const FunctionIR& IR, const IrNode& N)
{
    if (N.Fact.Tag != T::NonNullClass || !N.Inputs.empty())
        return false;
    const auto& M = *IR.Owner;
    const auto& C = M.Classes[N.Fact.Id];
    if (C.Interface || C.NativeModule || !C.ImportAlias.empty() || C.PartialImport)
        return false;
    if (InstructionOf(IR, N).Code == Op::NewTypedInstance &&
        (!M.IsClosedType(TypeId(N.Key)) || !IsLocalContract(M, TypeId(N.Key))))
        return false;
    for (const auto& Super : C.Supertypes)
    {
        auto It = std::ranges::find(M.Classes, Super, &ClassLayout::Name);
        if (It == M.Classes.end() || !It->ImportAlias.empty() || It->NativeModule)
            return false;
    }
    for (const auto& Field : C.Fields)
    {
        const auto& Type = M.Types[Field.Contract];
        if (Field.Initializer == FieldDefault::EmptyArray)
            return false;
        if (!M.IsClosedType(Field.Contract) || !IsLocalContract(M, Field.Contract))
            return false;
        if (Type.Kind == TypeKind::Primitive && Field.Initializer == FieldDefault::Implicit &&
            (PrimitiveStorage(Type.Name) != StorageKind::Boxed || Type.Name == "string"))
            continue;
        // CreateInstance 在构造函数执行前就会校验默认值，即使只写字段也不能掩盖失败的类型检查（如隐式 null 的 Array）。
        const auto& Base = Type.Kind == TypeKind::Apply ? M.Types[Type.Children.front()] : Type;
        if (Type.Kind == TypeKind::Apply && Field.Default.GetType() != ValueType::Null)
            return false;
        if (!M.Accepts(Type.Kind == TypeKind::Apply ? Base.Name : M.TypeName(Field.Contract), Field.Default))
            return false;
    }
    return true;
}

IrNode InitialValue(const ClassField& Field, const IrNode& Read)
{
    const auto& D = Field.Default;
    const bool Implicit = D.GetType() == ValueType::Null;
    IrNode N{K::Constant, Read.Type, Read.Function, Read.Pc};
    switch (Read.Type)
    {
    case Repr::F64:
        N.Fact = {T::Number};
        N.Key = std::bit_cast<uint64_t>(Implicit ? 0.0 : D.AsNumber());
        break;
    case Repr::Bool:
        N.Fact = {T::Bool};
        N.Key = !Implicit && D.AsBool();
        break;
    case Repr::I64:
        N.Fact = {T::Byte};
        N.Key = Implicit ? 0 : D.AsByte();
        break;
    default:
        N.Op = K::Null;
        N.Fact = {T::Null};
        break;
    }
    return N;
}

// 按需反向查找每个对象字段的最近写入；在基本块入口先预留 Phi 再递归访问前驱以支持循环回边，
// 后续由 SimplifyPhis 折叠不变量字段与单前驱拷贝。
struct FieldValues
{
    FunctionIR& IR;
    ValueId Object;
    Location Allocation;
    size_t OriginalNodes = IR.Nodes.size();
    using Slot = std::pair<BlockId, unsigned>;
    std::map<Slot, std::map<size_t, ValueId>> Stores;
    std::map<Slot, ValueId> Entries;
    std::map<unsigned, ValueId> Defaults;

    struct Merge
    {
        Slot Where;
        ValueId Phi, Read;
    };

    std::vector<Merge> Pending;
    std::vector<std::pair<Edge*, ValueId>> Arguments;

    ValueId Before(Location At, ValueId Read)
    {
        const auto N = IR.Nodes[Read];
        const auto [B, Pos] = At;
        const auto Field = unsigned(N.Key);
        auto& Writes = Stores[{B, Field}];
        auto It = Writes.lower_bound(Pos);
        ValueId V;
        if (It != Writes.begin())
        {
            V = std::prev(It)->second;
        }
        else if (B == Allocation.first && Pos > Allocation.second)
        {
            const auto& F = IR.Owner->Classes[IR.Nodes[Object].Fact.Id].Fields.at(Field);
            // 装箱字面量默认值（含隐式空字符串）需要真实运行时对象；若存在支配写入则会绕过此分支。
            if (N.Type == Repr::Boxed &&
                (F.Default.GetType() != ValueType::Null || IR.Owner->Types[F.Contract].Name == "string"))
                return NoId;
            auto [D, New] = Defaults.try_emplace(Field, ValueId(IR.Nodes.size()));
            if (New)
                IR.Nodes.push_back(InitialValue(F, N));
            V = D->second;
        }
        else
        {
            if (IR.Blocks[B].Pred.empty() || IR.Blocks[B].CatchPc != NoId || B == Allocation.first)
                return NoId;
            auto [P, New] = Entries.try_emplace({B, Field}, ValueId(IR.Nodes.size()));
            V = P->second;
            if (New)
            {
                IR.Nodes.push_back({K::Phi, N.Type, N.Function, N.Pc, {}, 0, N.Fact});
                Pending.push_back({{B, Field}, V, Read});
            }
        }
        const auto& Value = IR.Nodes[V];
        if (Value.Type != N.Type || !Implies(*IR.Owner, Value, N.Fact))
            return NoId;
        // 可能抛出的装箱读取同时隐含异常值检查，所有真实传入定义必须证明该检查冗余。
        if (N.Type == Repr::Boxed && (N.Effects & MayThrow) && V < OriginalNodes)
        {
            switch (Value.Fact.Tag)
            {
            case T::Null:
            case T::Bool:
            case T::Byte:
            case T::Number:
            case T::String:
            case T::Class:
            case T::NonNullClass:
                break;
            default:
                return NoId;
            }
        }
        return V;
    }

    bool Finish()
    {
        for (size_t I = 0; I < Pending.size(); ++I)
        {
            const auto [Where, Phi, Read] = Pending[I];
            const auto B = Where.first;
            // A conditional may have two edges to the same block.
            std::set<BlockId> Preds(IR.Blocks[B].Pred.begin(), IR.Blocks[B].Pred.end());
            for (auto P : Preds)
            {
                auto V = Before({P, IR.Blocks[P].Code.size()}, Read);
                if (V == NoId)
                    return false;
                for (auto& E : IR.Blocks[P].End.Edges)
                    if (E.To == B)
                        Arguments.emplace_back(&E, V);
            }
        }
        return true;
    }

    void Apply() const
    {
        for (auto& M : Pending)
            IR.Blocks[M.Where.first].Params.push_back(M.Phi);
        for (auto [Edge, V] : Arguments)
            Edge->Args.push_back(V);
        auto& Code = IR.Blocks[Allocation.first].Code;
        for (auto [Field, V] : Defaults)
            Code.insert(Code.begin() + Allocation.second + 1, V);
    }
};

bool PlainEntry(const FunctionIR& IR, const IrNode& N)
{
    const auto& I = InstructionOf(IR, N);
    return !N.Guarded && (I.Code == Op::CallDirect || I.Code == Op::CallVirtual) && !NeedsArgumentChecks(IR, N);
}

// GuardAllocation 在原始分配点检查线程 GC 标志与所需最大帧深度。
// 后续的轮询/内联入口/提交仅在所有中间路径均保持该标志不变时才可被吸收（调用或真实分配会破坏该证明）。
bool GuardsCovered(const FunctionIR& IR, ValueId Object, std::vector<Location> Work)
{
    std::set<BlockId> VisitedEntries;
    std::vector<bool> Seen(IR.Nodes.size());
    while (!Work.empty())
    {
        auto [B, Pos] = Work.back();
        Work.pop_back();
        const auto& Block = IR.Blocks[B];
        bool Covered = false;
        while (Pos)
        {
            auto V = Block.Code[--Pos];
            if (V == Object || Seen[V])
            {
                Covered = true;
                break;
            }
            const auto& N = IR.Nodes[V];
            if ((N.Effects & (MayGC | MayCall)) && N.Op != K::SafepointPoll &&
                !(N.Op == K::InlineEnter && PlainEntry(IR, N)))
                return false;
            Seen[V] = true;
        }
        if (Covered || !VisitedEntries.insert(B).second)
            continue;
        if (Block.Pred.empty() || Block.CatchPc != NoId)
            return false;
        for (auto P : Block.Pred)
            Work.emplace_back(P, IR.Blocks[P].Code.size());
    }
    return true;
}

// 将原分配节点改写为 GuardAllocation 守卫，转发已替换的读取值并压缩 IR。
void ElideAllocation(FunctionIR& IR, ValueId Object, unsigned Depth,
                     const std::vector<std::pair<ValueId, ValueId>>& Copies)
{
    auto& Alloc = IR.Nodes[Object];
    Alloc.Op = K::GuardAllocation;
    Alloc.Type = Repr::Void;
    Alloc.Key = Depth;
    Alloc.Effects = MayDeopt;
    ForwardValues(IR, Copies);
    PackIr(IR, true);
}

// 在单基本块内按程序顺序模拟私有数组内容；遇到可观测身份、恢复点或非常量索引即放弃替换。
bool ReplaceArray(FunctionIR& IR, const ObjectUses& Uses, ValueId Object)
{
    const auto& Alloc = IR.Nodes[Object];
    auto Type = TypeId(Alloc.Key);
    if (!Alloc.Inputs.empty() || !IR.Owner->IsClosedType(Type) || !IsLocalContract(*IR.Owner, Type) ||
        !Uses.Metadata[Object].empty())
        return false;
    auto Users = Uses.Users[Object];
    auto Block = Uses.Position[Object].first;
    for (auto V : Users)
        if (Uses.Position[V].first != Block)
            return false;
    std::ranges::sort(Users, {}, [&](ValueId V) { return Uses.Position[V].second; });
    std::vector<ValueId> Elements;
    std::map<ValueId, size_t> Lengths;
    std::vector<std::pair<ValueId, ValueId>> Copies;
    for (auto V : Users)
    {
        const auto& N = IR.Nodes[V];
        if (N.Op == K::GuardBounds)
        {
            auto Length = Lengths.find(N.Inputs[1]);
            const auto& Index = IR.Nodes[N.Inputs[0]];
            if (Length == Lengths.end() || Index.Op != K::Constant || Index.Key >= Length->second)
                return false;
            continue;
        }
        if (N.Inputs.empty() || N.Inputs.front() != Object)
            return false;
        switch (N.Op)
        {
        case K::GuardAppendCapacity:
        case K::LoadArrayData:
            break;
        case K::LoadArrayLen:
            Lengths.emplace(V, Elements.size());
            break;
        case K::ArrayAppend:
        case K::StoreArrayElem:
        case K::LoadArrayElem:
        {
            if (N.Op != K::LoadArrayElem)
            {
                const auto& I = InstructionOf(IR, N);
                if (!(I.Flags & Instruction::Proven) || IR.Nodes[N.Inputs.back()].Type == Repr::Boxed)
                    return false;
            }
            if (N.Op == K::ArrayAppend)
            {
                Elements.push_back(N.Inputs.back());
                break;
            }
            const auto& Index = IR.Nodes[N.Inputs[2]];
            if (Index.Op != K::Constant || Index.Key >= Elements.size())
                return false;
            auto& Value = Elements[Index.Key];
            if (N.Op == K::StoreArrayElem)
                Value = N.Inputs.back();
            else if (IR.Nodes[Value].Type == N.Type)
                Copies.emplace_back(V, Value);
            else
                return false;
            break;
        }
        default:
            return false;
        }
    }
    for (auto V : Users)
        IR.Nodes[V].Effects = 0;
    for (auto [V, Size] : Lengths)
    {
        auto& N = IR.Nodes[V];
        N = {K::Constant, Repr::I64, N.Function, N.Pc, {}, Size};
    }
    ElideAllocation(IR, Object, 0, Copies);
    return true;
}

// 尝试对单个对象（或数组）分配执行 SROA：收集字段写入、提升前置非空守卫并验证所有读取的到达定义。
bool Replace(FunctionIR& IR, const ObjectUses& Uses, ValueId Object, bool DeoptFree)
{
    const auto& Users = Uses.Users[Object];
    const auto At = Uses.Position[Object];
    if ((!Users.empty() && Users.back() == NoId) || !IR.Blocks[At.first].Exceptions.empty())
        return false;
    if (IR.Nodes[Object].Op == K::NewArray)
        return ReplaceArray(IR, Uses, Object);
    if (!SimpleConstruction(IR, IR.Nodes[Object]))
        return false;

    FieldValues Fields{IR, Object, At};
    std::vector<ValueId> Reads, Detach, Drop;
    std::vector<Location> Checks;
    std::vector<std::pair<ValueId, ValueId>> Copies;
    std::vector<std::pair<ValueId, ValueId>> Guards;
    unsigned Depth = 0;
    for (auto V : Users)
    {
        const auto& N = IR.Nodes[V];
        const auto [B, Pos] = Uses.Position[V];
        const auto& I = InstructionOf(IR, N);
        const auto IsObject = [&](ValueId A)
        {
            return Uses.Origin[A] == Object;
        };
        const bool Receiver = !N.Inputs.empty() && IsObject(N.Inputs.front());
        if (std::ranges::any_of(IR.Blocks[B].Exceptions, [&](auto& E) { return E.Site == V; }))
            return false;
        if (N.Committed != NoId && N.Op != K::InlineLeave)
            return false;
        if (Receiver && (N.Op == K::GuardNonNull || N.Op == K::CheckValue || N.Op == K::InlineArgument))
        {
            // All downstream users of these identities are indexed.
        }
        else if (Receiver && (N.Op == K::LoadSlot || N.Op == K::StoreSlot))
        {
            const auto Storage = IR.Owner->FieldStorage(I.BC.C).Kind;
            if (Storage == StorageKind::Runtime)
                return false;
            if (N.Op == K::LoadSlot)
            {
                if (N.Type != StorageRepr(Storage))
                    return false;
                Reads.push_back(V);
            }
            else
            {
                auto A = N.Inputs.back();
                if (!(I.Flags & Instruction::Proven) || IsObject(A) || IR.Nodes[A].Type != StorageRepr(Storage))
                    return false;
                Fields.Stores[{B, unsigned(N.Key)}][Pos] = A;
            }
        }
        else if (Receiver && N.Op == K::WriteBarrier && !IsObject(N.Inputs[1]))
        {
            // Only the private destination disappears.
        }
        else if (N.Op == K::GuardNonNull && !Receiver)
        {
            // 失败时必须回放到分配之前，因此仅允许测试在分配点已可用的不可变 SSA 操作数；
            // InlineArgument 与成功的 CheckReturn 按位保持原值。
            auto A = N.Inputs.front();
            while (!Uses.Available(IR, A, At))
            {
                if (IR.Nodes[A].Op != K::InlineArgument && IR.Nodes[A].Op != K::CheckReturn)
                    return false;
                A = IR.Nodes[A].Inputs.front();
            }
            const auto Tag = IR.Nodes[A].Fact.Tag;
            const bool KnownNonNull = Tag == Bytecode::Kind::NonNullClass || Tag == Bytecode::Kind::NonNullContract ||
                                      Tag == Bytecode::Kind::String || Tag == Bytecode::Kind::Number ||
                                      Tag == Bytecode::Kind::Bool || Tag == Bytecode::Kind::Byte ||
                                      IR.Nodes[A].Op == K::NewInstance || IR.Nodes[A].Op == K::NewArray;
            if (KnownNonNull)
            {
                Copies.emplace_back(V, N.Inputs.front());
                Drop.push_back(V);
                continue;
            }
            if (std::ranges::any_of(IR.Blocks, [](auto& Block) { return !Block.Exceptions.empty(); }))
                return false;
            Guards.emplace_back(V, A);
            continue;
        }
        else if (N.Op == K::CheckReturn)
        {
            auto A = N.Inputs.front();
            const auto& F = BodyOf(IR, N.Function);
            if (!(Receiver && F.ProvenResult) && !ProvenReturn(IR, N.Function, A) &&
                !(IR.Nodes[A].Op == K::Null &&
                  (F.ReturnType.empty() || F.ReturnType == "dynamic" || F.ReturnType == "void")))
                return false;
            Copies.emplace_back(V, A);
        }
        else if (N.Op == K::InlineEnter && PlainEntry(IR, N))
        {
            Depth = std::max(Depth, CallDepth(IR, N.State));
            Checks.emplace_back(B, Pos);
        }
        else if (N.Op == K::InlineLeave || N.Op == K::SafepointPoll || N.Op == K::GuardAllocation)
        {
            if (N.Op == K::GuardAllocation)
                Depth = std::max(Depth, unsigned(N.Key));
            Checks.emplace_back(B, Pos);
        }
        else if (!(N.Effects & (MayGC | MayCall | MayThrow | MayDeopt)) && std::ranges::none_of(N.Inputs, IsObject))
        {
            Detach.push_back(V);
            continue;
        }
        else
            return false;
        Drop.push_back(V);
    }
    if (!Checks.empty() && !GuardsCovered(IR, Object, std::move(Checks)))
        return false;

    // 先暂存新生成的 SSA 节点，直到所有读取（含循环回边）均找到合法到达定义；失败时截断回滚原图。
    const auto Size = IR.Nodes.size();
    for (auto R : Reads)
    {
        auto A = Fields.Before(Uses.Position[R], R);
        if (A == NoId)
        {
            IR.Nodes.resize(Size);
            return false;
        }
        Copies.emplace_back(R, A);
    }
    if (!Fields.Finish() || (DeoptFree && !Guards.empty()))
    {
        IR.Nodes.resize(Size);
        return false;
    }
    Fields.Apply();
    for (auto [V, A] : Guards)
    {
        auto& N = IR.Nodes[V];
        N.Speculative = true;
        N.Effects = MayDeopt;
        N.State = IR.Nodes[Object].State;
        N.Function = IR.Nodes[Object].Function;
        N.Pc = IR.Nodes[Object].Pc;
        if (A == N.Inputs.front())
        {
            std::erase(IR.Blocks[Uses.Position[V].first].Code, V);
        }
        else
        {
            // 保留原有的强类型接收者与字段基址身份；前置等价位测试通过后，后续非空检查不会未命中。
            auto Test = N;
            Test.Inputs = {A};
            V = ValueId(IR.Nodes.size());
            IR.Nodes.push_back(std::move(Test));
        }
        auto& Code = IR.Blocks[At.first].Code;
        Code.insert(std::ranges::find(Code, Object), V);
    }
    for (auto E : Uses.Metadata[Object])
        E->State = NoId;
    for (auto V : Detach)
        IR.Nodes[V].State = NoId;
    for (auto V : Drop)
    {
        IR.Nodes[V].Effects = 0;
        IR.Nodes[V].Committed = NoId;
    }
    ElideAllocation(IR, Object, Depth, Copies);
    return true;
}
} // namespace

unsigned ReplaceLocalObjects(FunctionIR& IR, bool DeoptFree)
{
    unsigned Count = 0;
    for (;;)
    {
        if (std::ranges::none_of(IR.Nodes, Allocation))
            break;
        ObjectUses Uses(IR);
        // 较晚分配的对象往往先被消除；每次成功改写后重建使用索引，以便外层对象随之失去观察者。
        bool Changed = false;
        for (auto V = ValueId(IR.Nodes.size()); V-- > 0;)
            if (Allocation(IR.Nodes[V]) && Replace(IR, Uses, V, DeoptFree))
            {
                ++Count;
                Changed = true;
                break;
            }
        if (!Changed)
            break;
    }
    return Count;
}
} // namespace Feather::Codegen
