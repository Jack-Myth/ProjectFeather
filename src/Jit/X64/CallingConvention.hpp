#pragma once
#include <asmjit/x86.h>
namespace Feather::Jit::X64 {
// Region entries use only volatile registers and leave the stack untouched.
#ifdef _WIN32
inline constexpr auto Registers = asmjit::x86::rcx;
inline constexpr auto Result = asmjit::x86::rdx;
#else
inline constexpr auto Registers = asmjit::x86::rdi;
inline constexpr auto Result = asmjit::x86::rsi;
#endif
}
