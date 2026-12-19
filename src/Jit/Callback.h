// 定义 FFI 原生回调跳板（trampoline）的运行时上下文与编译分配器接口，
// 支持将 C ABI 回调桥接到 Feather VM 或直接进入已编译的 JIT 原生入口。
#pragma once
#include "../ForeignAbi.hpp"
#include "../Codegen/RuntimeAbi.h"
#include <Feather/Detail/VmValue.hpp>
#include <span>

namespace Feather
{
enum class JitMode;
}

namespace Feather::Jit
{
// FFI 回调的直接调用快速路径上下文，由跳板代码读取以判断是否可绕过装箱桥接
struct CallbackDirect
{
    const FeatherDirectContext* Context = nullptr;
    // 指向目标函数 DirectEntry 指针的地址（JIT 预热后动态更新）
    const void* const* Entry = nullptr;
    // 指令/执行预算计数器指针
    const uint32_t* Budget = nullptr;
    const JitMode* Mode = nullptr;
    // 拥有该 VM 的线程 ID，跨线程回调必须回退到通用路径
    uint32_t OwnerThreadId = 0;
    bool PendingError = false;
};

// FFI 回调跳板代码编译与生命周期管理接口
class CallbackArena
{
public:
    // 通用回退调用入口：接收回调闭包指针与装箱参数数组
    using Entry = uint64_t (*)(void*, VmValue*) noexcept;
    virtual ~CallbackArena() = default;
    virtual std::shared_ptr<void> Compile(std::span<const Foreign::Parameter>, Foreign::Kind, void* Callback,
                                          CallbackDirect&, Entry Invoke) = 0;
};

std::shared_ptr<CallbackArena> CreateCallbackArena();
} // namespace Feather::Jit
