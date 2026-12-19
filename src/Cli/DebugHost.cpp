// Feather CLI 调试宿主实现：通过 TCP 通道桥接 DebugTarget 与远程调试客户端，管理接收线程与启动同步。
#include "DebugHost.h"
#include "Socket.h"

#include <Feather/Debug.h>

#include <iostream>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace Feather::Cli
{
namespace
{

constexpr std::size_t MaxDebugMessageBytes = 1024 * 1024;

// 基于 TcpConnection 的 DebugChannel 实现：线程安全地向已连接的调试客户端发送协议消息
class SocketDebugChannel final : public DebugChannel
{
public:
    void Attach(std::shared_ptr<TcpConnection> Input)
    {
        std::lock_guard Lock(Mutex);
        if (Closed)
        {
            Input->Close();
            return;
        }
        Connection = std::move(Input);
    }

    void SendProtocolMessage(std::string_view Message) noexcept override
    {
        std::lock_guard Lock(Mutex);
        if (Closed || !Connection)
            return;
        try
        {
            Connection->SendMessage(Message);
        }
        catch (...)
        {
            Connection->Close();
        }
    }

    void Close() noexcept
    {
        std::lock_guard Lock(Mutex);
        Closed = true;
        if (Connection)
            Connection->Close();
    }

private:
    std::mutex Mutex;
    std::shared_ptr<TcpConnection> Connection;
    bool Closed = false;
};

} // namespace

// 启动 TCP 监听与后台接收线程，按需等待调试器握手放行，再把 DebugTarget 注入 VM 运行程序
int RunDebugProgram(const CompiledProgram& Program, const std::filesystem::path& EntryPath, ModuleFileKind Kind,
                    std::string_view ListenEndpoint, bool WaitForDebugger)
{
    auto Endpoint = ParseTcpEndpoint(ListenEndpoint);
    auto Listener = std::make_shared<TcpListener>(TcpListener::Listen(Endpoint));
    std::cerr << "debug target listening on " << FormatTcpEndpoint(Endpoint) << '\n';

    auto Channel = std::make_shared<SocketDebugChannel>();
    auto Target = std::make_shared<DebugTarget>(Channel, DebugTargetOptions{
                                                             .MaxMessageBytes = MaxDebugMessageBytes,
                                                             .WaitForDebugger = WaitForDebugger,
                                                             .ReportEachExecution = false,
                                                         });
    std::mutex FailureMutex;
    std::condition_variable ConnectionChanged;
    std::string TransportFailure;
    bool Connected = false;
    bool ReceiverFinished = false;
    // 后台接收线程：接受单个调试器连接后关闭监听器，持续读取协议帧并分发给 DebugTarget
    std::jthread Receiver(
        [&]
        {
            try
            {
                auto Connection = std::make_shared<TcpConnection>(Listener->Accept());
                Listener->Close();
                Channel->Attach(Connection);
                {
                    std::lock_guard Lock(FailureMutex);
                    Connected = true;
                }
                ConnectionChanged.notify_all();
                while (auto Message = Connection->ReceiveMessage(MaxDebugMessageBytes))
                    Target->DispatchProtocolMessage(*Message);
            }
            catch (const std::exception& Failure)
            {
                std::lock_guard Lock(FailureMutex);
                TransportFailure = Failure.what();
            }
            Target->Close();
            {
                std::lock_guard Lock(FailureMutex);
                ReceiverFinished = true;
            }
            ConnectionChanged.notify_all();
        });

    // 若启用 --wait-debugger，需先等待客户端连入并收到继续执行许可（runIfWaitingForDebugger）
    if (WaitForDebugger)
    {
        {
            std::unique_lock Lock(FailureMutex);
            ConnectionChanged.wait(Lock, [&] { return Connected || ReceiverFinished; });
            if (!Connected)
            {
                auto Failure = TransportFailure;
                Lock.unlock();
                Listener->Close();
                Receiver.join();
                throw std::runtime_error(Failure.empty() ? "debugger disconnected before connecting"
                                                         : "debug transport: " + Failure);
            }
        }
        if (!Target->WaitForExecutionPermission())
        {
            Channel->Close();
            Receiver.join();
            throw std::runtime_error("debugger disconnected before execution started");
        }
    }

    // 在主线程运行目标程序；结束后通知调试器执行完成（正常或异常），并清理连接与接收线程
    try
    {
        auto Result = RunProgram(Program, EntryPath, Kind, {.Debugger = Target});
        Target->NotifyExecutionFinished(false);
        if (!WaitForDebugger)
        {
            Target->Close();
            Listener->Close();
            Channel->Close();
        }
        Receiver.join();
        Channel->Close();
        return Result;
    }
    catch (...)
    {
        Target->NotifyExecutionFinished(true);
        if (!WaitForDebugger)
        {
            Target->Close();
            Listener->Close();
            Channel->Close();
        }
        Receiver.join();
        Channel->Close();
        throw;
    }
}

} // namespace Feather::Cli
