// 基于 AsmJit 实现 x64 FFI 原生回调跳板（CallbackArena），
// 负责将 C ABI 传入参数装箱并优先走免装箱 DirectEntry 快速路径，条件不满足时回退到 VM 通用入口。
#include "../Callback.h"
#include "CallingConvention.h"
#include <Feather/Runtime.h>
#include "Unwind.h"
#include <algorithm>
#include <bit>
#include <limits>

namespace Feather::Jit
{
namespace
{
using namespace asmjit;
using namespace asmjit::x86;
using namespace X64;
using Foreign::Kind;

// 持有双映射（dual-mapping）可执行内存分配器的回调跳板编译池
class Arena final : public CallbackArena, public std::enable_shared_from_this<Arena>
{
    static constexpr JitAllocator::CreateParams Options{JitAllocatorOptions::kUseDualMapping};
    JitRuntime Runtime{&Options};

    // 单段跳板机器码的 RAII 持有者，析构时自动注销 Windows 展开表并释放可执行内存
    struct CodeBlock
    {
        std::shared_ptr<Arena> Owner;
        void* Address = nullptr;
#ifdef _WIN32
        RUNTIME_FUNCTION Unwind{};
        bool Registered = false;
#endif
        ~CodeBlock()
        {
#ifdef _WIN32
            if (Registered)
                RtlDeleteFunctionTable(&Unwind);
#endif
            if (Address)
                Owner->Runtime.release(Address);
        }
    };

public:
    std::shared_ptr<void> Compile(std::span<const Foreign::Parameter> Params, Kind Result, void* Callback,
                                  CallbackDirect& Direct, Entry Invoke) override
    {
        if (Params.size() > 8)
            return {};
        for (auto& P : Params)
            if (P.ByRef)
                return {};
        CodeHolder Code;
        if (Code.init(Runtime.environment()) != Error::kOk)
            return {};
        Assembler A(&Code);
        auto Block = std::make_shared<CodeBlock>();
        Block->Owner = shared_from_this();
        unsigned ArgsBase = ShadowSpace;
#ifdef _WIN32
        if (Direct.Entry)
            ArgsBase = std::max(ShadowSpace, 8 * (unsigned(Params.size()) + 2));
#endif
        const unsigned Frame = ((ArgsBase + unsigned(Params.size()) * 8 + 15) & ~15u) + 8;
        A.sub(rsp, Frame);
#ifdef _WIN32
        UnwindInfo Unwind;
        Unwind.Alloc(A.offset(), Frame);
#endif
        // 先将 C ABI 传入的寄存器与栈参数暂存到局部槽位，避免后续装箱时覆盖 XMM 暂存寄存器
        CArguments Layout;
        for (unsigned J = 0; J < Params.size(); ++J)
        {
            auto Arg = Layout.Next(Params[J]);
            auto Dest = qword_ptr(rsp, ArgsBase + J * 8);
            switch (Arg.Location)
            {
            case CArgument::Bank::Gp:
                A.mov(Dest, Arguments[Arg.Index]);
                break;
            case CArgument::Bank::Xmm:
                A.movq(Dest, xmm(Arg.Index));
                break;
            case CArgument::Bank::Stack:
                A.mov(rax, qword_ptr(rsp, Frame + 8 + ShadowSpace + Arg.Index * 8));
                A.mov(Dest, rax);
                break;
            }
        }
        // 将标量整数/浮点参数转换为 Feather 统一 NaN-boxed 浮点表示（指针与字长整数留待后续处理）
        for (unsigned J = 0; J < Params.size(); ++J)
        {
            auto Dest = qword_ptr(rsp, ArgsBase + J * 8);
            // 指针与带范围检查的 Word（intptr）需在 VM 所属线程上装箱
            if (Params[J].Base == Kind::Ptr || Params[J].Base == Kind::Word)
                continue;
            A.mov(rax, Dest);
            if (Foreign::Floating(Params[J].Base))
            {
                A.movq(xmm0, rax);
                if (Params[J].Base == Kind::F32)
                    A.cvtss2sd(xmm0, xmm0);
                A.movq(rax, xmm0);
                A.ucomisd(xmm0, xmm0);
                A.mov(r10, UINT64_C(0x7ff8000000000000));
                A.cmovp(rax, r10);
                A.mov(Dest, rax);
            }
            else
            {
                switch (Params[J].Base)
                {
                case Kind::I8:
                    A.movsx(rax, al);
                    break;
                case Kind::U8:
                    A.movzx(eax, al);
                    break;
                case Kind::I16:
                    A.movsx(rax, ax);
                    break;
                case Kind::U16:
                    A.movzx(eax, ax);
                    break;
                case Kind::I32:
                    A.movsxd(rax, eax);
                    break;
                case Kind::U32:
                    A.mov(eax, eax);
                    break;
                default:
                    return {};
                }
                A.cvtsi2sd(xmm0, rax);
                A.movsd(Dest, xmm0);
            }
        }
        auto Done = A.new_label();
#ifdef _WIN32
        // Windows x64 快速路径：在所属线程、未禁用 JIT、无待处理异常/GC 且预算充足时，直接调用 DirectEntry
        if (Direct.Entry)
        {
            auto Slow = A.new_label();
            // 通过 TEB（gs:[0x48]）校验当前线程是否为 VM owner thread
            auto Tid = dword_ptr_abs(0x48);
            Tid.set_segment(gs);
            A.cmp(Tid, Direct.OwnerThreadId);
            A.jne(Slow);
            if (Direct.Mode)
            {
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
            // 可重放的 JIT 直接入口无物理激活帧（RCX 置 0）；LLVM AOT 适配器则接收已加载在 RCX 中的模块上下文
            if (Direct.Mode)
                A.xor_(ecx, ecx);
            A.mov(rax, reinterpret_cast<uintptr_t>(Direct.Budget));
            A.mov(edx, dword_ptr(rax));
            A.test(edx, edx);
            A.jz(Slow);
            A.dec(edx);
            A.mov(r11, reinterpret_cast<uintptr_t>(Direct.Entry));
            A.mov(r11, qword_ptr(r11));
            A.test(r11, r11);
            A.jz(Slow);
            for (unsigned J = 0; J < Params.size(); ++J)
            {
                A.mov(rax, qword_ptr(rsp, ArgsBase + J * 8));
                if (Params[J].Base == Kind::Ptr)
                {
                    A.test(rax, rax);
                    A.jnz(Slow); // 非空指针需在所属线程上包装为 VM 对象
                    A.mov(rax, VmValue::NullTag);
                }
                else if (Params[J].Base == Kind::Word)
                {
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
                if (J + 2 < Arguments.size())
                    A.mov(Arguments[J + 2], rax);
                else
                    A.mov(qword_ptr(rsp, (J + 2) * 8), rax);
            }
            // 调用原生 DirectEntry；返回 -1 表示发生反优化或需要回退到通用慢路径
            A.call(r11);
            A.cmp(rax, -1);
            A.je(Slow);
            // 将 NaN-boxed 返回值解箱并按目标 C ABI 返回类型做范围/精度校验，不合法则回退慢路径
            if (Result == Kind::Ptr)
            {
                A.mov(r10, VmValue::NullTag);
                A.cmp(rax, r10);
                A.jne(Slow);
                A.xor_(eax, eax);
            }
            else if (Result != Kind::Void)
            {
                A.mov(r10, VmValue::NullTag);
                A.cmp(rax, r10);
                A.jae(Slow);
                A.movq(xmm0, rax);
                if (Result == Kind::F32)
                {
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
                }
                else if (Result != Kind::F64)
                {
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
        // 通用慢路径：交由 VM 提供的 Invoke 回调在完整运行时环境下执行
        A.mov(Arguments[0], reinterpret_cast<uintptr_t>(Callback));
        A.lea(Arguments[1], ptr(rsp, ArgsBase));
        A.mov(r11, reinterpret_cast<uintptr_t>(Invoke));
        A.call(r11);
        if (Foreign::Floating(Result))
            A.movq(xmm0, rax);
        else if (Result == Kind::I8)
            A.movsx(eax, al);
        else if (Result == Kind::I16)
            A.movsx(eax, ax);
        A.bind(Done);
        A.add(rsp, Frame);
        A.ret();
#ifdef _WIN32
        Block->Unwind = Unwind.Finish(A);
#endif
        if (Runtime.add(&Block->Address, &Code) != Error::kOk)
            return {};
#ifdef _WIN32
        Block->Registered = RtlAddFunctionTable(&Block->Unwind, 1, DWORD64(Block->Address)) != FALSE;
        if (!Block->Registered)
            return {};
#endif
        return std::shared_ptr<void>(Block, Block->Address);
    }
};
} // namespace

std::shared_ptr<CallbackArena> CreateCallbackArena()
{
    return std::make_shared<Arena>();
}
} // namespace Feather::Jit
