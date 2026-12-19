// Feather CLI 跨平台 TCP 套接字实现：封装 Winsock2 与 POSIX socket 差异，实现 Content-Length 消息帧收发。
#include "Socket.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cerrno>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <vector>

// Windows Winsock2 平台适配层（#undef SendMessage 避免与 Win32 宏冲突）
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#undef SendMessage
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace Feather::Cli
{
namespace
{

// 屏蔽 Windows 与 POSIX 套接字类型、错误码及关闭接口差异
#ifdef _WIN32
using SocketHandle = SOCKET;
constexpr SocketHandle InvalidSocket = INVALID_SOCKET;
using SocketLength = int;

int LastSocketError()
{
    return WSAGetLastError();
}

void CloseSocket(SocketHandle Handle)
{
    closesocket(Handle);
}

void ShutdownSocket(SocketHandle Handle)
{
    shutdown(Handle, SD_BOTH);
}

// 延迟且仅初始化一次 Winsock 2.2 运行库
void InitializeSockets()
{
    static std::once_flag Once;
    static int Result = 0;
    std::call_once(Once,
                   []
                   {
                       WSADATA Data{};
                       Result = WSAStartup(MAKEWORD(2, 2), &Data);
                   });
    if (Result != 0)
        throw std::runtime_error("cannot initialize Winsock: " + std::to_string(Result));
}
#else
using SocketHandle = int;
constexpr SocketHandle InvalidSocket = -1;
using SocketLength = socklen_t;

int LastSocketError()
{
    return errno;
}

void CloseSocket(SocketHandle Handle)
{
    close(Handle);
}

void ShutdownSocket(SocketHandle Handle)
{
    shutdown(Handle, SHUT_RDWR);
}

// 延迟且仅初始化一次 Winsock 2.2 运行库
void InitializeSockets()
{
}
#endif

[[noreturn]] void SocketFailure(std::string_view Action)
{
    throw std::runtime_error(std::string(Action) + " failed (socket error " + std::to_string(LastSocketError()) + ")");
}

// 通过 getaddrinfo 解析目标地址并建立 TCP 客户端连接（兼容 IPv4/IPv6）
SocketHandle OpenConnected(const TcpEndpoint& Endpoint)
{
    InitializeSockets();
    addrinfo Hints{};
    Hints.ai_family = AF_UNSPEC;
    Hints.ai_socktype = SOCK_STREAM;
    Hints.ai_protocol = IPPROTO_TCP;
    addrinfo* Addresses = nullptr;
    auto Port = std::to_string(Endpoint.Port);
    auto Error = getaddrinfo(Endpoint.Host.c_str(), Port.c_str(), &Hints, &Addresses);
    if (Error != 0)
        throw std::runtime_error("cannot resolve TCP endpoint");
    SocketHandle Result = InvalidSocket;
    for (auto* Address = Addresses; Address; Address = Address->ai_next)
    {
        auto Candidate = socket(Address->ai_family, Address->ai_socktype, Address->ai_protocol);
        if (Candidate == InvalidSocket)
            continue;
        if (connect(Candidate, Address->ai_addr, static_cast<SocketLength>(Address->ai_addrlen)) == 0)
        {
            Result = Candidate;
            break;
        }
        CloseSocket(Candidate);
    }
    freeaddrinfo(Addresses);
    if (Result == InvalidSocket)
        SocketFailure("connect");
    return Result;
}

// 绑定并监听指定 TCP 端点（启用 SO_REUSEADDR，等待队列长度为 1）
SocketHandle OpenListener(const TcpEndpoint& Endpoint)
{
    InitializeSockets();
    addrinfo Hints{};
    Hints.ai_family = AF_UNSPEC;
    Hints.ai_socktype = SOCK_STREAM;
    Hints.ai_protocol = IPPROTO_TCP;
    Hints.ai_flags = AI_PASSIVE;
    addrinfo* Addresses = nullptr;
    auto Port = std::to_string(Endpoint.Port);
    const char* Host = Endpoint.Host.empty() ? nullptr : Endpoint.Host.c_str();
    auto Error = getaddrinfo(Host, Port.c_str(), &Hints, &Addresses);
    if (Error != 0)
        throw std::runtime_error("cannot resolve TCP listen endpoint");
    SocketHandle Result = InvalidSocket;
    for (auto* Address = Addresses; Address; Address = Address->ai_next)
    {
        auto Candidate = socket(Address->ai_family, Address->ai_socktype, Address->ai_protocol);
        if (Candidate == InvalidSocket)
            continue;
        int Reuse = 1;
        setsockopt(Candidate, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&Reuse), sizeof(Reuse));
        if (bind(Candidate, Address->ai_addr, static_cast<SocketLength>(Address->ai_addrlen)) == 0 &&
            listen(Candidate, 1) == 0)
        {
            Result = Candidate;
            break;
        }
        CloseSocket(Candidate);
    }
    freeaddrinfo(Addresses);
    if (Result == InvalidSocket)
        SocketFailure("listen");
    return Result;
}

// 解析 HTTP 风格的帧头部（CRLF 分隔），提取并校验唯一的 Content-Length 字段
std::size_t ParseLength(std::string_view Header)
{
    std::optional<std::size_t> Length;
    std::size_t Start = 0;
    while (Start < Header.size())
    {
        auto End = Header.find("\r\n", Start);
        if (End == std::string_view::npos)
            End = Header.size();
        auto Line = Header.substr(Start, End - Start);
        auto Colon = Line.find(':');
        if (Colon == std::string_view::npos)
            throw std::runtime_error("invalid framed-message header");
        auto Name = Line.substr(0, Colon);
        std::string Lower(Name);
        std::transform(Lower.begin(), Lower.end(), Lower.begin(),
                       [](unsigned char C) { return static_cast<char>(std::tolower(C)); });
        if (Lower == "content-length")
        {
            if (Length)
                throw std::runtime_error("duplicate Content-Length header");
            auto Value = Line.substr(Colon + 1);
            while (!Value.empty() && (Value.front() == ' ' || Value.front() == '\t'))
                Value.remove_prefix(1);
            std::size_t Parsed = 0;
            auto Result = std::from_chars(Value.data(), Value.data() + Value.size(), Parsed);
            if (Result.ec != std::errc{} || Result.ptr != Value.data() + Value.size())
                throw std::runtime_error("invalid Content-Length header");
            Length = Parsed;
        }
        Start = End + 2;
    }
    if (!Length)
        throw std::runtime_error("missing Content-Length header");
    return *Length;
}

} // namespace

