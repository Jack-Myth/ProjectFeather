// 定义 ProjectFeather 的 SSA 中间表示（FunctionIR、IrBlock、IrNode、FrameState、IrOp 等核心数据结构），
// 以及 IR 构建、优化、验证、格式化与调用约定查询的公共接口。
#pragma once
#include "../Bytecode/Verifier.h"
#include <ranges>

namespace Feather::Codegen
{
using BlockId = uint32_t;
using ValueId = uint32_t;
using StateId = uint32_t;
inline constexpr uint32_t NoId = UINT32_MAX;

// SSA 值在本地代码中的底层表示形式。
enum class Repr
{
    Void,
    F64,
    I64,
    Bool,
    Ptr,
    Boxed
};
// F64 运算严格遵循 Feather 的 binary64 语义，包括有序比较、有符号零与无陷阱除法；
// 取模/位运算遵循 IntegerOrModulo 语义，禁止使用任何 fast-math 代数恒等变换。
// Box 与 F64 帧物化会规范化 NaN；受检数组索引转换接受 -0 为 0，并在非精确整数输入时去优化。
using ArrayLayout = StorageKind;

inline Repr StorageRepr(StorageKind Kind)
{
    if (Kind == StorageKind::Float64)
        return Repr::F64;
    if (Kind == StorageKind::Byte8)
        return Repr::I64;
    if (Kind == StorageKind::Bool8)
        return Repr::Bool;
    return Repr::Boxed;
}
// SSA IR 节点操作码集合，涵盖标量运算、装箱/拆箱、类型与边界守卫、对象/数组/字典访存、调用及内联控制。
enum class IrOp
{
    Parameter,
    Phi,
    Constant,
    Null,
    Absent,
    CatchSlot,
    HomeLoad,
    HomeStore,
    Projection,
    CheckValue,
    F64Bin,
    F64Cmp,
    F64Neg,
    I64Bin,
    I64Cmp,
    ByteToF64,
    ToIntegerBits,
    F64ToI64Checked,
    I64ToF64,
    Box,
    Unbox,
    GuardNonNull,
    GuardNumber,
    GuardShape,
    GuardBounds,
    GuardType,
    GuardCallable,
    LoadSlot,
    StoreSlot,
    LoadDynField,
    StoreDynField,
    LoadArrayData,
    LoadArrayLen,
    LoadArrayElem,
    StoreArrayElem,
    WriteBarrier,
    CallDirect,
    CallVirtual,
    CallDynamic,
    GuardAppendCapacity,
    ArrayAppend,
    NewArray,
    NewInstance,
    GuardAllocation, // 当 GC 待触发或内联深度不足时，在原始分配点回放字节码。
    SafepointPoll,
    LoadGlobal,
    RuntimeOp,
    InlineEnter,
    CheckReturn,
    InlineLeave,
    InlineArgument,
    CheckStore,
    EntryAt,
    EntrySlot,
    F64MinAssign,
    CounterStart,
    TryConcat,
    ConcatStrings,
    StringSubstring,
    StringQuery,
    LookupStringSlot,
    LoadDictionaryValue,
    StoreDictionaryValue,
    GuardBuffer,
    GuardString,
    BufferLength,
    StringLength,
    LoadStringByte,
    LoadBufferByte,
    StoreBufferByte,
    IsType,
    CallForeign,
    ResolveForeign,
    LoadImport,
    LoadExport,
    ResolveScalar,
    CallScalar,
    GuardBool,
    GuardClosure,
    LoadCapture,
    StringDefault
};

// IR 节点的副作用位掩码，用于内存依赖分析、指令重排约束与安全点/异常处理校验。
enum Effect : unsigned
{
    MayThrow = 1,
    MayGC = 2,
    MayCall = 4,
    MayResize = 8,
    MayWrite = 16,
    MayDeopt = 32
};
// 抽象内存分区，用于区分互不别名的存储空间以支持加载消除与循环不变量外提（LICM）。
enum class Address
{
    None,
    ClassSlot,
    DynField,
    ArrayElem,
    ArrayMeta,
    Global,
    FrameHome,
    Dictionary,
    BufferBytes
};
// FrameState 所处的字节码执行阶段（指令前、提交后、异常展开）。
enum class Phase
{
    BeforeOp,
    AfterCommit,
    Unwind
};
// 基本块终结符类型。
enum class Exit
{
    Jump,
    CondBranch,
    Return,
    Throw,
    Deopt
};

// Absent 槽表示未初始化临时变量；Phi 仅允许在单条边上选择 Absent，发布到装箱 VM 窗口时
// 会物化为 null（不产生 GC 根）。外部恢复入口仅导入经验证的活跃槽；Home 槽始终指向物化的取地址局部变量。
struct FrameSlot
{
    unsigned Register;
    ValueId Value;
    bool Home = false;
    ValueId Present = NoId; // 仅用于恢复合并点：为 false 时物化为 null。
};

// 去优化、安全点或异常展开时用于重建解释器物理栈帧的逻辑状态快照（支持内联链 Caller）。
struct FrameState
{
    unsigned Function, Pc;
    Phase Stage;
    StateId Caller = NoId;
    std::vector<FrameSlot> Slots;
    std::vector<unsigned> Byrefs;
    // 最外层物理帧持有不可变的原始实参快照；内联帧则包含隐式接收者（若有）。
    std::vector<ValueId> Arguments;
    unsigned ReturnDest = NoId;
    bool Discard = false;
    // Unwind 阶段将未抛出包装的异常值写入 CatchRegister 并跳转至 CatchPc，省略的临时槽会在发布时清零。
    unsigned CatchPc = NoId, CatchRegister = NoId;
};

// SSA IR 中的单个操作节点（既包含块参数 Phi，也包含块内指令）。
struct IrNode
{
    IrOp Op;
    Repr Type;
    unsigned Function, Pc;
    // RuntimeOp 仅执行一次原始 Function/Pc 辅助逻辑；Projection 用于读取同一执行的附加输出槽（如 ResolveMethod）。
    std::vector<ValueId> Inputs;
    uint64_t Key = 0; // 常量位/索引、运算符、字段引用、守卫标识或槽位号。
    Bytecode::Fact Fact{Bytecode::Kind::Dynamic};
    unsigned Effects = 0;
    Address Memory = Address::None;
    StateId State = NoId, Committed = NoId;
    ValueId Previous = NoId; // 块内前一个有序副作用节点，若为首个则为 NoId。
    bool CanonicalNaN = false;
    bool Guarded = false;     // 标记字段快速路径或已解析的单态调用。
    unsigned Target = NoId;   // 绑定调用对应的模块本地函数常量索引。
    bool Speculative = false; // 守卫失败时回退到尚未执行的循环头或外提点。
    uint64_t Binding = 0;     // 守卫快速路径绑定的不可变 Profile 站点标识。
    ArrayLayout Elements = ArrayLayout::Runtime;
    // GC 安全点处所有活跃的装箱对象引用（含仅存于 SSA 的活跃值）；Frame Home 与实参由 State 负责根化。
    std::vector<ValueId> Roots;
    // 在 SSA 压缩后设置；同一闭包字面量的别名共享创建站点的捕获快照。
    ValueId VirtualClosure = NoId;

