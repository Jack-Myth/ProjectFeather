// 检测宿主 CPU 支持的 x86-64 psABI 指令集等级（v1-v4），供 AOT 编译与加载兼容性校验使用。
#pragma once
#include <array>
#include <cstdint>
#ifdef _MSC_VER
#include <intrin.h>
#elif defined(__x86_64__)
#include <cpuid.h>
#endif

namespace Feather::Aot
{
// 检测累积式 x86-64 psABI 微架构等级（同时校验操作系统通过 XCR0 启用的寄存器状态）。
inline uint32_t HostIsaLevel()
{
#if defined(_M_X64) || defined(__x86_64__)
    auto Cpuid = [](uint32_t Leaf)
    {
        std::array<uint32_t, 4> R;
#ifdef _MSC_VER
        int Regs[4];
        __cpuidex(Regs, static_cast<int>(Leaf), 0);
        for (unsigned I = 0; I < 4; ++I)
            R[I] = static_cast<uint32_t>(Regs[I]);
#else
        __cpuid_count(Leaf, 0, R[0], R[1], R[2], R[3]);
#endif
        return R;
    };
    auto Has = [](uint32_t Bits, uint32_t Mask)
    {
        return (Bits & Mask) == Mask;
    };
    const auto Max = Cpuid(0)[0];
    if (Max < 1 || Cpuid(0x80000000)[0] < 0x80000001)
        return 1;
    const auto C = Cpuid(1)[2], Ext = Cpuid(0x80000001)[2];
    // SSE3, SSSE3, CX16, SSE4.1/4.2, POPCNT and LAHF/SAHF.
    if (!Has(C, 1 | (1 << 9) | (1 << 13) | (1 << 19) | (1 << 20) | (1 << 23)) || !(Ext & 1))
        return 1;
    // FMA, MOVBE, XSAVE, OSXSAVE, AVX, F16C and LZCNT.
    if (Max < 7 || !Has(C, (1 << 12) | (1 << 22) | (1 << 26) | (1 << 27) | (1 << 28) | (1 << 29)) || !(Ext & (1 << 5)))
        return 2;
    const auto B = Cpuid(7)[1];
    if (!Has(B, (1 << 3) | (1 << 5) | (1 << 8)))
        return 2; // BMI1, AVX2, BMI2
#ifdef _MSC_VER
    const auto State = static_cast<uint32_t>(_xgetbv(0));
#else
    uint32_t State, High;
    __asm__("xgetbv" : "=a"(State), "=d"(High) : "c"(0));
#endif
    if (!Has(State, 0x6))
        return 2;
    // AVX512F/DQ/CD/BW/VL and opmask/ZMM state.
    return Has(B, (1u << 16) | (1u << 17) | (1u << 28) | (1u << 30) | (1u << 31)) && Has(State, 0xe6) ? 4 : 3;
#else
    return 0;
#endif
}
} // namespace Feather::Aot