struct TcpConnection::State final
{
    explicit State(SocketHandle Input) : Handle(Input)
    {
    }

    ~State()
    {
        Close();
    }

    void Close() noexcept
    {
        auto Old = Handle.exchange(InvalidSocket);
        if (Old != InvalidSocket)
        {
            ShutdownSocket(Old);
            CloseSocket(Old);
        }
    }

    std::atomic<SocketHandle> Handle{InvalidSocket};
    std::mutex SendMutex;
};

struct TcpListener::State final
{
    explicit State(SocketHandle Input) : Handle(Input)
    {
    }

    ~State()
    {
        Close();
    }

    void Close() noexcept
    {
        auto Old = Handle.exchange(InvalidSocket);
        if (Old != InvalidSocket)
            CloseSocket(Old);
    }

    std::atomic<SocketHandle> Handle{InvalidSocket};
};

// 解析 "host:port" 或 IPv6 "[host]:port" 格式的 TCP 端点字符串
TcpEndpoint ParseTcpEndpoint(std::string_view Text)
{
    auto Colon = Text.rfind(':');
    if (Colon == std::string_view::npos || Colon == 0 || Colon + 1 == Text.size())
        throw std::invalid_argument("TCP endpoint must be host:port");
    auto Host = Text.substr(0, Colon);
    if (Host.front() == '[' && Host.back() == ']')
    {
        Host.remove_prefix(1);
        Host.remove_suffix(1);
    }
    unsigned Port = 0;
    auto PortText = Text.substr(Colon + 1);
    auto Result = std::from_chars(PortText.data(), PortText.data() + PortText.size(), Port);
    if (Result.ec != std::errc{} || Result.ptr != PortText.data() + PortText.size() || Port == 0 || Port > 65535)
        throw std::invalid_argument("TCP port must be between 1 and 65535");
    return {std::string(Host), static_cast<std::uint16_t>(Port)};
}

std::string FormatTcpEndpoint(const TcpEndpoint& Endpoint)
{
    auto Host = Endpoint.Host.find(':') == std::string::npos ? Endpoint.Host : "[" + Endpoint.Host + "]";
    return Host + ":" + std::to_string(Endpoint.Port);
}

TcpConnection::TcpConnection(std::shared_ptr<State> Input) : Data(std::move(Input))
{
}

TcpConnection::~TcpConnection()
{
    Close();
}

TcpConnection::TcpConnection(TcpConnection&&) noexcept = default;
TcpConnection& TcpConnection::operator=(TcpConnection&&) noexcept = default;

TcpConnection TcpConnection::Connect(const TcpEndpoint& Endpoint)
{
    return TcpConnection(std::make_shared<State>(OpenConnected(Endpoint)));
}

