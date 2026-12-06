#pragma once
#include <asmjit/x86.h>
#include <vector>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>

namespace Feather::Jit::X64 {
// Windows unwinds a dynamic function using image-relative offsets, including
// the address of its UNWIND_INFO in the same executable allocation.
class UnwindInfo {
    unsigned Begin = 0, Prolog = 0;
    std::vector<uint16_t> Codes;
    void Record(size_t At, unsigned Op, unsigned Info, unsigned Operand) {
        Prolog = unsigned(At) - Begin;
        if (Prolog > 255) throw std::length_error("x64 prologue too large");
        Codes.insert(Codes.begin(), {uint16_t(Prolog | (Op << 8) | (Info << 12)), uint16_t(Operand)});
        if ((Op == 1 && Info == 1) || Op == 5 || Op == 9) Codes.insert(Codes.begin() + 2, uint16_t(Operand >> 16));
    }

  public:
    void Start(size_t At) { Begin = unsigned(At); }
    void Alloc(size_t At, unsigned Size) {
        bool Far = Size / 8 > UINT16_MAX;
        Record(At, 1, Far, Far ? Size : Size / 8);
    }
    void Save(size_t At, bool Xmm, unsigned Reg, unsigned Offset) {
        auto Scaled = Offset / (Xmm ? 16 : 8);
        bool Far = Scaled > UINT16_MAX;
        Record(At, (Xmm ? 8 : 4) + unsigned(Far), Reg, Far ? Offset : Scaled);
    }
    RUNTIME_FUNCTION Finish(asmjit::x86::Assembler& A) {
        unsigned End = unsigned(A.offset());
        A.align(asmjit::AlignMode::kData, 4);
        RUNTIME_FUNCTION Row{Begin, End, unsigned(A.offset())};
        uint8_t Header[]{1, uint8_t(Prolog), uint8_t(Codes.size()), 0};
        A.embed(Header, sizeof(Header));
        if (Codes.size() & 1) Codes.push_back(0);
        A.embed(Codes.data(), Codes.size() * 2);
        return Row;
    }
};
} // namespace Feather::Jit::X64
#endif
