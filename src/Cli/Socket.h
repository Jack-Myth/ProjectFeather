// Feather CLI 调试器使用的跨平台 TCP 传输层接口：提供端点解析以及基于 Content-Length 帧格式的连接与监听封装。
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace Feather::Cli
{

// TCP 主机地址与端口二元组
struct TcpEndpoint
{
    std::string Host;
    std::uint16_t Port = 0;
};

TcpEndpoint ParseTcpEndpoint(std::string_view Text);
std::string FormatTcpEndpoint(const TcpEndpoint& Endpoint);

// 承载 Content-Length 分帧 UTF-8 消息的单条全双工 TCP 连接；
// 同一时刻仅允许单个线程调用 ReceiveMessage，SendMessage 内部已加锁序列化，可多线程并发调用。
class TcpConnection final
{
public:
    TcpConnection() = default;
    ~TcpConnection();
    TcpConnection(TcpConnection&&) noexcept;
    TcpConnection& operator=(TcpConnection&&) noexcept;
    TcpConnection(const TcpConnection&) = delete;
    TcpConnection& operator=(const TcpConnection&) = delete;

    static TcpConnection Connect(const TcpEndpoint& Endpoint);
    void SendMessage(std::string_view Message);
    std::optional<std::string> ReceiveMessage(std::size_t MaxMessageBytes);
    void Close() noexcept;
    explicit operator bool() const noexcept;

private:
    struct State;
    explicit TcpConnection(std::shared_ptr<State> Input);
    std::shared_ptr<State> Data;
    friend class TcpListener;
};

// TCP 服务端监听器封装，用于绑定端口并接受单个调试客户端连接
class TcpListener final
{
public:
    TcpListener() = default;
    ~TcpListener();
    TcpListener(TcpListener&&) noexcept;
    TcpListener& operator=(TcpListener&&) noexcept;
    TcpListener(const TcpListener&) = delete;
    TcpListener& operator=(const TcpListener&) = delete;

    static TcpListener Listen(const TcpEndpoint& Endpoint);
    TcpConnection Accept();
    std::uint16_t GetPort() const;
    void Close() noexcept;

private:
    struct State;
    explicit TcpListener(std::unique_ptr<State> Input);
    std::unique_ptr<State> Data;
};

} // namespace Feather::Cli
