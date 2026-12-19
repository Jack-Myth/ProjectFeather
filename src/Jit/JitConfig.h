// 定义 JIT 编译触发阈值与资源预算常量。
#pragma once
#include <Feather/Runtime.h>

namespace Feather::Jit
{
// Auto 模式下触发 JIT 编译的函数热度阈值
inline constexpr unsigned HotThreshold = 32;
// 允许进行 JIT 编译的单函数最大 IR 指令数
inline constexpr size_t MaxInstructions = 65536;
// 单个 JIT 引擎实例允许分配的最大原生机器码总字节数（64 MiB）
inline constexpr size_t MaxCodeBytes = 64u << 20;
} // namespace Feather::Jit
