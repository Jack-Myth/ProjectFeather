#include "../Callback.h"
#include "CallingConvention.h"
#include <Feather/Runtime.h>
#include "Unwind.h"
#include <algorithm>
#include <bit>
#include <limits>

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
                                  void* Callback, CallbackDirect& Direct, Entry Invoke) override {
        if (Params.size() > 8) return {};
        for (auto& P : Params) if (P.ByRef) return {};
        CodeHolder Code;
        if (Code.init(Runtime.environment()) != Error::kOk) return {};
        Assembler A(&Code);
        auto Block = std::make_shared<CodeBlock>();
        Block->Owner = shared_from_this();
        unsigned ArgsBase = ShadowSpace;
#ifdef _WIN32
        if (Direct.Entry) ArgsBase = std::max(ShadowSpace, 8 * (unsigned(Params.size()) + 2));
#endif
        const unsigned Frame = ((ArgsBase + unsigned(Params.size()) * 8 + 15) & ~15u) + 8;
        A.sub(rsp, Frame);
#ifdef _WIN32
        UnwindInfo Unwind;
        Unwind.Alloc(A.offset(), Frame);
#endif
        // Stage incoming registers before using scratch XMM registers to box them.
        CArguments Layout;
        for (unsigned J = 0; J < Params.size(); ++J) {
            auto Arg = Layout.Next(Params[J]);
            auto Dest = qword_ptr(rsp, ArgsBase + J * 8);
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
            auto Dest = qword_ptr(rsp, ArgsBase + J * 8);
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
        auto Done = A.new_label();
#ifdef _WIN32
        if (Direct.Entry) {
            auto Slow = A.new_label();
            auto Tid = dword_ptr_abs(0x48);
            Tid.set_segment(gs);
            A.cmp(Tid, Direct.OwnerThreadId);
            A.jne(Slow);
            if (Direct.Mode) {
                A.mov(r10, reinterpret_cast<uintptr_t>(Direct.Mode));
                A.cmp(dword_ptr(r10), unsigned(JitMode::Off));
                A.je(Slow);
            }
            A.mov(r10, reinterpret_cast<uintptr_t>(&Direct));
            A.cmp(byte_ptr(r10, offsetof(CallbackDirect, PendingError)), 0);
            A.jne(Slow);
            A.mov(rcx, reinterpret_cast<uintptr_t>(Direct.Context));
            A.mov(rax, qword_ptr(rcx, offsetof(FeatherDirectContext, CollectFlag)));
            A.cmp(byte_ptr(rax), 0);
            A.jne(Slow);
            // A replayable JIT worker has no physical activation. LLVM
            // adapters take the full module context already loaded in rcx.
            if (Direct.Mode) A.xor_(ecx, ecx);
            A.mov(rax, reinterpret_cast<uintptr_t>(Direct.Budget));
            A.mov(edx, dword_ptr(rax));
            A.test(edx, edx);
            A.jz(Slow);
            A.dec(edx);
            A.mov(r11, reinterpret_cast<uintptr_t>(Direct.Entry));
            A.mov(r11, qword_ptr(r11));
            A.test(r11, r11);
            A.jz(Slow);
            for (unsigned J = 0; J < Params.size(); ++J) {
                A.mov(rax, qword_ptr(rsp, ArgsBase + J * 8));
                if (Params[J].Base == Kind::Ptr) {
                    A.test(rax, rax);
                    A.jnz(Slow); // Non-null pointers need an owner-thread VM object.
                    A.mov(rax, VmValue::NullTag);
                } else if (Params[J].Base == Kind::Word) {
                    auto [Low, High] = Foreign::IntegerBounds(Kind::Word);
                    A.mov(r10, uint64_t(Low));
                    A.cmp(rax, r10);
                    A.jl(Slow);
                    A.mov(r10, uint64_t(High));
                    A.cmp(rax, r10);
                    A.jg(Slow);
                    A.cvtsi2sd(xmm0, rax);
                    A.movq(rax, xmm0);
                }
                if (J + 2 < Arguments.size()) A.mov(Arguments[J + 2], rax);
                else A.mov(qword_ptr(rsp, (J + 2) * 8), rax);
            }
            A.call(r11);
            A.cmp(rax, -1);
            A.je(Slow);
            if (Result == Kind::Ptr) {
                A.mov(r10, VmValue::NullTag);
                A.cmp(rax, r10);
                A.jne(Slow);
                A.xor_(eax, eax);
            } else if (Result != Kind::Void) {
                A.mov(r10, VmValue::NullTag);
                A.cmp(rax, r10);
                A.jae(Slow);
                A.movq(xmm0, rax);
                if (Result == Kind::F32) {
                    auto Fits = A.new_label();
                    A.btr(rax, 63);
                    A.mov(r10, std::bit_cast<uint64_t>(double(std::numeric_limits<float>::max())));
                    A.cmp(rax, r10);
                    A.jbe(Fits);
                    A.mov(r10, UINT64_C(0x7ff0000000000000));
                    A.cmp(rax, r10);
                    A.jb(Slow);
                    A.bind(Fits);
                    A.cvtsd2ss(xmm0, xmm0);
                } else if (Result != Kind::F64) {
                    auto [Low, High] = Foreign::IntegerBounds(Result);
                    A.cvttsd2si(rax, xmm0);
                    A.cvtsi2sd(xmm1, rax);
                    A.ucomisd(xmm0, xmm1);
                    A.jp(Slow);
                    A.jne(Slow);
                    A.mov(r10, uint64_t(Low));
                    A.cmp(rax, r10);
                    A.jl(Slow);
                    A.mov(r10, uint64_t(High));
                    A.cmp(rax, r10);
                    A.jg(Slow);
                }
            }
            A.jmp(Done);
            A.bind(Slow);
        }
#endif
        A.mov(Arguments[0], reinterpret_cast<uintptr_t>(Callback));
        A.lea(Arguments[1], ptr(rsp, ArgsBase));
        A.mov(r11, reinterpret_cast<uintptr_t>(Invoke));
        A.call(r11);
        if (Foreign::Floating(Result)) A.movq(xmm0, rax);
        else if (Result == Kind::I8) A.movsx(eax, al);
        else if (Result == Kind::I16) A.movsx(eax, ax);
        A.bind(Done);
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
