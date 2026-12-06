#include "../Callback.h"
#include "CallingConvention.h"
#include "Unwind.h"

namespace Feather::Jit {
namespace {
using namespace asmjit;
using namespace asmjit::x86;
using namespace X64;
using Foreign::Kind;

class Arena final : public CallbackArena, public std::enable_shared_from_this<Arena> {
    static constexpr JitAllocator::CreateParams Options{JitAllocatorOptions::kUseDualMapping};
    JitRuntime Runtime{&Options};
    struct CodeBlock {
        std::shared_ptr<Arena> Owner;
        void* Address = nullptr;
#ifdef _WIN32
        RUNTIME_FUNCTION Unwind{};
        bool Registered = false;
#endif
        ~CodeBlock() {
#ifdef _WIN32
            if (Registered) RtlDeleteFunctionTable(&Unwind);
#endif
            if (Address) Owner->Runtime.release(Address);
        }
    };
public:
    std::shared_ptr<void> Compile(std::span<const Foreign::Parameter> Params, Kind Result,
                                  void* Callback, Entry Invoke) override {
        if (Params.size() > 8) return {};
        for (auto& P : Params) if (P.ByRef) return {};
        CodeHolder Code;
        if (Code.init(Runtime.environment()) != Error::kOk) return {};
        Assembler A(&Code);
        auto Block = std::make_shared<CodeBlock>();
        Block->Owner = shared_from_this();
        const unsigned Frame = ((ShadowSpace + unsigned(Params.size()) * 8 + 15) & ~15u) + 8;
        A.sub(rsp, Frame);
#ifdef _WIN32
        UnwindInfo Unwind;
        Unwind.Alloc(A.offset(), Frame);
#endif
        // Stage incoming registers before using scratch XMM registers to box them.
        CArguments Layout;
        for (unsigned J = 0; J < Params.size(); ++J) {
            auto Arg = Layout.Next(Params[J]);
            auto Dest = qword_ptr(rsp, ShadowSpace + J * 8);
            switch (Arg.Location) {
            case CArgument::Bank::Gp: A.mov(Dest, Arguments[Arg.Index]); break;
            case CArgument::Bank::Xmm: A.movq(Dest, xmm(Arg.Index)); break;
            case CArgument::Bank::Stack:
                A.mov(rax, qword_ptr(rsp, Frame + 8 + ShadowSpace + Arg.Index * 8));
                A.mov(Dest, rax);
                break;
            }
        }
        for (unsigned J = 0; J < Params.size(); ++J) {
            auto Dest = qword_ptr(rsp, ShadowSpace + J * 8);
            // Box pointers and checked intptrs on the VM owner thread.
            if (Params[J].Base == Kind::Ptr || Params[J].Base == Kind::Word) continue;
            A.mov(rax, Dest);
            if (Foreign::Floating(Params[J].Base)) {
                A.movq(xmm0, rax);
                if (Params[J].Base == Kind::F32) A.cvtss2sd(xmm0, xmm0);
                A.movq(rax, xmm0);
                A.ucomisd(xmm0, xmm0);
                A.mov(r10, UINT64_C(0x7ff8000000000000));
                A.cmovp(rax, r10);
                A.mov(Dest, rax);
            } else {
                switch (Params[J].Base) {
                case Kind::I8: A.movsx(rax, al); break;
                case Kind::U8: A.movzx(eax, al); break;
                case Kind::I16: A.movsx(rax, ax); break;
                case Kind::U16: A.movzx(eax, ax); break;
                case Kind::I32: A.movsxd(rax, eax); break;
                case Kind::U32: A.mov(eax, eax); break;
                default: return {};
                }
                A.cvtsi2sd(xmm0, rax);
                A.movsd(Dest, xmm0);
            }
        }
        A.mov(Arguments[0], reinterpret_cast<uintptr_t>(Callback));
        A.lea(Arguments[1], ptr(rsp, ShadowSpace));
        A.mov(r11, reinterpret_cast<uintptr_t>(Invoke));
        A.call(r11);
        if (Foreign::Floating(Result)) A.movq(xmm0, rax);
        else if (Result == Kind::I8) A.movsx(eax, al);
        else if (Result == Kind::I16) A.movsx(eax, ax);
        A.add(rsp, Frame);
        A.ret();
#ifdef _WIN32
        Block->Unwind = Unwind.Finish(A);
#endif
        if (Runtime.add(&Block->Address, &Code) != Error::kOk) return {};
#ifdef _WIN32
        Block->Registered = RtlAddFunctionTable(&Block->Unwind, 1, DWORD64(Block->Address)) != FALSE;
        if (!Block->Registered) return {};
#endif
        return std::shared_ptr<void>(Block, Block->Address);
    }
};
}
std::shared_ptr<CallbackArena> CreateCallbackArena() { return std::make_shared<Arena>(); }
}
