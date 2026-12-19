// network 原生模块核心实现：管理非阻塞 TCP/UDP 套接字生命周期、资源限额与 VM 空闲事件分发。
#include <Feather/NativeModule.h>
#include "Network.h"
#include "Platform.h"
#include <Feather/ByteBuffer.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <unordered_map>
#include <utility>

namespace Feather
{
namespace
{
namespace Net = NetworkPlatform;

void Arity(std::span<const Value> A, std::size_t Minimum, std::size_t Maximum)
{
    if (A.size() < Minimum || A.size() > Maximum)
        throw std::invalid_argument("network invalid argument count");
}

std::size_t Integer(const Value& Input, std::size_t Maximum, const char* Name)
{
    if (!Input.IsNumeric() || !std::isfinite(Input.AsNumber()) || Input.AsNumber() < 0 ||
        Input.AsNumber() > static_cast<double>(Maximum) || std::trunc(Input.AsNumber()) != Input.AsNumber())
        throw std::invalid_argument(std::string("network invalid ") + Name);
    return static_cast<std::size_t>(Input.AsNumber());
}

const std::string& Text(const Value& Input)
{
    if (Input.GetType() != ValueType::String)
        throw std::invalid_argument("network expected string");
    return Input.AsString();
}

Net::Family Family(std::span<const Value> A, std::size_t Index)
{
    if (A.size() <= Index)
        return Net::Family::IPv4;
    auto& Name = Text(A[Index]);
    if (Name == "ipv4")
        return Net::Family::IPv4;
    if (Name == "ipv6")
        return Net::Family::IPv6;
    throw std::invalid_argument("network family must be ipv4 or ipv6");
}

std::uint16_t Port(const Value& Input, bool AllowZero = false)
{
    auto Number = Integer(Input, 65535, "port");
    if (Number == 0 && !AllowZero)
        throw std::invalid_argument("network destination port must be nonzero");
    return static_cast<std::uint16_t>(Number);
}

std::string_view Data(const Value& Input, char& SingleByte)
{
    if (Input.GetType() == ValueType::Byte)
    {
        SingleByte = static_cast<char>(Input.AsByte());
        return {&SingleByte, 1};
    }
    if (Input.GetType() == ValueType::String)
        return Input.AsString();
    if (const auto* Buffer = ByteBufferData(Input))
        return *Buffer;
    throw std::invalid_argument("network data must be byte, string or ByteBuffer");
}
class SocketObject;

// 模块级共享状态：持有网络运行时、并发/传输限额及注册了 OnReceive 回调的套接字轮询列表。
struct State
{
    explicit State(NetworkLimits Limits) : Limits(Limits)
    {
    }

    Net::Runtime Runtime;
    NetworkLimits Limits;
    std::size_t ActiveSockets = 0;
    std::vector<std::weak_ptr<SocketObject>> Readers;
    std::size_t NextReader = 0;
    std::shared_ptr<IdleRegistration> Service;
};
enum class Phase
{
    Created,
    Bound,
    Listening,
    Connecting,
    Connected,
    Closed
};

// 单个套接字的连接状态与句柄封装，析构时自动关闭并递减活跃计数。
struct Connection
{
    Connection(std::shared_ptr<State> Owner, Net::Family Version, bool Tcp)
        : Owner(std::move(Owner)), Version(Version), Tcp(Tcp)
    {
    }

    ~Connection()
    {
        Close();
    }

    void Adopt(Net::Handle Input)
    {
        Handle = Input;
        ++Owner->ActiveSockets;
    }

    void Close() noexcept
    {
        if (Handle != Net::Invalid)
        {
            Net::Close(Handle);
            Handle = Net::Invalid;
            --Owner->ActiveSockets;
        }
        Status = Phase::Closed;
    }

