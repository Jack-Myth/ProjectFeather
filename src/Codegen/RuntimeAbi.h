// 定义 C 兼容的运行时 ABI（FeatherRuntimeAbi）与本地激活帧结构，
// 作为 JIT / AOT 生成代码回调 VM 辅助函数、管理 GC 根链、重建栈帧与触发去优化的稳定边界。
#pragma once
#include <Feather/Export.h>
#include <stdint.h>
#ifdef __cplusplus
namespace Feather
{
class Vm;
class ScriptObject;
struct ExecutionState;
struct Frame;
struct NativeContext;
} // namespace Feather

using FeatherVm = Feather::Vm;
using FeatherScriptObject = Feather::ScriptObject;
using FeatherNativeContext = Feather::NativeContext;
using FeatherExecution = Feather::ExecutionState;
using FeatherFrame = Feather::Frame;
extern "C"
{
#else
typedef struct FeatherVm FeatherVm;
typedef struct FeatherScriptObject FeatherScriptObject;
typedef struct FeatherExecution FeatherExecution;
typedef struct FeatherNativeContext FeatherNativeContext;
typedef struct FeatherFrame FeatherFrame;
#endif

    enum
    {
        FeatherRuntimeAbiVersion = 53
    };

    enum
    {
        FEATHER_ERR_NULL_MEMBER = 0,
        FEATHER_ERR_ARRAY_INDEX = 1,
        FEATHER_ERR_BUFFER_INDEX = 2,
        FEATHER_ERR_BUFFER_RANGE = 3,
        FEATHER_ERR_STRING_INDEX = 4,
        FEATHER_ERR_IMPORT_UNINIT = 5,
        FEATHER_ERR_DIV_BY_ZERO = 6,
        FEATHER_ERR_ARRAY_ELEMENT = 7,
        FEATHER_ERR_TYPE_MISMATCH = 8
    };

#define FEATHER_NATIVE_TRANSFER UINT32_MAX
#define FEATHER_NATIVE_ERROR_EXIT (UINT32_MAX - 1u)
#define FEATHER_NATIVE_RETURN_EXIT (UINT32_MAX - 2u)
#define FEATHER_NATIVE_TAIL_EXIT (UINT32_MAX - 3u)
#define FEATHER_NATIVE_ERROR (UINT64_MAX - 2ull)

    // 栈上串接的 GC 根片段链表，使本地帧中的活跃对象在跨辅助调用期间对 GC 可见。
    typedef struct FeatherRootSpan
    {
        const struct FeatherRootSpan* Parent;
        const uint64_t* Values;
        uint32_t Count;
    } FeatherRootSpan;

    // 嵌套本地调用会消耗 DepthBudget；发生控制权转移（FEATHER_NATIVE_TRANSFER）时由宿主恢复活跃 VM 帧。
    typedef struct FeatherNativeActivation
    {
        FeatherNativeContext* Context;
        uint32_t DepthBudget;
        uint32_t TailReusable;
        const FeatherRootSpan* Roots;
        const void* TypeEnvironment;
        // Worker 使用的常量索引相对于当前活跃模块。
        const void* Constants;
        // 显式原生错误通道：非 0 时存放未捕获的脚本 Error（未带 Raised 标志的 VmValue::FromNative）。
        uint64_t PendingError;
        // 原生返回通道：返回 FEATHER_NATIVE_RETURN_EXIT 时存放装箱返回值。
        uint64_t ReturnValue;
        // 当前调用 ABI 辅助例程时的原始 64 位指令字（供无字节码 .fnc 解码操作数）。
        uint64_t EncodedInst;
    } FeatherNativeActivation;

    // 本地代码单步回退或返回时的状态码。
    enum FeatherStepStatus
    {
        FeatherContinue,
        FeatherReturned,
        FeatherFault
    };

    // 单步执行/返回结果，包含下一个字节码 PC、状态与装箱返回值。
    typedef struct FeatherStepResult
    {
        uint32_t NextPc;
        uint32_t Status;
        uint64_t Value;
    } FeatherStepResult;

    // 通过本地直调路径透传的上下文：函数表与常量均归属当前 worker 所在的冻结模块。
    // Worker 接收剩余调用深度预算与已校验参数；捕获变量的 LLVM worker 还会额外接收当前闭包盒。
    typedef struct FeatherDirectContext
    {
        struct FeatherRuntimeAbi const* Abi;
        const void* const* Functions;
        const uint64_t* Constants;
        const uint8_t* CollectFlag;
        FeatherNativeActivation* Activation;
    } FeatherDirectContext;

    // JIT / AOT 本地代码调用运行时辅助例程的函数指针跳转表（C ABI）。
    typedef struct FeatherRuntimeAbi
    {
        uint32_t Version;
        uint32_t StructSize;
        // 无分配的叶子辅助函数。
        uint64_t (*StringQuery)(uint32_t Method, uint64_t Receiver, uint64_t Needle, uint64_t Start);
        uint32_t (*EqualStringBytes)(uint64_t Left, uint64_t Right); // 调用前已校验字符串标签且长度相等。
        uint64_t (*TryConcat)(FeatherNativeActivation*, uint64_t Left, uint64_t Right); // 未命中返回 UINT64_MAX。
        // 返回的内部槽位指针在发生任何结构变更后立即失效，严禁发布到 VM 帧中。
        uint64_t* (*LookupStringSlot)(FeatherNativeActivation*, uint64_t Receiver, uint64_t Key);
        // 可能触发分配的字符串操作；调用期间通过 Roots 链表保持活跃本地帧的 GC 根有效。
        uint64_t (*ConcatStrings)(FeatherNativeActivation*, const uint64_t* Parts, uint32_t Count);
        uint64_t (*Substring)(FeatherNativeActivation*, uint64_t Self, uint64_t Start, uint64_t Length,
                              uint32_t HasLength);
        // 在本地写入数组前校验依赖模块的元素描述符；不会进入脚本代码或触发 GC。
        uint32_t (*AcceptsArrayElement)(FeatherScriptObject* Owner, uint64_t Value);
        // 以 binary64 位模式传递数值，使叶子调用与平台浮点参数寄存器约定解耦。
        uint32_t (*IntegerBits)(uint64_t Number);
        uint32_t (*CanStoreBufferByte)(uint64_t Receiver);
        uint64_t (*Remainder)(uint64_t Left, uint64_t Right);
        // 重建由外到内的 FrameState 链时进入虚拟内联被调帧；参数为装箱实参，重建期间不触发 GC。
        void* (*RestoreInline)(FeatherNativeActivation*, uint32_t CallPc, uint32_t Function, const uint64_t* Arguments,
                               uint32_t Count);
        void* (*ReleaseInline)(FeatherNativeActivation*, uint32_t Count);
        // 发布重建后的 PC 并将控制权交回 VM（由 VM 接管异常展开）。
        uint32_t (*ResumeAt)(FeatherNativeActivation*, uint32_t Pc);
        // 在重建帧中执行显式抛出：VM 记录异常源、清理已消费调用窗口并定位外层处理器。
        uint32_t (*UnwindAt)(FeatherNativeActivation*, uint32_t FaultPc);
        // 执行单条原始字节码指令或响应循环安全点轮询；Root span
        // 在返回前（含嵌套调用）持续有效，返回空指针表示移交控制权。
        void* (*StepState)(FeatherNativeActivation*, uint32_t Pc, const uint64_t* Roots, uint32_t RootCount,
                           uint32_t PollOnly, uint32_t* NextPc);
        // 在本地栈外预留大尺寸帧发布缓冲区；Count 为 0 时释放 Buffer，不会触发 GC 或进入脚本。
        uint64_t* (*StateBuffer)(FeatherNativeActivation*, uint64_t* Buffer, uint32_t Count);
        // GC 标记未置位时执行已预热的快速分配；返回 UINT64_MAX 表示回退执行原始 VM 指令。
        uint64_t (*TryNewInstance)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc);
        uint64_t (*TryNewTyped)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc, const void* Environment,
                                uint64_t Receiver, uint32_t StorageHint);
        // 校验依赖模块的形参契约，不执行脚本也不触发 GC。
        uint32_t (*AcceptsParameter)(FeatherNativeActivation*, uint32_t Function, uint32_t Parameter, uint64_t Value,
                                     uint64_t FirstArgument, const void* CallableBox);
        // 冷路径退出时预留原始实参与寄存器窗口空间。
        uint64_t* (*BeginDirectExit)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc, const void* ClosureBox);
        uint64_t (*ForeignResult)(void* Binding, uint32_t Position, uint64_t Bits, uint64_t Previous);
        uint32_t (*ResumeDirect)(FeatherNativeActivation*, uint32_t CallPc);
        // 未命中返回 UINT64_MAX；ResolveMethod 会将结果对的第二个字写入 Second。
        uint64_t (*TryNativeMember)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc, uint64_t Receiver,
                                    uint64_t* Second);
        uint64_t (*TryCallNative)(FeatherNativeActivation*, const uint64_t* Window, uint32_t Count, uint32_t Method);
        // 不触发 GC；UINT64_MAX 表示省略的可选参数或提交前的未命中。
        uint64_t (*ArrayOp)(uint32_t Method, uint64_t Self, uint64_t First, uint64_t Second);
        // Owner 为已校验且已满的数组；扩容不触发 GC 也不进入脚本，返回 0 表示在提交追加前走冷路径退出。
        uint32_t (*TryGrowArray)(FeatherNativeActivation*, uint64_t Owner);
        // 命中时保留原装箱值；返回 0 表示恢复执行原始类型转换/检查指令。
        uint32_t (*MatchType)(void* Guard, uint64_t Value, const void* Environment, uint64_t Receiver);
        // 完整运行时 `is` 类型判断：0 = false，1 = true，UINT32_MAX = 异常或需回退。
        uint32_t (*IsType)(void* Guard, uint64_t Value, const void* Environment, uint64_t Receiver);
        // 执行单条受支持的非调用类操作；未命中发生在任何可见写入之前。
        uint64_t (*WorkerOp)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc, const void* Environment,
                             const uint64_t* Operands, uint32_t StorageHint);
        uint32_t (*Poll)(FeatherNativeActivation*);
        // 冷路径栈帧物化闭包（不能在其中触发 GC）。
        uint64_t (*MaterializeClosure)(FeatherNativeActivation*, uint32_t Target, const uint64_t* Captures,
                                       const void* Environment);
        uint64_t (*ClosurePrototype)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc, uint32_t Target,
                                     const void* Hidden, uint64_t Self);
        // 超多态虚调用 PIC 未命中时的轻量查表回退，不触发 GC 或进入脚本；失败返回 UINT64_MAX。
        uint64_t (*LookupVirtual)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc, uint64_t Receiver);
        // 全局变量缓存未命中时原地解析并填充 GlobalCache[Pc]；未定义或已抛出 Error 返回 UINT64_MAX。
        uint64_t (*LoadGlobalSlow)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc, uint32_t NameIndex);
        // 原地解析方法并填充 MethodCache[Pc]（将接收者或成员写入 Second）；需走元方法或报错返回 UINT64_MAX。
        uint64_t (*ResolveMethodSlow)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc, uint64_t Receiver,
                                      uint64_t* Second);
        // 原地执行非脚本元方法的 GetField 并填充 ShapeCache[Pc]；需走脚本 meta:index 或报错返回 UINT64_MAX。
        uint64_t (*GetMemberSlow)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc, uint64_t Receiver);
        // 通用原生调用：支持所有宿主 NativeObject、脚本函数/闭包、GenericFactory、BoundFunction、Invoke 与 meta:call。
        // 正常返回结果 Bits；脚本 Error 写入 Activation->PendingError 并返回 FEATHER_NATIVE_ERROR；需回退返回 UINT64_MAX。
        uint64_t (*CallAny)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc, const uint64_t* Window,
                            uint32_t Count, uint32_t Method);
        // 准备显式 throw：校验操作数为 Error（否则构造 Error("throw requires Error")），记录 ErrorLocation，
        // 并将未带 Raised 标志的 Error 写入 Activation->PendingError 后返回其 Bits。
        uint64_t (*PrepareThrow)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc, uint64_t Value);
        // 通用装箱值相等比较叶函数：0 = false，1 = true，UINT32_MAX = 含 Raised 错误。
        uint32_t (*EqualValues)(uint64_t Left, uint64_t Right);
        // 预热动态字段的 ShapeCache[Pc]：若接收者为含该字段的 ScriptObject 则填充缓存并返回 1，否则返回 0。
        uint32_t (*WarmShapeCache)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc, uint64_t Receiver);
        // 冷路径解析原生命名空间/宿主类导出并填充 ExportSites[Pc]；返回 Callable Bits、FEATHER_NATIVE_ERROR 或 UINT64_MAX。
        uint64_t (*ResolveExportSlow)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc, uint64_t Receiver,
                                      uint32_t ScalarSig);
        // 完整运行期 Cast / CheckType 慢路径（含基础类型转换与显式错误上报）；返回转换后 Bits、FEATHER_NATIVE_ERROR 或 UINT64_MAX。
        uint64_t (*CastSlow)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc, uint64_t Value,
                             const void* Hidden, uint64_t Receiver);
        // 按预定义错误码构造 Error、记录 ErrorLocation 并写入 Activation->PendingError。
        void (*RaiseRuntimeError)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc, uint32_t Kind);
        // SetField CheckStore 慢路径：校验类字段类型契约并缓存 AcceptedInstance，失败写入 PendingError 返回 FEATHER_NATIVE_ERROR。
        uint64_t (*CheckFieldStoreSlow)(FeatherNativeActivation*, uint32_t Function, uint32_t GuardPc, uint32_t StorePc,
                                        uint64_t Self, uint64_t Value);
        // 含 FFI PointerFields 的 ByteBuffer 写字节慢路径（不触发 GC，索引与字节范围已在调用前校验）。
        void (*StoreBufferByteSlow)(uint64_t Receiver, uint64_t Index, uint64_t Byte);
        // CallVirtual 慢路径：处理 null/非脚本接收者报错、宿主类方法调用及动态虚派发。
        uint64_t (*CallVirtualSlow)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc, const uint64_t* Args,
                                    uint32_t Count);
        // CallForeign 慢路径：处理首次冷解析、非直调签名、byref 写回与 FFI 报错。
        uint64_t (*CallForeignSlow)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc, uint64_t* Args,
                                    uint32_t Count);
        // 内联调用形参校验失败报错：在调用点记录 ErrorLocation 并写入 Activation->PendingError。
        void (*RaiseParamError)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc, uint32_t Target,
                                uint32_t Param, uint64_t Receiver, const void* Closure);
        // 原生尾调用蹦床：符合条件时原地替换当前帧并返回 FEATHER_NATIVE_TAIL_EXIT；
        // 否则经 CallAny 执行并返回 FEATHER_NATIVE_RETURN_EXIT（结果写入 ReturnValue）或 FEATHER_NATIVE_ERROR_EXIT。
        uint32_t (*PrepareTailCall)(FeatherNativeActivation*, uint32_t Function, uint32_t Pc, const uint64_t* Window,
                                    uint32_t Count, uint32_t Method);
    } FeatherRuntimeAbi;

    FEATHER_API const FeatherRuntimeAbi* FeatherGetRuntimeAbi(void);
#ifdef __cplusplus
}
#endif
