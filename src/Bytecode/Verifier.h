// 字节码静态验证器接口：定义抽象值事实（Fact）、控制流块状态、活跃寄存器位图与堆写副作用摘要。
#pragma once
#include <Feather/Runtime.h>

namespace Feather::Bytecode
{
inline constexpr unsigned MaxConcatParts = 32;
// 静态验证阶段追踪的寄存器抽象值种类。
enum class Kind
{
    Uninit,
    Null,
    Bool,
    Byte,
    Number,
    String,
    Class,
    NonNullClass,
    Contract,
    NonNullContract,
    Ref,
    Import,
    Dynamic
};

// 单个寄存器在某程序点上的静态类型与附加约束事实。
struct Fact
{
    Kind Tag = Kind::Uninit;
    // Number 临时寄存器可携带 1-based 常量索引供验证器常量折叠/推导使用（SSA 中字面量为独立节点）。
    unsigned Id = 0;
    unsigned Application = UINT32_MAX;

    Fact TypeOnly() const
    {
        return Tag == Kind::Number ? Fact{Kind::Number} : *this;
    }

    bool operator==(const Fact&) const = default;
};

// 可空类或符号契约没有单一原始值标签，仅基本值类型返回对应 ValueType。
inline std::optional<ValueType> PrimitiveValueType(Kind Tag)
{
    switch (Tag)
    {
    case Kind::Null:
        return ValueType::Null;
    case Kind::Bool:
        return ValueType::Bool;
    case Kind::Byte:
        return ValueType::Byte;
    case Kind::Number:
        return ValueType::Number;
    case Kind::String:
        return ValueType::String;
    default:
        return {};
    }
}

inline bool PlainValue(Kind Tag)
{
    return PrimitiveValueType(Tag).has_value() || Tag == Kind::Class || Tag == Kind::NonNullClass;
}

// 记录空值比较分支中哪一操作数在哪个出边（顺序执行或跳转）上可收窄为非空。
struct NullTest
{
    unsigned Operand, Edge;
};

inline std::optional<NullTest> TestNull(const Instruction& I, Kind Left, Kind Right)
{
    if (I.Code != Op::BranchEqual && I.Code != Op::BranchNotEqual)
        return {};
    unsigned Taken = (I.Code == Op::BranchNotEqual) != bool(I.Flags & Instruction::Invert);
    if (Left == Kind::Null)
        return NullTest{1, Taken};
    if (Right == Kind::Null)
        return NullTest{0, Taken};
    return {};
}

// 判断 Actual 描述的所有可能运行时值是否都满足 Expected 约束。
bool Implies(const Module&, Fact Actual, Fact Expected);
Fact Contract(const Module&, TypeId);
// 采用游程编码保存寄存器事实映射（键表示连续相同 Fact 的起始寄存器，隐式初值为 Uninit）。
using RegisterState = std::map<unsigned, Fact>;

// 验证器切分出的基本块及其控制流、异常处理与入口类型状态。
struct VerifiedBlock
{
    unsigned Begin, End;
    std::vector<unsigned> Successors;
    std::optional<unsigned> Handler;
    std::vector<unsigned> ThrowSites;   // 指向此异常处理器块的提交前抛出边。
    std::optional<RegisterState> Entry; // 不可达块为空。
};

struct CallWindow
{
    unsigned Pc, Base, End;
};

// 汇总本地脚本调用成功返回后对调用方可见的堆写副作用；槽位 >= 63 共享高位掩码（保守近似）。
struct HeapWrites
{
    uint64_t Fields = 0;
    bool Elements = false, Length = false, Unknown = false;
    // 仅当所有可见写入都直接作用于同一参数时设置该参数下标。
    std::optional<unsigned> Parameter;

    static uint64_t Field(unsigned Slot)
    {
        return uint64_t{1} << (Slot < 63 ? Slot : 63);
    }

    bool operator==(const HeapWrites&) const = default;

