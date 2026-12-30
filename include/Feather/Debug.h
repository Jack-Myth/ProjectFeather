#pragma once
// 提供可嵌入 VM 的 Feather 调试协议端点（DebugTarget）及宿主通信通道抽象（DebugChannel）。

#include <Feather/Runtime.h>

#include <memory>
#include <cstddef>
#include <string_view>

namespace Feather
{

// 宿主提供的调试传输通道：每次调用携带一条完整的 UTF-8 JSON 协议消息，可能来自传输分发线程或 VM 线程。
class FEATHER_DEBUG_API DebugChannel
{
public:
    virtual ~DebugChannel() = default;
    virtual void SendProtocolMessage(std::string_view Message) noexcept = 0;
};

// 调试目标端点配置项。
struct DebugTargetOptions
{
    std::size_t MaxMessageBytes = 1024 * 1024;
    // 开启后宿主可阻塞等待远程调试器发送 Runtime.runIfWaitingForDebugger 再启动 VM；
    // 普通嵌入式目标保持关闭以沿用原有执行生命周期。
    bool WaitForDebugger = false;
    // 若多次 Vm::Run 共同构成一次用户可见的程序运行，可关闭此项并在整个程序结束时手动调用 NotifyExecutionFinished。
    bool ReportEachExecution = true;
};

// 可嵌入的 Feather 调试协议端点：栈帧 PC 对应指令槽位，变量作用域暴露已声明局部变量与模块全局变量。
// DispatchProtocolMessage 线程安全且不会直接访问 VM 状态。
class FEATHER_DEBUG_API DebugTarget final : public VmDebugController
{
public:
    explicit DebugTarget(std::shared_ptr<DebugChannel> Channel, DebugTargetOptions Options = {});
    ~DebugTarget() override;
    DebugTarget(const DebugTarget&) = delete;
    DebugTarget& operator=(const DebugTarget&) = delete;

    void DispatchProtocolMessage(std::string_view Message) noexcept;
    // 供开启 WaitForDebugger 的宿主等待调试器放行；若目标在放行前关闭则返回 false。
    bool WaitForExecutionPermission() noexcept;
    void NotifyExecutionFinished(bool Faulted) noexcept;
    // 永久关闭调试目标并唤醒处于暂停状态的 VM；在宿主传输断开时调用，待 VM 空闲后再移除控制器。
    void Close() noexcept;
    void OnSafePoint(const VmDebugContext& Context) override;
    void OnError(const VmDebugContext& Context, const Value& Error, DebugErrorOrigin Origin) override;
    void OnExecutionFinished(bool Faulted) override;

private:
    struct Impl;
    std::unique_ptr<Impl> State;
};

} // namespace Feather
