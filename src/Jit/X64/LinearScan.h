// 定义 x64 JIT 线性扫描（linear scan）寄存器分配器的位置抽象、活跃区间片段、
// 并行拷贝消解接口与平台 callee-saved 寄存器掩码。
#pragma once
#include "../../Codegen/Ir.h"
#include <map>
#include <set>

namespace Feather::Jit::X64
{
using namespace Codegen;

// 值的物理存放类别
enum class Bank
{
    Gp,
    Xmm,
    Stack,
    Temporary,
    Literal,
    Argument
};

// 值的具体存放位置（类别 + 寄存器/栈槽/常量索引）
struct Location
{
    Bank Kind;
    unsigned Index;
    auto operator<=>(const Location&) const = default;
};

struct Copy
{
    Location To, From;
};

// 将一组并发的块边拷贝（parallel moves）序列化为无覆盖冲突的顺序拷贝序列，必要时借助 Temporary 破环
FEATHER_CODEGEN_API std::vector<Copy> ResolveMoves(std::vector<Copy> Moves);

// 同一个 SSA 值在控制流边的两侧可以位于不同的物理位置；
// 每个基本块内的局部活跃区间（Segment）覆盖该块完整的传递性 live-in/live-out 集合。
struct Segment
{
    unsigned First, Last;
    Location Place;
};

// 整函数的线性扫描寄存器分配结果
struct Allocation
{
    FEATHER_CODEGEN_API explicit Allocation(const FunctionIR&, bool DirectEntry = false);
    // 按基本块索引的值位置映射表
    std::vector<std::map<ValueId, Segment>> Blocks;
    // 各基本块的入口活跃值集合
    std::vector<std::set<ValueId>> LiveIn;
    // 分配所需的栈溢出槽数量（按 8 字节字计数）
    unsigned SpillWords = 0;
    // 实际使用到的 GP / XMM 寄存器位掩码（用于生成序言/尾声保存恢复逻辑）
    uint32_t GpMask = 0, XmmMask = 0;
};

// 平台 ABI 规定的 callee-saved（非易失）寄存器位掩码
#ifdef _WIN32
inline constexpr uint32_t PreservedGp = 0xf0e8, PreservedXmm = 0xffc0;
#else
inline constexpr uint32_t PreservedGp = 0xf028, PreservedXmm = 0;
#endif
} // namespace Feather::Jit::X64
