#pragma once
#include "Ir.h"
namespace Feather::Codegen {
struct DominatorTree {
    std::vector<unsigned> Enter, Leave, Depth;
    bool Dominates(BlockId Def, BlockId Use) const { return Enter[Def] <= Enter[Use] && Leave[Use] <= Leave[Def]; }
};
DominatorTree Dominators(const FunctionIR&);
void RebuildLinks(FunctionIR&);
void PruneBlocks(FunctionIR&);
void PackIr(FunctionIR&, bool EliminateDead);
void ComputeRoots(FunctionIR&);
bool Ordered(const IrNode&);
unsigned RequiredEffects(const IrNode&, const Instruction&);
Address AddressOf(IrOp);
ValueId Identity(const FunctionIR&, ValueId);
bool Invalidates(const IrNode& Write, const IrNode& Read);
bool MemoryAvailable(const FunctionIR&, BlockId Def, unsigned After, BlockId Use, unsigned Before, const IrNode& Read);
const char* IrName(IrOp);
inline const FunctionPrototype& BodyOf(const FunctionIR& IR, unsigned F) {
    const auto& C = IR.Owner->Constants.at(F);
    if (!C.Function) throw std::invalid_argument("SSA source is not a function");
    return *C.Function;
}
} // namespace Feather::Codegen