    bool IsLeafArrayCall() const
    {
        return Op == IrOp::RuntimeOp && Key == static_cast<unsigned>(Feather::Op::CallArrayMethod) &&
               !(Effects & MayGC);
    }
};

// 这些辅助指令按序接收装箱输入并返回单个结果，无需发布物理解释器栈帧（走 WorkerOp 路径）。
inline bool UsesWorkerOp(Op Code)
{
    switch (Code)
    {
    case Op::MakeClosure:
    case Op::BindFactory:
    case Op::NewObject:
    case Op::LocalRef:
    case Op::ReadRef:
    case Op::WriteRef:
    case Op::CallArrayMethod:
    case Op::CallStringMethod:
    case Op::CallBufferMethod:
    case Op::PublishDef:
    case Op::SetGlobal:
    case Op::BindImport:
    case Op::ClassValue:
    case Op::EnumValue:
    case Op::MethodRef:
    case Op::ToByte:
    case Op::MakeError:
    case Op::MakeCallback:
    case Op::GetIndex:
    case Op::GetIndexOffset:
    case Op::SetIndex:
    case Op::IsBuiltinBuffer:
    case Op::Add:
    case Op::Sub:
    case Op::Mul:
    case Op::Div:
    case Op::Mod:
    case Op::BitAnd:
    case Op::BitOr:
    case Op::BitXor:
    case Op::ShiftLeft:
    case Op::ShiftRight:
    case Op::AddConst:
    case Op::SubConst:
    case Op::MulConst:
    case Op::Negate:
    case Op::Less:
    case Op::LessEqual:
        return true;
    default:
        return false;
    }
}

// CFG 普通控制流边，携带传入目标块参数（Phi）的实参列表与可选的提交后状态。
struct Edge
{
    BlockId To;
    std::vector<ValueId> Args;
    StateId State = NoId; // 已提交的字节码边状态；合成的 SSA 边可省略。
};

// 异常跳转边，将块内可能抛出的节点（或终结符）映射到对应的异常着陆块与 Unwind 状态。
struct ExceptionEdge
{
    ValueId Site; // NoId 表示抛出点为基本块终结符。
    BlockId Landing;
    StateId State;
};

// 基本块终结符，描述块尾的控制流转移方式及出边。
struct Terminator
{
    Exit Kind = Exit::Deopt;
    ValueId Input = NoId;
    StateId State = NoId;
    std::vector<Edge> Edges; // CondBranch 约定：Edges[0] 为 false 分支，Edges[1] 为 true 分支。
};

// SSA CFG 基本块，采用块参数（Params）风格表示 Phi 节点。
struct IrBlock
{
    std::vector<BlockId> Pred;
    std::vector<ValueId> Params, Code;
    Terminator End;
    std::vector<ExceptionEdge> Exceptions;
    unsigned CatchFunction = NoId, CatchPc = NoId;
};

// 单个函数的完整 SSA IR；Owner 为冻结的 VM 模块快照，生命周期必须覆盖后端降级与所有依赖 Profile 的守卫。
struct FunctionIR
{
    std::shared_ptr<const Module> Owner;
    unsigned Function;
    std::vector<IrBlock> Blocks;
    std::vector<IrNode> Nodes;
    std::vector<FrameState> States;
    bool DeoptFree = false;
};

inline const FunctionPrototype& BodyOf(const FunctionIR& IR, unsigned F)
{
    const auto& C = IR.Owner->Constants.at(F);
    if (!C.Function)
        throw std::invalid_argument("SSA source is not a function");
    return *C.Function;
}

// 节点与恢复状态各自保留所属函数的字节码位置，内联后可能与外层 IR.Function 不同。
inline const Instruction& InstructionOf(const FunctionIR& IR, const auto& Site)
{
    return BodyOf(IR, Site.Function).Code.at(Site.Pc);
}

// 站点标识归属消费方的不可变 IC 快照：GuardShape 校验对象形状、槽绑定与读写契约；
// GuardCallable 校验实际目标函数、绑定约定与接收者（含方法覆写）。
struct IrSite
{
    enum class Kind
    {
        Field,
        Callable,
        Number,
        Array
    } Tag;
    uint64_t Identity;
    unsigned Target = NoId;
};

// InlineEnter 校验真实帧深度预算与被调入口契约。未命中时物化 BeforeOp 并回退执行一次原始 VM 指令。
using IrProfile = std::map<std::pair<unsigned, unsigned>, IrSite>;
// 基于静态字节码绑定生成可移植站点预测（所有命中仍需运行时守卫保障）。
FEATHER_CODEGEN_API std::vector<unsigned> PredictMethodTargets(const Module& Owner, uint16_t OwnerClass, std::string_view Name,
                                                       size_t Limit = 4);
FEATHER_CODEGEN_API IrProfile PredictIrSites(const Module& Owner);
FEATHER_CODEGEN_API FunctionIR BuildIr(std::shared_ptr<const Module> Owner, unsigned Function,
                               const Bytecode::VerifiedFunction& Verified, const IrProfile& Profile = {},
                               bool ResumeBlocks = false, bool DeoptFree = false);
// 两个后端共用经验证的调用窗口与不可变目标原型。
inline constexpr unsigned OrdinaryInlineDepth = 3;
// 嵌套遍历及其字面量回调额外允许两层逻辑内联深度。
inline constexpr unsigned MaxInlineDepth = OrdinaryInlineDepth + 2;
FEATHER_CODEGEN_API bool ProvenReturn(const FunctionIR&, unsigned Function, ValueId);
FEATHER_CODEGEN_API bool ReplayableCallback(const FunctionIR&);
FEATHER_CODEGEN_API bool MayCollectOnDirectPath(const FunctionIR&);
FEATHER_CODEGEN_API ValueId LiteralDefinition(const FunctionIR&, ValueId);
FEATHER_CODEGEN_API ValueId InlineClosure(const FunctionIR&, StateId);
FEATHER_CODEGEN_API std::vector<const FrameState*> FrameChain(const FunctionIR&, StateId);
FEATHER_CODEGEN_API bool HasInlineTailCaller(const FunctionIR&, StateId);
FEATHER_CODEGEN_API unsigned CallDepth(const FunctionIR&, StateId);
FEATHER_CODEGEN_API bool HasDirectEntry(const Module&, unsigned Function);
FEATHER_CODEGEN_API std::span<const ValueId> CallArguments(const FunctionIR&, const IrNode&);
FEATHER_CODEGEN_API bool CanReuseTailFrame(const FunctionIR&, const IrNode&);
FEATHER_CODEGEN_API bool CallArgumentProven(const FunctionIR&, const IrNode&, unsigned Index);

inline bool NeedsArgumentChecks(const FunctionIR& F, const IrNode& N)
{
    return !(InstructionOf(F, N).Flags & Instruction::ArgumentsProven) && BodyOf(F, N.Target).NeedsParameterCheck();
}

// 仅当调用目标已解析且参数个数精确匹配时才拥有完整参数窗口。
inline auto ArgumentChecks(const FunctionIR& F, const IrNode& N)
{
    unsigned Count = NeedsArgumentChecks(F, N) ? BodyOf(F, N.Target).ParameterCount : 0;
    return std::views::iota(0u, Count) |
           std::views::filter([&F, &N](unsigned J) { return !CallArgumentProven(F, N, J); });
}

// 位于 16 位类型 ID 范围之外的哨兵值，表示在所有合法导入绑定或覆写下契约均稳定的已验证参数窗口。
inline constexpr unsigned BoundArguments = NoId - 1;

inline bool IsBoundImport(const FunctionIR& F, const IrNode& N)
{
    return N.Op == IrOp::CallDynamic && !N.Inputs.empty() &&
           F.Nodes[N.Inputs.front()].Fact.Tag == Bytecode::Kind::Import && InstructionOf(F, N).Code == Op::Call;
}

FEATHER_CODEGEN_API unsigned ProvenCallSignature(const FunctionIR&, const IrNode&);
FEATHER_CODEGEN_API bool CanCallDirect(const FunctionIR&, const IrNode&);

// 记录单次 OptimizeIr 管线执行的各项优化计数统计。
struct IrOptimizationStats
{
    unsigned CallsInlined = 0, LoadsHoisted = 0, GuardsHoisted = 0, IntegerCounters = 0;
    unsigned ObjectsReplaced = 0;
};

// 控制函数内联与回调内联的节点规模、增长预算与调用权重。
struct InlineOptions
{
    size_t MaxNodes = 600;
    size_t MaxCallbackNodes = 600;
    size_t MaxExactMethodNodes = 128;
    size_t MaxGrowth = 3000;
    size_t MaxCallbackGrowth = 3000;
    unsigned CallWeight = 1;
    bool DeoptFree = false;
};

FEATHER_CODEGEN_API IrOptimizationStats OptimizeIr(FunctionIR& IR, const IrProfile& Profile = {},
                                                   const InlineOptions& Inlining = {});
FEATHER_CODEGEN_API void VerifyIr(const FunctionIR& IR);
FEATHER_CODEGEN_API std::string FormatIr(const FunctionIR& IR);
} // namespace Feather::Codegen