// 按 Content-Length 帧格式发送完整消息；非 Windows 平台使用 MSG_NOSIGNAL 避免 SIGPIPE
void TcpConnection::SendMessage(std::string_view Message)
{
    if (!Data)
        throw std::runtime_error("TCP connection is closed");
    std::string Header = "Content-Length: " + std::to_string(Message.size()) + "\r\n\r\n";
    std::lock_guard Lock(Data->SendMutex);
    auto SendAll = [&](std::string_view Bytes)
    {
        while (!Bytes.empty())
        {
            auto Handle = Data->Handle.load();
            if (Handle == InvalidSocket)
                throw std::runtime_error("TCP connection is closed");
            auto Count = static_cast<int>(
                std::min<std::size_t>(Bytes.size(), static_cast<std::size_t>(std::numeric_limits<int>::max())));
#ifdef _WIN32
            auto Sent = send(Handle, Bytes.data(), Count, 0);
#else
            auto Sent = send(Handle, Bytes.data(), Count, MSG_NOSIGNAL);
#endif
            if (Sent <= 0)
                SocketFailure("send");
            Bytes.remove_prefix(static_cast<std::size_t>(Sent));
        }
    };
    SendAll(Header);
    SendAll(Message);
}

// 读取一条完整的 Content-Length 分帧消息；对端正常关闭返回 nullopt，头部限长 8 KiB
std::optional<std::string> TcpConnection::ReceiveMessage(std::size_t MaxMessageBytes)
{
    if (!Data)
        return std::nullopt;
    auto ReceiveByte = [&](char& Byte) -> bool
    {
        auto Handle = Data->Handle.load();
        if (Handle == InvalidSocket)
            return false;
        auto Count = recv(Handle, &Byte, 1, 0);
        if (Count == 0)
            return false;
        if (Count < 0)
            SocketFailure("receive");
        return true;
    };
    std::string Header;
    while (!Header.ends_with("\r\n\r\n"))
    {
        char Byte = 0;
        if (!ReceiveByte(Byte))
        {
            if (Header.empty())
                return std::nullopt;
            throw std::runtime_error("connection closed inside framed-message header");
        }
        Header.push_back(Byte);
        if (Header.size() > 8192)
            throw std::runtime_error("framed-message header exceeds 8 KiB");
    }
    Header.resize(Header.size() - 4);
    auto Length = ParseLength(Header);
    if (Length > MaxMessageBytes)
        throw std::runtime_error("framed message exceeds its size limit");
    std::string Message(Length, '\0');
    std::size_t Offset = 0;
    while (Offset < Length)
    {
        auto Handle = Data->Handle.load();
        if (Handle == InvalidSocket)
            throw std::runtime_error("connection closed inside framed message");
        auto Count = static_cast<int>(
            std::min<std::size_t>(Length - Offset, static_cast<std::size_t>(std::numeric_limits<int>::max())));
        auto Received = recv(Handle, Message.data() + Offset, Count, 0);
        if (Received == 0)
            throw std::runtime_error("connection closed inside framed message");
        if (Received < 0)
            SocketFailure("receive");
        Offset += static_cast<std::size_t>(Received);
    }
    return Message;
}

void TcpConnection::Close() noexcept
{
    if (Data)
        Data->Close();
}

TcpConnection::operator bool() const noexcept
{
    return Data && Data->Handle.load() != InvalidSocket;
}

TcpListener::TcpListener(std::unique_ptr<State> Input) : Data(std::move(Input))
{
}

TcpListener::~TcpListener()
{
    Close();
}

TcpListener::TcpListener(TcpListener&&) noexcept = default;
TcpListener& TcpListener::operator=(TcpListener&&) noexcept = default;

TcpListener TcpListener::Listen(const TcpEndpoint& Endpoint)
{
    return TcpListener(std::make_unique<State>(OpenListener(Endpoint)));
}

TcpConnection TcpListener::Accept()
{
    if (!Data)
        throw std::runtime_error("TCP listener is closed");
    auto Handle = Data->Handle.load();
    auto Accepted = accept(Handle, nullptr, nullptr);
    if (Accepted == InvalidSocket)
        SocketFailure("accept");
    return TcpConnection(std::make_shared<TcpConnection::State>(Accepted));
}

// 查询监听套接字实际绑定的端口号（适用于端口为 0 的自动分配场景）
std::uint16_t TcpListener::GetPort() const
{
    if (!Data)
        throw std::runtime_error("TCP listener is closed");
    sockaddr_storage Address{};
    SocketLength Length = sizeof(Address);
    if (getsockname(Data->Handle.load(), reinterpret_cast<sockaddr*>(&Address), &Length) != 0)
        SocketFailure("getsockname");
    if (Address.ss_family == AF_INET)
        return ntohs(reinterpret_cast<const sockaddr_in*>(&Address)->sin_port);
    if (Address.ss_family == AF_INET6)
        return ntohs(reinterpret_cast<const sockaddr_in6*>(&Address)->sin6_port);
    throw std::runtime_error("unknown TCP address family");
}

void TcpListener::Close() noexcept
{
    if (Data)
        Data->Close();
}

} // namespace Feather::Cli
