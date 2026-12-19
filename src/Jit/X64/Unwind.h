// 生成 Windows x64 动态函数的 UNWIND_INFO 与 RUNTIME_FUNCTION 元数据，
// 使 JIT 生成的栈帧能够被系统异常分发器与栈回溯（SEH unwind）正确识别。
#pragma once
#include <asmjit/x86.h>
#include <vector>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>

namespace Feather::Jit::X64
{
// Windows 使用基于镜像基址的相对偏移对动态函数进行栈展开，
// 因此 UNWIND_INFO 必须与函数机器码紧邻地嵌入同一块可执行内存中。
class UnwindInfo
{
    unsigned Begin = 0, Prolog = 0;
    // UNWIND_CODE 需按序言偏移从大到小倒序存放，因此新条目插入到头部
    std::vector<uint16_t> Codes;

    void Record(size_t At, unsigned Op, unsigned Info, unsigned Operand)
    {
        Prolog = unsigned(At) - Begin;
        if (Prolog > 255)
            throw std::length_error("x64 prologue too large");
        Codes.insert(Codes.begin(), {uint16_t(Prolog | (Op << 8) | (Info << 12)), uint16_t(Operand)});
        // 大栈分配（UWOP_ALLOC_LARGE, info=1）或远偏移寄存器保存需额外写入高 16 位槽
        if ((Op == 1 && Info == 1) || Op == 5 || Op == 9)
            Codes.insert(Codes.begin() + 2, uint16_t(Operand >> 16));
    }

public:
    // 记录函数代码起始偏移
    void Start(size_t At)
    {
        Begin = unsigned(At);
    }

    // 记录序言中的栈空间分配指令（UWOP_ALLOC_LARGE）
    void Alloc(size_t At, unsigned Size)
    {
        bool Far = Size / 8 > UINT16_MAX;
        Record(At, 1, Far, Far ? Size : Size / 8);
    }

    // 记录序言中的非易失 GP/XMM 寄存器保存操作（UWOP_SAVE_NONVOL / UWOP_SAVE_XMM128）
    void Save(size_t At, bool Xmm, unsigned Reg, unsigned Offset)
    {
        auto Scaled = Offset / (Xmm ? 16 : 8);
        bool Far = Scaled > UINT16_MAX;
        Record(At, (Xmm ? 8 : 4) + unsigned(Far), Reg, Far ? Offset : Scaled);
    }

    // 在函数末尾按 4 字节对齐写入 UNWIND_INFO 结构体，并返回对应的 RUNTIME_FUNCTION 描述项
    RUNTIME_FUNCTION Finish(asmjit::x86::Assembler& A)
    {
        unsigned End = unsigned(A.offset());
        A.align(asmjit::AlignMode::kData, 4);
        RUNTIME_FUNCTION Row{Begin, End, unsigned(A.offset())};
        uint8_t Header[]{1, uint8_t(Prolog), uint8_t(Codes.size()), 0};
        A.embed(Header, sizeof(Header));
        if (Codes.size() & 1)
            Codes.push_back(0);
        A.embed(Codes.data(), Codes.size() * 2);
        return Row;
    }
};
} // namespace Feather::Jit::X64
#endif
