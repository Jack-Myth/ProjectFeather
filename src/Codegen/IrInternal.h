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
unsigned ReplaceLocalObjects(FunctionIR&);
void ForwardValues(FunctionIR&, const std::vector<std::pair<ValueId, ValueId>>&);
bool Implies(const Module&, const IrNode&, Bytecode::Fact);
bool Ordered(const IrNode&);
unsigned RequiredEffects(const IrNode&, const Instruction&);
Address AddressOf(IrOp);
ValueId Identity(const FunctionIR&, ValueId);
bool Invalidates(const FunctionIR&, const IrNode& Write, const IrNode& Read);
bool MemoryAvailable(const FunctionIR&, BlockId Def, unsigned After, BlockId Use, unsigned Before, const IrNode& Read);
const char* IrName(IrOp);
inline ArrayLayout ArrayStorageFor(const Module& Owner, Bytecode::Fact Receiver) {
    if (Receiver.Tag != Bytecode::Kind::Contract) return ArrayLayout::Runtime;
    const auto& T = Owner.Types.at(Receiver.Id);
    if (T.Kind != TypeKind::Apply) return ArrayLayout::Runtime;
    const auto& E = Owner.Types.at(T.Children.at(1));
    if (E.Kind == TypeKind::TypeParam || E.Kind == TypeKind::Dynamic) return ArrayLayout::Runtime;
    return E.Kind == TypeKind::Primitive ? PrimitiveStorage(E.Name) : ArrayLayout::Boxed;
}
inline const FunctionPrototype& BodyOf(const FunctionIR& IR, unsigned F) {
    const auto& C = IR.Owner->Constants.at(F);
    if (!C.Function) throw std::invalid_argument("SSA source is not a function");
    return *C.Function;
}
} // namespace Feather::Codegen
