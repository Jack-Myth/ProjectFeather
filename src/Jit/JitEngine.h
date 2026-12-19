// 声明 JIT 引擎（Engine），负责管理函数热度统计、按需触发后端编译与已编译代码的生命周期。
#pragma once
#include "Backend.h"
#include "JitConfig.h"

namespace Feather::Jit
{
// VM 执行严格限定在所属线程（owner-thread）内，Worker VM 拥有各自独立的 IC 与可执行内存分配器。
class Engine
{
public:
    // 记录函数调用热度并在满足条件时触发 JIT 编译，返回已编译的原生函数指针（未编译时为 nullptr）
    const NativeFunction* Warm(const FunctionRuntime&, const bool* CollectionPending);
    JitMode Mode = JitMode::Auto;

    size_t Count() const
    {
        return Functions.size();
    }

private:
    std::unique_ptr<Backend> Emitter;
    std::vector<std::unique_ptr<NativeFunction>> Functions;
    size_t CodeBytes = 0;
};
} // namespace Feather::Jit
