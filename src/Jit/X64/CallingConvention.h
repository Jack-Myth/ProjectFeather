#pragma once
#include <asmjit/x86.h>
#include <array>

namespace Feather::Jit::X64 {
#ifdef _WIN32
inline constexpr unsigned ShadowSpace = 32;
inline constexpr std::array Arguments{asmjit::x86::rcx, asmjit::x86::rdx, asmjit::x86::r8, asmjit::x86::r9};
#else
inline constexpr unsigned ShadowSpace = 0;
inline constexpr std::array Arguments{asmjit::x86::rdi, asmjit::x86::rsi, asmjit::x86::rdx,
                                      asmjit::x86::rcx, asmjit::x86::r8,  asmjit::x86::r9};
#endif
} // namespace Feather::Jit::X64