    bool Merge(HeapWrites Other)
    {
        if (Other == HeapWrites{})
            return false;
        auto Old = *this;
        if (Old == HeapWrites{})
            Parameter = Other.Parameter;
        else if (Parameter != Other.Parameter)
            Parameter.reset();
        Fields |= Other.Fields;
        Elements |= Other.Elements;
        Length |= Other.Length;
        Unknown |= Other.Unknown;
        return *this != Old;
    }
};

// 内置指令调用对已有存储的副作用摘要（即使 Writes 为空，返回值也可能是新分配对象）。
struct BuiltinEffects
{
    HeapWrites Writes;
    bool MayThrow, MayGC;
};

BuiltinEffects DescribeBuiltin(const Instruction&);

// 模块级共享的类型验证缓存（闭合类型标记、内置声明及一元泛型应用表）。
struct FEATHER_CODEGEN_API VerificationTypes
{
    std::vector<bool> Closed;
    std::optional<TypeId> ObjectType;
    std::map<Op, TypeId> BuiltinDeclarations;
    std::map<std::pair<TypeId, TypeId>, TypeId> UnaryApplications;
    explicit VerificationTypes(const Module&);
};

// 单个函数经静态验证后的完整分析结果，供解释器、GC、SSA 构建及 JIT/AOT 复用。
struct VerifiedFunction
{
    std::shared_ptr<const VerificationTypes> Types;
    HeapWrites Writes;

    enum EntryKind : uint8_t
    {
        None,
        FrameEntry,
        HandlerEntry,
        LoopEntry
    };

    std::vector<VerifiedBlock> Blocks;
    std::vector<EntryKind> NativeEntries; // 按字节码 PC 索引的原生代码入口类型。
    std::vector<CallWindow> Calls;
    std::map<unsigned, Kind> AddressTaken;
    // 各程序点的活跃输入寄存器位图，供 GC 扫描、SSA 块参数与去优化恢复共享。
    unsigned Words = 0;
    std::vector<uint64_t> LiveRegisters;

    bool Live(unsigned Pc, unsigned R) const
    {
        return LiveRegisters.empty() || ((LiveRegisters[size_t(Pc) * Words + R / 64] >> (R % 64)) & 1);
    }

    // 清理可能先读后写的临时寄存器（含期望调用窗口消费后归零的手写字节码）。
    unsigned EntryClearEnd = 0;
    bool ClearAfterCall = false;
    bool HasTypedInstructions = false;
    bool StableEnvironment = true, UsesOpenTypes = false, WritesParameters = false;
};

FEATHER_CODEGEN_API VerifiedFunction VerifyFunction(const Module& Owner, const FunctionPrototype& Body,
                                                    std::shared_ptr<const VerificationTypes> Types = {}, bool Prepare = true);
FEATHER_CODEGEN_API void SummarizeWrites(const Module& Owner, std::span<const std::shared_ptr<VerifiedFunction>> Functions);
// 在冻结模块镜像上重放指定可达基本块，重建某 PC 执行前的寄存器类型状态。
FEATHER_CODEGEN_API RegisterState StateAt(const Module& Owner, const FunctionPrototype& Body, unsigned Pc);
Fact RegisterAt(const Module& Owner, const FunctionPrototype& Body, unsigned Pc, unsigned Reg);
// 重放已收敛的基本块，返回块内每条指令及出边上的寄存器快照。
using RegisterSnapshot = std::vector<std::pair<unsigned, Fact>>;
std::vector<RegisterSnapshot> BlockStates(const Module&, const FunctionPrototype&, const VerifiedBlock&);
FEATHER_CODEGEN_API void RemoveInstructions(FunctionPrototype& Body, const std::vector<bool>& Removed);
FEATHER_CODEGEN_API void Specialize(Module& Owner);

// 模块级已绑定的类布局、字段/方法槽位表及字段存储位置映射。
struct BoundLayouts
{
    std::vector<BoundClassLayout> Classes;
    std::vector<unsigned> FieldSlots, MethodSlots;
    std::vector<FieldLocation> FieldLocations;
};

FEATHER_API BoundLayouts BindLayouts(const Module& Owner);
} // namespace Feather::Bytecode
