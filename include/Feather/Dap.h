#pragma once
// 定义与传输层解耦的 Debug Adapter Protocol（DAP）适配器及宿主消息通道接口。

#include <Feather/Export.h>

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

namespace Feather
{

// 宿主提供的双向消息通道，连接 IDE 侧 DAP 传输与 Feather 调试目标传输。
// 消息为完整的 UTF-8 JSON 对象；Content-Length 分帧、套接字及进程生命周期由宿主管理。
class FEATHER_DEBUG_API DapChannel
{
public:
    virtual ~DapChannel() = default;
    virtual void SendDapMessage(std::string_view Message) noexcept = 0;
    virtual void SendTargetMessage(std::string_view Message) noexcept = 0;
};

// DAP 适配器初始化选项。
struct DapAdapterOptions
{
    // 主源码在 Feather 中以空模块 ID 表示；相对于入口的 file: 模块 ID 会与源码路径互转，其余模块 ID 原样透传。
    std::string PrimarySourcePath;
    std::size_t MaxMessageBytes = 1024 * 1024;
};

// 传输无关的 DAP 协议转换器，不持有 VM 也不主动建立连接。
// Dispatch* 方法线程安全；通道回调（DapChannel）不得抛出异常。
class FEATHER_DEBUG_API DapAdapter final
{
public:
    explicit DapAdapter(std::shared_ptr<DapChannel> Channel, DapAdapterOptions Options = {});
    ~DapAdapter();
    DapAdapter(const DapAdapter&) = delete;
    DapAdapter& operator=(const DapAdapter&) = delete;

    void DispatchDapMessage(std::string_view Message) noexcept;
    void DispatchTargetMessage(std::string_view Message) noexcept;
    void Close() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> State;
};

} // namespace Feather