    std::shared_ptr<State> Owner;
    Net::Family Version;
    bool Tcp;
    Net::Handle Handle = Net::Invalid;
    Phase Status = Phase::Created;
    bool WriteClosed = false;
    bool ReadClosed = false;
    bool Receiving = false;
};

// 暴露给脚本的 Socket 原生实例，额外保存 GC 可见的接收回调与代际号（防止重入误清回调）。
class SocketObject final : public NativeClassInstance
{
public:
    SocketObject(NativeObjectType& Type, std::shared_ptr<Connection> Body)
        : NativeClassInstance(static_cast<NativeClassBase&>(Type)), Body(std::move(Body))
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    std::shared_ptr<Connection> Body;
    Value Callback;
    std::uint64_t Generation = 0;
};

class SocketType final : public NativeClassBase
{
public:
    using NativeClassBase::NativeClassBase;

    std::shared_ptr<Connection> Allocate(Net::Family Version, bool Tcp)
    {
        if (Shared->ActiveSockets >= Shared->Limits.MaxSockets)
            throw std::runtime_error("network socket limit exceeded");
        return std::make_shared<Connection>(Shared, Version, Tcp);
    }

    Value Wrap(std::shared_ptr<Connection> Body)
    {
        return Value::FromObject(CreateObject<SocketObject>(std::move(Body)));
    }

    SocketObject& GetObject(const Value& Input)
    {
        if (Input.GetType() != ValueType::Object || Input.IsScriptObject())
            throw std::invalid_argument("network expected socket");
        auto* Socket = dynamic_cast<SocketObject*>(Input.AsObject());
        if (!Socket || Socket->GetNativeObjectType() != this)
            throw std::invalid_argument("network expected socket from this module");
        return *Socket;
    }

    Connection& Get(const Value& Input, bool AllowClosed = false)
    {
        auto& Socket = GetObject(Input);
        if (!AllowClosed && Socket.Body->Status == Phase::Closed)
            throw std::invalid_argument("network socket is closed");
        return *Socket.Body;
    }

