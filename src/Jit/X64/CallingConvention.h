#pragma once
#include <asmjit/x86.h>
#include <array>
#include "../../ForeignAbi.hpp"

namespace Feather::Jit::X64 {
#ifdef _WIN32
inline constexpr unsigned ShadowSpace = 32;
inline constexpr std::array Arguments{asmjit::x86::rcx, asmjit::x86::rdx, asmjit::x86::r8, asmjit::x86::r9};
#else
inline constexpr unsigned ShadowSpace = 0;
inline constexpr std::array Arguments{asmjit::x86::rdi, asmjit::x86::rsi, asmjit::x86::rdx,
                                      asmjit::x86::rcx, asmjit::x86::r8,  asmjit::x86::r9};
#endif

struct CArgument {
    enum class Bank { Gp, Xmm, Stack } Location;
    unsigned Index;
};
class CArguments {
public:
    CArgument Next(const Foreign::Parameter& P) {
        return Next(!P.ByRef && Foreign::Floating(P.Base));
    }
    CArgument Next(bool Float) {
        using Bank = CArgument::Bank;
#ifdef _WIN32
        auto J = Count++;
        if (J < Arguments.size()) return {Float ? Bank::Xmm : Bank::Gp, J};
#else
        if (Float && Xmm < 8) return {Bank::Xmm, Xmm++};
        if (!Float && Gp < Arguments.size()) return {Bank::Gp, Gp++};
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
