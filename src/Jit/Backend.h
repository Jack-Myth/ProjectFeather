// 定义 JIT 后端的抽象接口与原生函数元数据（NativeFunction、Backend），
// 并提供无 GC/无脚本重入的快速调用解析入口。
#pragma once
#include "../Vm/Internal.h"

namespace Feather::Jit
{
// 在不进入脚本执行且不触发 GC 的前提下解析装箱调用；未命中时保持调用未执行状态。
FEATHER_API const NativeFunction* ResolveCall(FeatherNativeActivation*, const VmValue* Constants, const VmValue* Window,
                                              unsigned Count) noexcept;

// 已编译原生函数的元数据与入口描述
struct NativeFunction
{
    virtual ~NativeFunction() = default;
    // 常规装箱调用入口
    NativeEntry Entry = nullptr;
    // 免装箱直接调用入口（用于快速路径/FFI 回调）
    const void* DirectEntry = nullptr;
    const VmValue* Constants = nullptr;
    // 直接调用入口签名 ID，用于匹配静态签名
    uint32_t EntrySignature = UINT32_MAX;
    // 标记函数是否满足无副作用/可重放条件，从而允许用于直接回调路径
    bool Replayable = false;
    // 标记执行期间是否可能触发 GC
    bool MayCollect = true;
    // 生成的机器码字节数，用于代码预算统计
    size_t Bytes = 0;
};

// JIT 代码生成后端抽象接口
class Backend
{
public:
    virtual ~Backend() = default;
    virtual std::unique_ptr<NativeFunction> Compile(const FunctionRuntime&, const bool* CollectionPending,
                                                    size_t ByteBudget) = 0;
};

FEATHER_CODEGEN_API std::unique_ptr<Backend> CreateX64Backend();
} // namespace Feather::Jit