    std::shared_ptr<State> Shared;
};

void TcpConnected(const Connection& C)
{
    if (!C.Tcp || C.Status != Phase::Connected)
        throw std::invalid_argument("network expected connected TCP socket");
}

void Udp(const Connection& C)
{
    if (C.Tcp)
        throw std::invalid_argument("network expected UDP socket");
}

Value Record(Vm& Machine, std::initializer_list<std::pair<const char*, Value>> Fields)
{
    auto* Object = Machine.CreateScriptObject();
    for (const auto& [Name, Input] : Fields)
        Object->SetRaw(Value::String(Name), Input);
    return Value::FromScript(Object);
}

struct Datagram
{
    Value Data;
    Net::Address From;
};

void ClearCallback(SocketObject& Socket)
{
    Socket.Body->Receiving = false;
    Socket.Callback = {};
    Socket.RemoveGcVisibleMember("receiveCallback");
    ++Socket.Generation;
}

// 轮询一个已注册 OnReceive 回调的套接字并派发 data/eof/error 事件（轮转顺序保证公平性）。
Value DispatchOne(Vm& Machine, const std::shared_ptr<State>& Shared, const ByteBufferLibrary& Buffers)
{
    auto& Readers = Shared->Readers;
    if (Readers.empty())
        return Value::Bool(false);
    Shared->NextReader %= Readers.size();
    std::rotate(Readers.begin(), Readers.begin() + Shared->NextReader, Readers.end());
    std::erase_if(Readers,
                  [](const auto& Entry)
                  {
                      auto Socket = Entry.lock();
                      return !Socket || !Socket->Body->Receiving;
                  });
    Shared->NextReader = 0;
    auto Count = Readers.size();
    for (std::size_t I = 0; I < Count; ++I)
    {
        auto Socket = Readers[Shared->NextReader++].lock();
        if (!Socket || !Socket->Body->Receiving)
            continue;
        auto& C = *Socket->Body;
        Value Callback = Socket->Callback;
        auto CallbackRoot = Machine.AddToRoot(Callback);
        auto Generation = Socket->Generation;
        std::string Kind = "data";
        std::string Bytes;
        Net::Address From;
        Value Failure;
        try
        {
            if (C.Tcp)
            {
                Bytes.resize(std::min<std::size_t>(65536, Shared->Limits.MaxTransferBytes));
                auto Read = Net::Receive(C.Handle, Bytes.data(), Bytes.size());
                if (Read < 0)
                    continue;
                Bytes.resize(static_cast<std::size_t>(Read));
                if (Read == 0)
                {
                    Kind = "eof";
                    C.ReadClosed = true;
                }
            }
            else
            {
                auto Limit = std::min<std::size_t>(65507, Shared->Limits.MaxTransferBytes);
                Bytes.resize(Limit + 1);
                auto Packet = Net::ReceiveFrom(C.Handle, Bytes.data(), Bytes.size());
                if (Packet.Count < 0)
                    continue;
                if (Packet.Truncated || static_cast<std::size_t>(Packet.Count) > Limit)
                    throw std::runtime_error("network datagram exceeds receive limit; datagram discarded");
                Bytes.resize(static_cast<std::size_t>(Packet.Count));
                From = std::move(Packet.From);
            }
        }
        catch (const std::runtime_error& ErrorValue)
        {
            Kind = "error";
            Failure = Value::Error(ErrorValue.what());
            if (C.Tcp)
                C.Close();
        }
        if (Kind != "data")
            ClearCallback(*Socket);
        auto Event = Record(Machine, {{"Kind", Value::String(Kind)}, {"Socket", Value::FromObject(Socket)}});
        auto EventRoot = Machine.AddToRoot(Event);
        if (Kind == "data")
        {
            Event.AsScriptObject()->SetRaw(Value::String("Data"), Buffers.Create(std::move(Bytes)));
            if (!C.Tcp)
            {
                Event.AsScriptObject()->SetRaw(Value::String("Address"), Value::String(From.Host));
                Event.AsScriptObject()->SetRaw(Value::String("Port"), Value::Number(From.Port));
            }
        }
        else if (Kind == "error")
            Event.AsScriptObject()->SetRaw(Value::String("Error"), Failure);
        Value Result;
        try
        {
            Result = Machine.Call(Callback, {Event});
        }
        catch (...)
        {
            if (Socket->Generation == Generation)
                ClearCallback(*Socket);
            throw;
        }
        if (Result.IsError())
        {
            if (Socket->Generation == Generation)
                ClearCallback(*Socket);
            return Result;
        }
        return Value::Bool(true);
    }
    return Value::Bool(false);
}
} // namespace

void InitNetwork(Vm& Machine, NetworkLimits Limits)
{
    if (!Limits.MaxSockets || Limits.MaxSockets > 65536 || !Limits.MaxTransferBytes ||
        Limits.MaxTransferBytes > 16 * 1024 * 1024)
        throw std::invalid_argument("network invalid resource limits");
    auto& Sockets = static_cast<SocketType&>(*Machine.FindNativeObjectType({NetworkModuleGuid, "Socket"}));
    Sockets.Shared = std::make_shared<State>(Limits);
}

// 导出 network 模块的 PollResult/Endpoint/Datagram/Socket 类型及 TCP/UDP、轮询、DNS 解析函数。
void ExportNetwork(NativeRegistry& Registry)
{
    using T = NativeValueType;
    auto PollResult = Registry.Class<Net::Ready>("PollResult");
    PollResult.Property("Readable", T::Bool, [](const Net::Ready& R) { return Value::Bool(R.Readable); });
    PollResult.Property("Writable", T::Bool, [](const Net::Ready& R) { return Value::Bool(R.Writable); });
    PollResult.Property("TimedOut", T::Bool,
                        [](const Net::Ready& R) { return Value::Bool(!R.Readable && !R.Writable); });
    auto Endpoint = Registry.Class<Net::Address>("Endpoint");
    Endpoint.Property("Address", T::String, [](const Net::Address& A) { return Value::String(A.Host); });
    Endpoint.Property("Port", T::Number, [](const Net::Address& A) { return Value::Number(A.Port); });
    auto PacketType = Registry.Class<Datagram>("Datagram");
    PacketType.Property("Address", T::String, [](const Datagram& D) { return Value::String(D.From.Host); });
    PacketType.Property("Port", T::Number, [](const Datagram& D) { return Value::Number(D.From.Port); });
    PacketType.Property("Data", T::Buffer, [](const Datagram& D) { return D.Data; });
    auto Socket = Registry.ResourceClass<SocketType>("Socket");
    auto Create = [](NativeCallFrame& Frame, bool Tcp)
    {
        auto A = Frame.Arguments();
        auto& Sockets = static_cast<SocketType&>(*Frame.Machine().FindNativeObjectType({NetworkModuleGuid, "Socket"}));
        Arity(A, 0, 1);
        auto Body = Sockets.Allocate(Family(A, 0), Tcp);
        Body->Adopt(Net::Open(Body->Version, Tcp));
        return Sockets.Wrap(std::move(Body));
    };
    Registry.Function("CreateTcp", {Socket, {{"family", T::String, Value::String("ipv4")}}},
                      [Create](NativeCallFrame& Frame) { return Create(Frame, true); });
    Registry.Function("CreateUdp", {Socket, {{"family", T::String, Value::String("ipv4")}}},
                      [Create](NativeCallFrame& Frame) { return Create(Frame, false); });
    Registry.Function("Bind", {T::Void, {{"socket", Socket}, {"address", T::String}, {"port", T::Number}}},
                      [](NativeCallFrame& Frame)
                      {
                          auto A = Frame.Arguments();
                          auto& Sockets = static_cast<SocketType&>(
                              *Frame.Machine().FindNativeObjectType({NetworkModuleGuid, "Socket"}));
                          Arity(A, 3, 3);
                          auto& C = Sockets.Get(A[0]);
                          if (C.Status != Phase::Created)
                              return Value::Error("network Bind requires a new socket");
                          Net::Bind(C.Handle, C.Version, Text(A[1]), Port(A[2], true));
                          C.Status = Phase::Bound;
                          return Value{};
                      });
    Registry.Function("Listen", {T::Void, {{"socket", Socket}, {"backlog", T::Number, Value::Number(16)}}},
                      [](NativeCallFrame& Frame)
                      {
                          auto A = Frame.Arguments();
                          auto& Sockets = static_cast<SocketType&>(
                              *Frame.Machine().FindNativeObjectType({NetworkModuleGuid, "Socket"}));
                          Arity(A, 1, 2);
                          auto& C = Sockets.Get(A[0]);
                          if (!C.Tcp || C.Status != Phase::Bound)
                              return Value::Error("network Listen requires a bound TCP socket");
                          auto Backlog = A.size() == 2 ? Integer(A[1], 1024, "backlog") : 16;
                          if (Backlog == 0)
                              return Value::Error("network backlog must be positive");
                          Net::Listen(C.Handle, static_cast<int>(Backlog));
                          C.Status = Phase::Listening;
                          return Value{};
                      });
    Registry.Function("Connect", {T::Bool, {{"socket", Socket}, {"address", T::String}, {"port", T::Number}}},
                      [](NativeCallFrame& Frame)
                      {
                          auto A = Frame.Arguments();
                          auto& Sockets = static_cast<SocketType&>(
                              *Frame.Machine().FindNativeObjectType({NetworkModuleGuid, "Socket"}));
                          Arity(A, 3, 3);
                          auto& C = Sockets.Get(A[0]);
                          if (!C.Tcp || (C.Status != Phase::Created && C.Status != Phase::Bound))
                              return Value::Error("network Connect requires a new or bound TCP socket");
                          const auto& Host = Text(A[1]);
                          auto Destination = Port(A[2]);
                          try
                          {
                              bool Done = Net::Connect(C.Handle, C.Version, Host, Destination);
                              C.Status = Done ? Phase::Connected : Phase::Connecting;
                              return Value::Bool(Done);
                          }
                          catch (const std::runtime_error&)
                          {
                              C.Close();
                              throw;
                          }
                      });
    Registry.Function("FinishConnect", {T::Bool, {{"socket", Socket}}},
                      [](NativeCallFrame& Frame)
                      {
                          auto A = Frame.Arguments();
                          auto& Sockets = static_cast<SocketType&>(
                              *Frame.Machine().FindNativeObjectType({NetworkModuleGuid, "Socket"}));
                          Arity(A, 1, 1);
                          auto& C = Sockets.Get(A[0]);
                          if (!C.Tcp)
                              return Value::Error("network FinishConnect requires TCP");
                          if (C.Status == Phase::Connected)
                              return Value::Bool(true);
                          if (C.Status != Phase::Connecting)
                              return Value::Error("network no connection is pending");
                          try
                          {
                              bool Done = Net::FinishConnect(C.Handle);
                              if (Done)
                                  C.Status = Phase::Connected;
                              return Value::Bool(Done);
                          }
                          catch (const std::runtime_error&)
                          {
                              C.Close();
                              throw;
                          }
                      });
    Registry.Function("Accept", {Socket, {{"socket", Socket}}},
                      [](NativeCallFrame& Frame)
                      {
                          auto A = Frame.Arguments();
                          auto& Sockets = static_cast<SocketType&>(
                              *Frame.Machine().FindNativeObjectType({NetworkModuleGuid, "Socket"}));
                          Arity(A, 1, 1);
                          auto& C = Sockets.Get(A[0]);
                          if (C.Status != Phase::Listening)
                              return Value::Error("network Accept requires a listener");
                          auto Body = Sockets.Allocate(C.Version, true);
                          auto Accepted = Net::Accept(C.Handle);
                          if (Accepted == Net::Invalid)
                              return Value{};
                          Body->Adopt(Accepted);
                          Body->Status = Phase::Connected;
                          return Sockets.Wrap(std::move(Body));
                      });
    Registry.Function(
        "Poll",
        {PollResult.Key.Id,
         {{"socket", Socket}, {"read", T::Bool}, {"write", T::Bool}, {"timeoutMs", T::Number, Value::Number(0)}}},
        [Key = PollResult.Key](NativeCallFrame& Frame)
        {
            auto A = Frame.Arguments();
            auto& Machine = Frame.Machine();
            auto& Sockets =
                static_cast<SocketType&>(*Frame.Machine().FindNativeObjectType({NetworkModuleGuid, "Socket"}));
            Arity(A, 3, 4);
            auto& C = Sockets.Get(A[0]);
            if (A[1].GetType() != ValueType::Bool || A[2].GetType() != ValueType::Bool ||
                (!A[1].AsBool() && !A[2].AsBool()))
                return Value::Error("network Poll requires read/write booleans, at least one true");
            auto Timeout = A.size() == 4 ? Integer(A[3], 60000, "timeout milliseconds") : 0;
            auto Ready = Net::Poll(C.Handle, A[1].AsBool(), A[2].AsBool(), static_cast<int>(Timeout));
            return Key.In(Machine).New(Ready);
        });
    Registry.Function("Send",
                      {T::Number,
                       {{"socket", Socket},
                        {"data", T::Dynamic},
                        {"offset", T::Number, Value::Number(0)},
                        {"count", T::Number, Value{}}}},
                      [](NativeCallFrame& Frame)
                      {
                          auto A = Frame.Arguments();
                          auto& Sockets = static_cast<SocketType&>(
                              *Frame.Machine().FindNativeObjectType({NetworkModuleGuid, "Socket"}));
                          Arity(A, 2, 4);
                          auto& C = Sockets.Get(A[0]);
                          TcpConnected(C);
                          if (C.WriteClosed)
                              return Value::Error("network write side is closed");
                          char Single = 0;
                          auto Bytes = Data(A[1], Single);
                          auto Offset = A.size() > 2 ? Integer(A[2], Bytes.size(), "send offset") : 0;
                          auto Count = A.size() > 3 && A[3].GetType() != ValueType::Null
                                           ? Integer(A[3], Bytes.size() - Offset, "send count")
                                           : Bytes.size() - Offset;
                          if (Count > C.Owner->Limits.MaxTransferBytes)
                              return Value::Error("network transfer limit exceeded");
                          if (Count == 0)
                              return Value::Number(0);
                          try
                          {
                              auto Written = Net::Send(C.Handle, Bytes.substr(Offset, Count));
                              if (Written < 0)
                                  return Value::Number(-1);
                              return Value::Number(static_cast<double>(Written));
                          }
                          catch (const std::runtime_error&)
                          {
                              C.Close();
                              throw;
                          }
                      });
    Registry.Function("Receive", {T::Buffer, {{"socket", Socket}, {"maxBytes", T::Number, Value::Number(65536)}}},
                      [](NativeCallFrame& Frame)
                      {
                          auto A = Frame.Arguments();
                          auto& Sockets = static_cast<SocketType&>(
                              *Frame.Machine().FindNativeObjectType({NetworkModuleGuid, "Socket"}));
                          ByteBufferLibrary Buffers(Frame.Machine());
                          Arity(A, 1, 2);
                          auto& C = Sockets.Get(A[0]);
                          TcpConnected(C);
                          if (C.Receiving)
                              return Value::Error("network receive callback owns this socket");
                          if (C.ReadClosed)
                              return Buffers.Create("");
                          auto Count = A.size() == 2 ? Integer(A[1], C.Owner->Limits.MaxTransferBytes, "receive count")
                                                     : std::min<std::size_t>(65536, C.Owner->Limits.MaxTransferBytes);
                          if (Count == 0)
                              return Value::Error("network TCP receive count must be positive");
                          std::string Bytes(Count, '\0');
                          std::ptrdiff_t Read;
                          try
                          {
                              Read = Net::Receive(C.Handle, Bytes.data(), Bytes.size());
                          }
                          catch (const std::runtime_error&)
                          {
                              C.Close();
                              throw;
                          }
                          if (Read < 0)
                              return Value{};
                          if (Read == 0)
                          {
                              C.ReadClosed = true;
                              return Buffers.Create("");
                          }
                          Bytes.resize(static_cast<std::size_t>(Read));
                          return Buffers.Create(std::move(Bytes));
                      });
    Registry.Function(
        "SendTo", {T::Number, {{"socket", Socket}, {"data", T::Dynamic}, {"address", T::String}, {"port", T::Number}}},
        [](NativeCallFrame& Frame)
        {
            auto A = Frame.Arguments();
            auto& Sockets =
                static_cast<SocketType&>(*Frame.Machine().FindNativeObjectType({NetworkModuleGuid, "Socket"}));
            Arity(A, 4, 4);
            auto& C = Sockets.Get(A[0]);
            Udp(C);
            char Single = 0;
            auto Bytes = Data(A[1], Single);
            if (Bytes.size() > std::min<std::size_t>(65507, C.Owner->Limits.MaxTransferBytes))
                return Value::Error("network UDP payload limit exceeded");
            auto Written = Net::SendTo(C.Handle, C.Version, Bytes, Text(A[2]), Port(A[3]));
            if (Written < 0)
                return Value::Number(-1);
            if (static_cast<std::size_t>(Written) != Bytes.size())
                return Value::Error("network incomplete datagram send");
            return Value::Number(static_cast<double>(Written));
        });
    Registry.Function(
        "ReceiveFrom", {PacketType.Key.Id, {{"socket", Socket}, {"maxBytes", T::Number, Value::Number(65507)}}},
        [Key = PacketType.Key](NativeCallFrame& Frame)
        {
            auto A = Frame.Arguments();
            auto& Machine = Frame.Machine();
            auto& Sockets =
                static_cast<SocketType&>(*Frame.Machine().FindNativeObjectType({NetworkModuleGuid, "Socket"}));
            ByteBufferLibrary Buffers(Frame.Machine());
            Arity(A, 1, 2);
            auto& C = Sockets.Get(A[0]);
            Udp(C);
            if (C.Receiving)
                return Value::Error("network receive callback owns this socket");
            auto Limit = std::min<std::size_t>(65507, C.Owner->Limits.MaxTransferBytes);
            auto Count = A.size() == 2 ? Integer(A[1], Limit, "datagram receive count") : Limit;
            // 多分配 1 字节以区分合法的 0 字节数据报与超长溢出，并在超过上限时直接丢弃而不暴露截断前缀。
            std::string Bytes(Count + 1, '\0');
            auto Packet = Net::ReceiveFrom(C.Handle, Bytes.data(), Bytes.size());
            if (Packet.Count < 0)
                return Value{};
            if (Packet.Truncated || static_cast<std::size_t>(Packet.Count) > Count)
                return Value::Error("network datagram exceeds receive limit; datagram discarded");
            Bytes.resize(static_cast<std::size_t>(Packet.Count));
            return Key.In(Machine).New(Datagram{Buffers.Create(std::move(Bytes)), std::move(Packet.From)});
        });
    Registry.Function("ShutdownWrite", {T::Void, {{"socket", Socket}}},
                      [](NativeCallFrame& Frame)
                      {
                          auto A = Frame.Arguments();
                          auto& Sockets = static_cast<SocketType&>(
                              *Frame.Machine().FindNativeObjectType({NetworkModuleGuid, "Socket"}));
                          Arity(A, 1, 1);
                          auto& C = Sockets.Get(A[0]);
                          TcpConnected(C);
                          if (!C.WriteClosed)
                          {
                              Net::ShutdownWrite(C.Handle);
                              C.WriteClosed = true;
                          }
                          return Value{};
                      });
    Registry.Function("OnReceive", {T::Void, {{"socket", Socket}, {"callback", T::Dynamic}}},
                      [](NativeCallFrame& Frame)
                      {
                          auto A = Frame.Arguments();
                          auto& Machine = Frame.Machine();
                          auto& Sockets = static_cast<SocketType&>(
                              *Frame.Machine().FindNativeObjectType({NetworkModuleGuid, "Socket"}));
                          auto Shared = Sockets.Shared;
                          ByteBufferLibrary Buffers(Frame.Machine());
                          Arity(A, 2, 2);
                          auto& Socket = Sockets.GetObject(A[0]);
                          if (A[1].GetType() == ValueType::Null)
                          {
                              ClearCallback(Socket);
                              return Value{};
                          }
                          auto& C = Sockets.Get(A[0]);
                          if (C.Tcp)
                              TcpConnected(C);
                          if ((!C.Tcp && C.Status != Phase::Bound) || C.ReadClosed)
                              return Value::Error("network receiver requires bound UDP or readable TCP");
                          if (!Machine.IsCallable(A[1]))
                              return Value::Error("network receiver must be callable");
                          if (!Shared->Service)
                          {
                              Shared->Service = Machine.RegisterIdleHook(
                                  [Weak = std::weak_ptr<State>(Shared), &Machine, Buffers](double)
                                  {
                                      auto Owner = Weak.lock();
                                      return Owner ? DispatchOne(Machine, Owner, Buffers) : Value::Bool(false);
                                  });
                          }
                          if (!C.Receiving)
                          {
                              // 重新注册活跃套接字前清理失效或重复的弱引用表项。
                              std::erase_if(Shared->Readers,
                                            [&Socket](const auto& Entry)
                                            {
                                                auto Existing = Entry.lock();
                                                return !Existing || Existing.get() == &Socket;
                                            });
                              Shared->Readers.push_back(std::static_pointer_cast<SocketObject>(A[0].AsNativeObject()));
                          }
                          Socket.SetGcVisibleMember("receiveCallback", A[1]);
                          Socket.Callback = A[1];
                          C.Receiving = true;
                          ++Socket.Generation;
                          return Value{};
                      });
    Registry.Function("Close", {T::Void, {{"socket", Socket}}},
                      [](NativeCallFrame& Frame)
                      {
                          auto A = Frame.Arguments();
                          auto& Sockets = static_cast<SocketType&>(
                              *Frame.Machine().FindNativeObjectType({NetworkModuleGuid, "Socket"}));
                          Arity(A, 1, 1);
                          auto& Socket = Sockets.GetObject(A[0]);
                          ClearCallback(Socket);
                          Socket.Body->Close();
                          return Value{};
                      });
    Registry.Function("LocalAddress", {Endpoint.Key.Id, {{"socket", Socket}}},
                      [Key = Endpoint.Key](NativeCallFrame& Frame)
                      {
                          auto A = Frame.Arguments();
                          auto& Machine = Frame.Machine();
                          auto& Sockets = static_cast<SocketType&>(
                              *Frame.Machine().FindNativeObjectType({NetworkModuleGuid, "Socket"}));
                          Arity(A, 1, 1);
                          return Key.In(Machine).New(Net::LocalAddress(Sockets.Get(A[0]).Handle));
                      });
    Registry.Function("PeerAddress", {Endpoint.Key.Id, {{"socket", Socket}}},
                      [Key = Endpoint.Key](NativeCallFrame& Frame)
                      {
                          auto A = Frame.Arguments();
                          auto& Machine = Frame.Machine();
                          auto& Sockets = static_cast<SocketType&>(
                              *Frame.Machine().FindNativeObjectType({NetworkModuleGuid, "Socket"}));
                          Arity(A, 1, 1);
                          auto& C = Sockets.Get(A[0]);
                          TcpConnected(C);
                          return Key.In(Machine).New(Net::PeerAddress(C.Handle));
                      });
    Registry.Function("Resolve", {T::String, {{"host", T::String}, {"family", T::String, Value::String("ipv4")}}},
                      [](NativeCallFrame& Frame)
                      {
                          auto A = Frame.Arguments();
                          auto& Sockets = static_cast<SocketType&>(
                              *Frame.Machine().FindNativeObjectType({NetworkModuleGuid, "Socket"}));
                          auto Shared = Sockets.Shared;
                          Arity(A, 1, 2);
                          return Value::String(Net::Resolve(Text(A[0]), Family(A, 1)));
                      });
    Registry.Function("Buffer", {T::Buffer, {}, NativeParameter{"parts", T::Dynamic}},
                      [](NativeCallFrame& Frame)
                      {
                          auto A = Frame.Arguments();
                          auto& Sockets = static_cast<SocketType&>(
                              *Frame.Machine().FindNativeObjectType({NetworkModuleGuid, "Socket"}));
                          auto Shared = Sockets.Shared;
                          ByteBufferLibrary Buffers(Frame.Machine());
                          std::string Bytes;
                          for (const auto& Item : A)
                          {
                              char Single = 0;
                              auto Part = Data(Item, Single);
                              if (Part.size() > Shared->Limits.MaxTransferBytes - Bytes.size())
                                  return Value::Error("network buffer limit exceeded");
                              Bytes.append(Part);
                          }
                          return Buffers.Create(std::move(Bytes));
                      });
}

NetworkLibrary::NetworkLibrary(Vm& Machine, NetworkLimits Limits)
{
    NativeRegistry Registry(NetworkModuleGuid, "network");
    ExportNetwork(Registry);
    ModuleObject = Registry.Install(Machine).AsNativeObject();
    InitNetwork(Machine, Limits);
}

NetworkLibrary::~NetworkLibrary() = default;

Value NetworkLibrary::GetModule() const
{
    return Value::FromObject(ModuleObject);
}
} // namespace Feather
