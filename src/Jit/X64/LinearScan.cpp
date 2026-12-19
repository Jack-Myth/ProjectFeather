// 实现 x64 JIT 的并行拷贝消解（ResolveMoves）与基于块局部活跃区间的 linear scan 寄存器分配器。
#include "LinearScan.h"
#include "../../Codegen/IrInternal.h"
#include <algorithm>
#include <array>
#include <queue>

namespace Feather::Jit::X64
{
std::vector<Copy> ResolveMoves(std::vector<Copy> Moves)
{
    std::erase_if(Moves, [](auto M) { return M.To == M.From; });
    std::vector<Copy> Result;
    while (!Moves.empty())
    {
        // 优先发出目标位置不再作为其它拷贝源的条目
        auto Ready = std::ranges::find_if(Moves, [&](auto M)
                                          { return std::ranges::find(Moves, M.To, &Copy::From) == Moves.end(); });
        if (Ready != Moves.end())
        {
            Result.push_back(*Ready);
            Moves.erase(Ready);
        }
        else
        {
            // 剩余拷贝形成纯环，借用临时位置（Bank::Temporary）打破循环依赖
            auto Old = Moves.front().From;
            Location Temp{Bank::Temporary, 0};
            Result.push_back({Temp, Old});
            for (auto& M : Moves)
                if (M.From == Old)
                    M.From = Temp;
        }
    }
    return Result;
}

Allocation::Allocation(const FunctionIR& F, bool DirectEntry) : Blocks(F.Blocks.size()), LiveIn(F.Blocks.size())
{
    // 阶段 1：扫描每个基本块内的定义与使用，构建局部区间与初始 LiveIn 集合
    std::vector<std::set<ValueId>> Defined(Blocks.size());
    auto Include = [&](BlockId B, ValueId V, unsigned First, unsigned Last)
    {
        auto [It, Added] = Blocks[B].try_emplace(V, Segment{First, Last, {}});
        if (!Added)
        {
            It->second.First = std::min(It->second.First, First);
            It->second.Last = std::max(It->second.Last, Last);
        }
    };
    for (BlockId B = 0; B < Blocks.size(); ++B)
    {
        const auto& Block = F.Blocks[B];
        unsigned Pos = 0;
        auto Def = [&](ValueId V)
        {
            if (F.Nodes[V].Type != Repr::Void)
            {
                Defined[B].insert(V);
                Include(B, V, Pos, Pos);
            }
        };
        auto Use = [&](ValueId V)
        {
            if (V == NoId)
                return;
            if (!Defined[B].contains(V))
                LiveIn[B].insert(V);
            Include(B, V, Defined[B].contains(V) ? Pos : 0, Pos);
        };
        auto State = [&](StateId Id)
        {
            while (Id != NoId)
            {
                const auto& S = F.States[Id];
                for (auto& Slot : S.Slots)
                {
                    if (!Slot.Home)
                        Use(Slot.Value);
                    Use(Slot.Present);
                }
                for (auto V : S.Arguments)
                    Use(V);
                Id = S.Caller;
            }
        };
        for (auto V : Block.Params)
            Def(V);
        for (auto V : Block.Code)
        {
            ++Pos;
            const auto& N = F.Nodes[V];
            for (auto U : N.Inputs)
                Use(U);
            for (auto U : N.Roots)
                Use(U);
            State(N.State);
            // 有副作用或携带反优化状态的节点必须在发生 miss/退回解释器前保持输入与前置状态位置不被结果覆盖
            const bool LateDefinition = !N.Effects && N.State == NoId && N.Committed == NoId;
            if (LateDefinition)
                ++Pos;
            Def(V);
            if (!LateDefinition)
                ++Pos;
            State(N.Committed);
        }
        ++Pos;
        Use(Block.End.Input);
        State(Block.End.State);
        for (auto& E : Block.End.Edges)
            for (auto V : E.Args)
                Use(V);
    }
    // 阶段 2：反向数据流不动点迭代，传播跨块 LiveIn 并补齐各块尾部的活跃区间
    bool Changed;
    do
    {
        Changed = false;
        for (size_t B = Blocks.size(); B-- > 0;)
        {
            const unsigned End = 2 * unsigned(F.Blocks[B].Code.size()) + 1;
            for (auto& E : F.Blocks[B].End.Edges)
            {
                for (auto V : LiveIn[E.To])
                {
                    if (!Defined[B].contains(V))
                        Changed |= LiveIn[B].insert(V).second;
                    Include(unsigned(B), V, Defined[B].contains(V) ? End : 0, End);
                }
            }
        }
    } while (Changed);

    // RSP、RAX/R10/R11 与 XMM0/1 固定保留为栈指针与暂存寄存器；
    // 常规物理入口将 R14/R15 专用于可重定位寄存器窗口与激活帧，DirectEntry 下则可将其释放参与分配。
    // 各运行时辅助调用的短固定区间由调用发射器自行保存。
    const uint32_t Gps = (0x3fff & ~0xc11u) | (DirectEntry ? 0xc000 : 0);
    constexpr uint32_t Xmms = 0xfffc;

    // 阶段 3：将每块的局部区间映射到全局线性坐标，并记录普通辅助调用与外部 C 调用点
    struct Range
    {
        BlockId Block;
        unsigned First, Last, CallsThrough = 0;
    };

    std::vector<std::vector<Range>> Ranges(F.Nodes.size());
    std::vector<unsigned> Calls;
    std::vector<unsigned> ForeignCalls;
    unsigned Base = 0;
    for (BlockId B = 0; B < Blocks.size(); ++B)
    {
        for (auto& [V, S] : Blocks[B])
        {
            const auto& N = F.Nodes[V];
            if (N.Op == IrOp::Constant || N.Op == IrOp::Null || N.Op == IrOp::Absent ||
                (N.Op == IrOp::Box && F.Nodes[N.Inputs[0]].Op == IrOp::Constant &&
                 F.Nodes[N.Inputs[0]].Type == Repr::F64))
                S.Place = {Bank::Literal, V};
            else
                Ranges[V].push_back({B, Base + S.First, Base + S.Last});
        }
        unsigned Pos = Base;
        for (auto V : F.Blocks[B].Code)
        {
            Pos += 2;
            const auto& N = F.Nodes[V];
            bool StoreCall = false;
            if (N.Op == IrOp::CheckStore)
            {
                const auto& I = F.Owner->Constants[N.Function].Function->Code[N.Pc];
                StoreCall = I.Code == Op::SetField || I.Code == Op::SetIndex ||
                            ((I.Code == Op::ArraySet || I.Code == Op::ArrayAppend) && !(I.Flags & Instruction::Proven));
            }
            if (N.Op == IrOp::CallForeign || N.Op == IrOp::CallScalar)
                ForeignCalls.push_back(Pos - 1);
            else if ((N.Effects & MayCall) || N.Op == IrOp::NewInstance || N.Op == IrOp::NewArray ||
                     N.Op == IrOp::LookupStringSlot || N.Op == IrOp::StringQuery || StoreCall)
                Calls.push_back(Pos - 1);
        }
        Base += 2 * unsigned(F.Blocks[B].Code.size()) + 2;
    }

    // 寄存器占用表精确追踪非连续空洞：即使某值在后续块仍需该寄存器，中间空闲段也可分配给其它值。
    using Occupancy = std::map<unsigned, unsigned>;
    std::array<Occupancy, 16> GpUse, XmmUse;
    std::vector<Occupancy> StackUse;
    auto Fits = [](const Occupancy& Used, Range R)
    {
        auto Next = Used.upper_bound(R.Last);
        return Next == Used.begin() || std::prev(Next)->second < R.First;
    };
    using Pending = std::tuple<unsigned, ValueId, unsigned>;

    struct Neighbor
    {
        BlockId Here, There;
        ValueId Other;
    };

    // 收集循环回边上的 (实参, Phi 参数) 邻接关系，作为寄存器合并（coalescing）偏好提示
    std::vector<std::vector<Neighbor>> BackedgeCopies(F.Nodes.size());
    auto Dom = Dominators(F);
    for (BlockId B = 0; B < Blocks.size(); ++B)
        for (auto& Edge : F.Blocks[B].End.Edges)
        {
            if (!Dom.Dominates(Edge.To, B))
                continue;
            for (unsigned J = 0; J < Edge.Args.size(); ++J)
            {
                auto Arg = Edge.Args[J], Phi = F.Blocks[Edge.To].Params[J];
                BackedgeCopies[Arg].push_back({B, Edge.To, Phi});
                BackedgeCopies[Phi].push_back({Edge.To, B, Arg});
            }
        }
    std::priority_queue<Pending, std::vector<Pending>, std::greater<>> Queue;
    for (ValueId V = 0; V < Ranges.size(); ++V)
    {
        if (Ranges[V].empty())
            continue;
        unsigned Count = 0;
        for (auto& R : Ranges[V])
        {
            Count += unsigned(std::ranges::upper_bound(Calls, R.Last) - std::ranges::lower_bound(Calls, R.First));
            // 仅跨越外部 C 调用且调用后继续活跃的值才受益于 callee-saved 寄存器，
            // 对易失寄存器需同时计入调用前保存与调用后重载的开销。
            if (R.First < R.Last)
                Count += 2 * unsigned(std::lower_bound(ForeignCalls.begin(), ForeignCalls.end(), R.Last) -
                                      std::upper_bound(ForeignCalls.begin(), ForeignCalls.end(), R.First));
            R.CallsThrough = Count;
        }
        Queue.emplace(Ranges[V][0].First, V, 0);
    }
    // 阶段 4：按区间起点优先队列执行贪心 linear scan，综合覆盖块数、跨调用保存开销与回边合并收益选寄存器
    while (!Queue.empty())
    {
        auto [Start, V, First] = Queue.top();
        Queue.pop();
        const auto& Life = Ranges[V];
        auto Kind = F.Nodes[V].Type == Repr::F64 ? Bank::Xmm : Bank::Gp;
        auto Mask = Kind == Bank::Gp ? Gps : Xmms;
        auto Preserved = Kind == Bank::Gp ? PreservedGp : PreservedXmm;
        auto& Registers = Kind == Bank::Gp ? GpUse : XmmUse;
        Location Best{Bank::Stack, 0};
        unsigned End = First;
        std::tuple<unsigned, bool, int> BestCost{};
        for (unsigned I = 0; I < 16; ++I)
        {
            if (!(Mask & (1u << I)))
                continue;
            unsigned J = First;
            while (J < Life.size() && Fits(Registers[I], Life[J]))
                ++J;
            if (J == First)
                continue;
            unsigned Saves = Life[J - 1].CallsThrough - (First ? Life[First - 1].CallsThrough : 0);
            const bool Nonvolatile = Preserved & (1u << I);
            const auto UsedMask = Kind == Bank::Gp ? GpMask : XmmMask;
            unsigned Cost = Nonvolatile ? unsigned(!(UsedMask & (1u << I))) : Saves;
            int Copies = 0;
            for (auto N : BackedgeCopies[V])
                if (Life[First].Block <= N.Here && N.Here <= Life[J - 1].Block &&
                    Blocks[N.There].at(N.Other).Place == Location{Kind, I})
                    ++Copies;
            auto Score = std::tuple{Cost, Nonvolatile != (Saves != 0), -Copies};
            if (J > End || (J == End && Score < BestCost))
            {
                End = J;
                Best = {Kind, I};
                BestCost = Score;
            }
        }
        if (End == First)
        {
            // 将当前块区间溢出到栈槽并从下一块重新扫描；控制流边拷贝消解器仅在真正使用该值的路径上执行重载。
            while (Best.Index < StackUse.size() && !Fits(StackUse[Best.Index], Life[First]))
                ++Best.Index;
            if (Best.Index == StackUse.size())
                StackUse.emplace_back();
            ++End;
        }
        else
            (Kind == Bank::Gp ? GpMask : XmmMask) |= 1u << Best.Index;
        auto& Used = Best.Kind == Bank::Stack ? StackUse[Best.Index] : Registers[Best.Index];
        for (auto J = First; J < End; ++J)
        {
            const auto& R = Life[J];
            Used.emplace(R.First, R.Last);
            Blocks[R.Block].at(V).Place = Best;
        }
        if (End < Life.size())
            Queue.emplace(Life[End].First, V, End);
    }
    SpillWords = unsigned(StackUse.size());
}
} // namespace Feather::Jit::X64
