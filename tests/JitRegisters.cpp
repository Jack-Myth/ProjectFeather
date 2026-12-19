#include "../src/Jit/X64/CallingConvention.h"
#include "../src/Jit/X64/LinearScan.h"
#include "../src/Jit/Backend.h"
#include <asmjit/core/jit_runtime.h>
#include <stdexcept>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#endif

using namespace Feather;
using namespace Feather::Jit;
using namespace Feather::Jit::X64;
using namespace asmjit;
using namespace asmjit::x86;

void CheckRegisterAllocation(const FunctionRuntime& F)
{
    // A cycle through stack storage and a fan-out must all see the old values.
    Location A{Bank::Gp, 1}, B{Bank::Gp, 2}, C{Bank::Stack, 0}, D{Bank::Gp, 3};
    std::map<Location, uint64_t> Values{{A, 11}, {B, 22}, {C, 33}};
    for (auto M : ResolveMoves({{A, B}, {B, C}, {C, A}, {D, C}}))
        Values[M.To] = Values.at(M.From);
    if (Values[A] != 22 || Values[B] != 33 || Values[C] != 11 || Values[D] != 33)
        throw std::runtime_error("parallel edge assignment lost a source");

    FunctionIR Graph{};
    auto& Block = Graph.Blocks.emplace_back();
    std::vector<ValueId> Inputs;
    for (unsigned J = 0; J < 48; ++J)
    {
        auto V = unsigned(Graph.Nodes.size());
        Graph.Nodes.push_back({IrOp::Parameter, J % 2 ? Repr::F64 : Repr::I64, 0, 0, {}});
        Block.Code.push_back(V);
        Inputs.push_back(V);
    }
    Graph.Nodes.push_back({IrOp::RuntimeOp, Repr::Void, 0, 1, {}});
    Graph.Nodes.back().Effects = MayCall;
    Block.Code.push_back(unsigned(Graph.Nodes.size() - 1));
    Graph.Nodes.push_back({IrOp::RuntimeOp, Repr::Void, 0, 2, Inputs});
    Block.Code.push_back(unsigned(Graph.Nodes.size() - 1));
    Allocation Plan(Graph);
    if (!Plan.SpillWords || !(Plan.GpMask & PreservedGp) || (Plan.XmmMask & PreservedXmm) != PreservedXmm)
        throw std::runtime_error("pressure failed to use spills and preserved registers");
    std::set<Location> Live;
    for (auto V : Inputs)
        if (!Live.insert(Plan.Blocks[0].at(V).Place).second)
            throw std::runtime_error("simultaneously live SSA values alias");

    JitRuntime Runtime;
    CodeHolder Code;
    Code.init(Runtime.environment());
    Assembler X(&Code);
    // Save the host caller's registers, install distinguishable canaries, then
    // call the actual compiled SSA function with normal ABI arguments.
    constexpr unsigned GpBase = 48, XmmBase = GpBase + 128, Bytes = XmmBase + 256 + 8;
    X.sub(rsp, Bytes);
    for (unsigned I = 0; I < 16; ++I)
    {
        if (PreservedGp & (1u << I))
        {
            X.mov(qword_ptr(rsp, GpBase + 8 * I), gp64(I));
            X.mov(gp64(I), 0x100 + I);
        }
        if (PreservedXmm & (1u << I))
        {
            X.movaps(ptr(rsp, XmmBase + 16 * I), xmm(I));
            X.mov(eax, 0x200 + I);
            X.movq(xmm(I), rax);
            X.punpcklqdq(xmm(I), xmm(I));
        }
    }
    X.mov(rax, reinterpret_cast<uintptr_t>(F.Sites.Native->Entry));
    X.call(rax);
    X.mov(r10d, eax);
    auto Fail = X.new_label(), Done = X.new_label();
    for (unsigned I = 0; I < 16; ++I)
    {
        if (PreservedGp & (1u << I))
        {
            X.cmp(gp64(I), 0x100 + I);
            X.jne(Fail);
        }
        if (PreservedXmm & (1u << I))
        {
            X.mov(eax, 0x200 + I);
            X.movq(xmm0, rax);
            X.punpcklqdq(xmm0, xmm0);
            X.pcmpeqb(xmm0, xmm(I));
            X.pmovmskb(eax, xmm0);
            X.cmp(eax, 0xffff);
            X.jne(Fail);
        }
    }
    X.jmp(Done);
    X.bind(Fail);
    X.mov(r10d, UINT32_MAX);
    X.bind(Done);
    for (unsigned I = 0; I < 16; ++I)
    {
        if (PreservedGp & (1u << I))
            X.mov(gp64(I), qword_ptr(rsp, GpBase + 8 * I));
        if (PreservedXmm & (1u << I))
            X.movaps(xmm(I), ptr(rsp, XmmBase + 16 * I));
    }
    X.mov(eax, r10d);
    X.add(rsp, Bytes);
    X.ret();
    NativeEntry Probe = nullptr;
    if (Runtime.add(&Probe, &Code) != Error::kOk)
        throw std::runtime_error("register probe allocation");
    std::vector<VmValue> Slots(F.RegisterCount, VmValue::FromNumber(0));
    FeatherNativeActivation Active{nullptr, 1};
    auto Exit = Probe(Slots.data(), &Active, 0);
    Runtime.release(Probe);
    if (Exit >= F.Body->Code.size() ||
        (F.Code[Exit].Code != Op::Div && !(F.Code[Exit].Code == Op::NumBin && F.Code[Exit].Flags == unsigned(Op::Div))))
        throw std::runtime_error("callee-saved register corruption or imprecise pressure exit");
#ifdef _WIN32
    DWORD64 Image = 0;
    auto Begin = reinterpret_cast<DWORD64>(F.Sites.Native->Entry);
    for (unsigned J = 0; J < F.Sites.Native->Bytes; ++J)
    {
        if (RtlLookupFunctionEntry(Begin + J, &Image, nullptr) && Image == Begin)
            return;
    }
    throw std::runtime_error("missing x64 unwind registration");
#endif
}
