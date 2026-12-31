// 声明 SSA IR 构建、优化、SROA 与验证之间共享的内部工具接口，
// 包括支配树（DominatorTree）、内存别名失效判定、CFG/节点压缩与 GC 根图计算。
#pragma once
#include "Ir.h"

namespace Feather::Codegen
{
// 基于 DFS 进入/离开时间戳表示的支配树，支持 O(1) 支配关系查询。
struct DominatorTree
{
    std::vector<unsigned> Enter, Leave, Depth;

    bool Dominates(BlockId Def, BlockId Use) const
    {
        return Enter[Def] <= Enter[Use] && Leave[Use] <= Leave[Def];
    }
};

// 计算 CFG 支配树（Cooper-Harvey-Kennedy 迭代算法）。
DominatorTree Dominators(const FunctionIR&);
// 重建所有基本块的前驱列表以及块内有序副作用链（Previous）。
void RebuildLinks(FunctionIR&);
// 裁剪从入口不可达的基本块并重映射块编号。
void PruneBlocks(FunctionIR&);
// 压缩节点与 FrameState 数组；EliminateDead 为 true 时同时执行死代码消除（DCE）。
void PackIr(FunctionIR&, bool EliminateDead);
// 反向活跃性分析并填充所有 MayGC 节点的精确 GC 根集合。
void ComputeRoots(FunctionIR&);
// 对不逃逸的局部对象与数组执行标量替换（SROA），返回消除的分配数量。
unsigned ReplaceLocalObjects(FunctionIR&, bool DeoptFree = false);
// 按映射表批量替换 IR 中的 SSA 值引用。
void ForwardValues(FunctionIR&, const std::vector<std::pair<ValueId, ValueId>>&);
// 判断 IR 节点的静态类型事实是否蕴含目标字节码 Fact。
bool Implies(const Module&, const IrNode&, Bytecode::Fact);
// 判断节点是否带有副作用或内存访问，需要纳入块内有序链。
bool Ordered(const IrNode&);
// 根据操作码与对应字节码指令计算节点必须携带的 Effect 位掩码。
unsigned RequiredEffects(const IrNode&, const Instruction&);
// 返回操作码对应的抽象内存区域（Address）。
Address AddressOf(IrOp);
// 剥离保持对象身份不变的守卫节点，追踪底层值定义。
ValueId Identity(const FunctionIR&, ValueId);
// 判断 Write 节点是否可能使 Read 节点的内存结果或守卫失效。
bool Invalidates(const FunctionIR&, const IrNode& Write, const IrNode& Read);
// 检查从 Def(After) 到 Use(Before) 的所有 CFG 路径上，Read 所依赖的内存状态是否均未被破坏。
bool MemoryAvailable(const FunctionIR&, BlockId Def, unsigned After, BlockId Use, unsigned Before, const IrNode& Read);
const char* IrName(IrOp);

// 判断静态事实是否为精确的 Array<dynamic> 契约（Array<T> 在类型系统中不变，因此其底层存储恒为 Boxed 且接受任意普通值）。
inline bool IsDynamicArray(const Module& Owner, Bytecode::Fact Receiver)
{
    if (Receiver.Tag != Bytecode::Kind::Contract && Receiver.Tag != Bytecode::Kind::NonNullContract)
        return false;
    const auto& T = Owner.Types.at(Receiver.Id);
    return T.Kind == TypeKind::Apply && Owner.Types.at(T.Children.at(1)).Kind == TypeKind::Dynamic;
}

// 根据接收者的静态数组契约推导紧凑存储布局；无法确定时退回 Runtime。
inline ArrayLayout ArrayStorageFor(const Module& Owner, Bytecode::Fact Receiver)
{
    if (Receiver.Tag != Bytecode::Kind::Contract && Receiver.Tag != Bytecode::Kind::NonNullContract)
        return ArrayLayout::Runtime;
    const auto& T = Owner.Types.at(Receiver.Id);
    if (T.Kind != TypeKind::Apply)
        return ArrayLayout::Runtime;
    const auto& E = Owner.Types.at(T.Children.at(1));
    if (E.Kind == TypeKind::TypeParam)
        return ArrayLayout::Runtime;
    return E.Kind == TypeKind::Primitive ? PrimitiveStorage(E.Name) : ArrayLayout::Boxed;
}
} // namespace Feather::Codegen
