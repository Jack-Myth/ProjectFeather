#pragma once
#include <asmjit/x86.h>
namespace Feather::Jit::X64 {
// Region entries use volatile registers. A native call reserves the host
// ABI outgoing area and aligns the stack before the call.
#ifdef _WIN32
inline constexpr int ShadowSpace = 32;
inline constexpr auto Registers = asmjit::x86::rcx;
inline constexpr auto State = asmjit::x86::rdx;
inline constexpr auto ThirdArgument = asmjit::x86::r8;
inline constexpr auto FourthArgument = asmjit::x86::r9;
#else
inline constexpr int ShadowSpace = 0;
inline constexpr auto Registers = asmjit::x86::rdi;
inline constexpr auto State = asmjit::x86::rsi;
inline constexpr auto ThirdArgument = asmjit::x86::rdx;
inline constexpr auto FourthArgument = asmjit::x86::rcx;
#endif
}
