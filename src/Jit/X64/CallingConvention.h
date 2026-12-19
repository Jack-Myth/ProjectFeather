// 封装 x64 平台（Windows x64 与 System V AMD64）的 C ABI 调用约定参数布局，
// 用于 JIT 代码生成与 FFI 回调跳板的寄存器/栈参数分配。
#pragma once
#include <asmjit/x86.h>
#include <array>
#include "../../ForeignAbi.hpp"

namespace Feather::Jit::X64
{
#ifdef _WIN32
// Windows x64 ABI 要求调用方在栈上预留 32 字节 shadow space，前 4 个整数/指针参数依次放入 RCX/RDX/R8/R9
inline constexpr unsigned ShadowSpace = 32;
inline constexpr std::array Arguments{asmjit::x86::rcx, asmjit::x86::rdx, asmjit::x86::r8, asmjit::x86::r9};
#else
// System V AMD64 ABI 无 shadow space，前 6 个整数/指针参数依次放入 RDI/RSI/RDX/RCX/R8/R9
inline constexpr unsigned ShadowSpace = 0;
inline constexpr std::array Arguments{asmjit::x86::rdi, asmjit::x86::rsi, asmjit::x86::rdx,
                                      asmjit::x86::rcx, asmjit::x86::r8,  asmjit::x86::r9};
#endif

// 单个 C ABI 参数的落位描述（通用寄存器、XMM 寄存器或栈槽索引）
struct CArgument
{
    enum class Bank
    {
        Gp,
        Xmm,
        Stack
    } Location;
    unsigned Index;
};

// 按平台 C ABI 顺序依次分配参数位置的状态机
class CArguments
{
public:
    CArgument Next(const Foreign::Parameter& P)
    {
        return Next(!P.ByRef && Foreign::Floating(P.Base));
    }

    CArgument Next(bool Float)
    {
        using Bank = CArgument::Bank;
#ifdef _WIN32
        auto J = Count++;
        if (J < Arguments.size())
            return {Float ? Bank::Xmm : Bank::Gp, J};
#else
        if (Float && Xmm < 8)
            return {Bank::Xmm, Xmm++};
        if (!Float && Gp < Arguments.size())
            return {Bank::Gp, Gp++};
#endif
        return {Bank::Stack, Stack++};
    }

private:
#ifdef _WIN32
    unsigned Count = 0;
#else
    unsigned Gp = 0, Xmm = 0;
#endif
    unsigned Stack = 0;
};
} // namespace Feather::Jit::X64
