#pragma once
#include <Feather/Runtime.hpp>
namespace Feather::Codegen {
struct RegisterUsage {
    uint32_t First = UINT32_MAX;
    uint32_t Last = 0;
    void Include(uint32_t BeginPc, uint32_t EndPc);
};
struct InstructionInfo {
    uint32_t Target = UINT32_MAX;
    bool Leader = false;
    bool LoopHeader = false;
    bool BackEdge = false;
    bool Numeric = false;
    bool ConstantOperand = false;
    bool Safepoint = true;
};
// First/last operand uses, including implicit windows. Back-edges and handlers
// can extend liveness beyond these hints.
struct Analysis {
    explicit Analysis(const FunctionPrototype& Function);
    std::vector<InstructionInfo> Sites;
    std::vector<RegisterUsage> Registers;
};
}
