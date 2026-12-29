// Feather CLI 外部源码加载器实现：解析 feather.loaders.json 并通过零依赖 HTTP/1.1 POST + JSON 与外部服务通信。
#include "ExternalLoader.h"
#include "Support.h"

#include <Feather/FileModulePath.hpp>
#include <Feather/Protocol/Json.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

namespace Feather::Cli
{
namespace
{

using Protocol::EncodeJson;
using Protocol::Find;
using Protocol::Json;
using Protocol::ParseJson;

#ifdef _WIN32
using SocketHandle = SOCKET;
constexpr SocketHandle InvalidSocket = INVALID_SOCKET;

void CloseSocket(SocketHandle Handle) noexcept
{
    if (Handle != InvalidSocket)
        closesocket(Handle);
}

void EnsureSocketsInitialized()
{
    static std::once_flag Once;
    static int InitResult = 0;
    std::call_once(Once,
                   []
                   {
                       WSADATA Data{};
                       InitResult = WSAStartup(MAKEWORD(2, 2), &Data);
                   });
    if (InitResult != 0)
        throw std::runtime_error("external loader: Winsock initialization failed (" + std::to_string(InitResult) + ")");
}

void SetSocketTimeoutMs(SocketHandle Handle, int Millis) noexcept
{
    DWORD Value = static_cast<DWORD>(Millis);
    setsockopt(Handle, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&Value), sizeof(Value));
    setsockopt(Handle, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&Value), sizeof(Value));
}
#else
using SocketHandle = int;
constexpr SocketHandle InvalidSocket = -1;

void CloseSocket(SocketHandle Handle) noexcept
{
    if (Handle != InvalidSocket)
        close(Handle);
}

void EnsureSocketsInitialized()
{
}

void SetSocketTimeoutMs(SocketHandle Handle, int Millis) noexcept
{
    timeval Tv{};
    Tv.tv_sec = Millis / 1000;
    Tv.tv_usec = (Millis % 1000) * 1000;
    setsockopt(Handle, SOL_SOCKET, SO_RCVTIMEO, &Tv, sizeof(Tv));
    setsockopt(Handle, SOL_SOCKET, SO_SNDTIMEO, &Tv, sizeof(Tv));
}
#endif

struct SocketGuard
{
    SocketHandle Handle = InvalidSocket;
    ~SocketGuard()
    {
        CloseSocket(Handle);
    }
};

std::string ToLowerAscii(std::string_view Text)
{
    std::string Result(Text);
    for (char& C : Result)
    {
        if (C >= 'A' && C <= 'Z')
            C = static_cast<char>(C - 'A' + 'a');
    }
    return Result;
}

bool IsBuiltinExtension(std::string_view LowerExt)
{
    return LowerExt == ".fe" || LowerExt == ".fbc" || LowerExt == ".fnc" || LowerExt == ".fdecl";
}

std::string GetEnvString(const char* Name)
{
#ifdef _WIN32
    char* Value = nullptr;
    std::size_t Len = 0;
    if (_dupenv_s(&Value, &Len, Name) != 0 || !Value)
        return {};
    std::string Out(Value);
    std::free(Value);
    return Out;
#else
    const char* Value = std::getenv(Name);
    return Value ? std::string(Value) : std::string{};
#endif
}

struct ParsedHttpUrl
{
    std::string Host;
    std::uint16_t Port = 80;
    std::string Target = "/";
};

ParsedHttpUrl ParseHttpUrl(std::string_view Url)
{
    constexpr std::string_view Prefix = "http://";
    if (!Url.starts_with(Prefix))
        throw std::runtime_error("external loader: only http:// URLs are supported (got: " + std::string(Url) + ")");
    auto Rest = Url.substr(Prefix.size());
    std::string_view Authority = Rest;
    std::string_view Target = "/";
    if (auto Slash = Rest.find('/'); Slash != std::string_view::npos)
    {
        Authority = Rest.substr(0, Slash);
        Target = Rest.substr(Slash);
    }
    if (Authority.empty())
        throw std::runtime_error("external loader: missing host in URL: " + std::string(Url));

    ParsedHttpUrl Parsed;
    Parsed.Target = std::string(Target);
    if (Authority.front() == '[')
    {
        auto Close = Authority.find(']');
        if (Close == std::string_view::npos)
            throw std::runtime_error("external loader: invalid IPv6 host in URL: " + std::string(Url));
        Parsed.Host = std::string(Authority.substr(1, Close - 1));
        auto After = Authority.substr(Close + 1);
        if (!After.empty())
        {
            if (After.front() != ':')
                throw std::runtime_error("external loader: invalid port in URL: " + std::string(Url));
            unsigned int Port = 0;
            auto R = std::from_chars(After.data() + 1, After.data() + After.size(), Port);
            if (R.ec != std::errc{} || R.ptr != After.data() + After.size() || Port == 0 || Port > 65535)
                throw std::runtime_error("external loader: invalid port in URL: " + std::string(Url));
            Parsed.Port = static_cast<std::uint16_t>(Port);
        }
    }
    else
    {
        auto Colon = Authority.rfind(':');
        if (Colon != std::string_view::npos)
        {
            Parsed.Host = std::string(Authority.substr(0, Colon));
            auto PortStr = Authority.substr(Colon + 1);
            unsigned int Port = 0;
            auto R = std::from_chars(PortStr.data(), PortStr.data() + PortStr.size(), Port);
            if (R.ec != std::errc{} || R.ptr != PortStr.data() + PortStr.size() || Port == 0 || Port > 65535)
                throw std::runtime_error("external loader: invalid port in URL: " + std::string(Url));
            Parsed.Port = static_cast<std::uint16_t>(Port);
        }
        else
        {
            Parsed.Host = std::string(Authority);
        }
    }
    if (Parsed.Host.empty())
        throw std::runtime_error("external loader: empty host in URL: " + std::string(Url));
    return Parsed;
}

std::string DecodeChunkedBody(std::string_view Raw)
{
    std::string Out;
    std::size_t Pos = 0;
    while (Pos < Raw.size())
    {
        auto LineEnd = Raw.find("\r\n", Pos);
        if (LineEnd == std::string_view::npos)
            break;
        auto SizePart = Raw.substr(Pos, LineEnd - Pos);
        if (auto Semi = SizePart.find(';'); Semi != std::string_view::npos)
            SizePart = SizePart.substr(0, Semi);
        while (!SizePart.empty() && (SizePart.front() == ' ' || SizePart.front() == '\t'))
            SizePart.remove_prefix(1);
        while (!SizePart.empty() && (SizePart.back() == ' ' || SizePart.back() == '\t'))
            SizePart.remove_suffix(1);
        std::size_t ChunkSize = 0;
        auto R = std::from_chars(SizePart.data(), SizePart.data() + SizePart.size(), ChunkSize, 16);
        if (R.ec != std::errc{})
            throw std::runtime_error("external loader: invalid chunked HTTP response");
        Pos = LineEnd + 2;
        if (ChunkSize == 0)
            break;
        if (Pos + ChunkSize > Raw.size())
            throw std::runtime_error("external loader: truncated chunked HTTP response");
        Out.append(Raw.substr(Pos, ChunkSize));
        Pos += ChunkSize;
        if (Pos + 2 <= Raw.size() && Raw.substr(Pos, 2) == "\r\n")
            Pos += 2;
    }
    return Out;
}

struct HttpResponse
{
    int StatusCode = 0;
    std::string Body;
};

HttpResponse SendHttpPostJson(const ParsedHttpUrl& Url, std::string_view JsonBody)
{
    EnsureSocketsInitialized();
    addrinfo Hints{};
    Hints.ai_family = AF_UNSPEC;
    Hints.ai_socktype = SOCK_STREAM;
    Hints.ai_protocol = IPPROTO_TCP;
    addrinfo* Addrs = nullptr;
    auto PortStr = std::to_string(Url.Port);
    if (getaddrinfo(Url.Host.c_str(), PortStr.c_str(), &Hints, &Addrs) != 0)
        throw std::runtime_error("external loader: cannot resolve host " + Url.Host);

    SocketGuard Sock;
    for (auto* Cur = Addrs; Cur != nullptr; Cur = Cur->ai_next)
    {
        auto Handle = socket(Cur->ai_family, Cur->ai_socktype, Cur->ai_protocol);
        if (Handle == InvalidSocket)
            continue;
        SetSocketTimeoutMs(Handle, 15000);
        if (connect(Handle, Cur->ai_addr, static_cast<int>(Cur->ai_addrlen)) == 0)
        {
            Sock.Handle = Handle;
            break;
        }
        CloseSocket(Handle);
    }
    freeaddrinfo(Addrs);

    if (Sock.Handle == InvalidSocket)
        throw std::runtime_error("external loader: cannot connect to http://" + Url.Host + ":" + PortStr + Url.Target);

    std::string Request;
    Request.reserve(JsonBody.size() + 256);
    Request += "POST ";
    Request += Url.Target;
    Request += " HTTP/1.1\r\nHost: ";
    Request += Url.Host;
    Request += ":";
    Request += PortStr;
    Request += "\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: ";
    Request += std::to_string(JsonBody.size());
    Request += "\r\nConnection: close\r\n\r\n";
    Request += JsonBody;

    std::size_t Sent = 0;
    while (Sent < Request.size())
    {
        int Chunk = send(Sock.Handle, Request.data() + Sent, static_cast<int>(Request.size() - Sent), 0);
        if (Chunk <= 0)
            throw std::runtime_error("external loader: failed to send HTTP request");
        Sent += static_cast<std::size_t>(Chunk);
    }

    std::string RawResponse;
    char Buffer[8192];
    while (true)
    {
        int Got = recv(Sock.Handle, Buffer, sizeof(Buffer), 0);
        if (Got > 0)
        {
            RawResponse.append(Buffer, static_cast<std::size_t>(Got));
            if (RawResponse.size() > MaxFileBytes)
                throw std::runtime_error("external loader: HTTP response exceeds 64 MiB limit");
        }
        else if (Got == 0)
        {
            break;
        }
        else
        {
            if (!RawResponse.empty())
                break;
            throw std::runtime_error("external loader: failed to read HTTP response");
        }
    }

    auto HeaderEnd = RawResponse.find("\r\n\r\n");
    if (HeaderEnd == std::string::npos)
        throw std::runtime_error("external loader: malformed HTTP response (missing header terminator)");

    std::string_view HeaderBlock(RawResponse.data(), HeaderEnd);
    std::string_view BodyBlock(RawResponse.data() + HeaderEnd + 4, RawResponse.size() - HeaderEnd - 4);

    auto FirstLineEnd = HeaderBlock.find("\r\n");
    auto StatusLine = FirstLineEnd == std::string_view::npos ? HeaderBlock : HeaderBlock.substr(0, FirstLineEnd);
    auto Space1 = StatusLine.find(' ');
    if (Space1 == std::string_view::npos)
        throw std::runtime_error("external loader: malformed HTTP status line");
    auto AfterSpace1 = StatusLine.substr(Space1 + 1);
    while (!AfterSpace1.empty() && AfterSpace1.front() == ' ')
        AfterSpace1.remove_prefix(1);
    int StatusCode = 0;
    auto R = std::from_chars(AfterSpace1.data(), AfterSpace1.data() + AfterSpace1.size(), StatusCode);
    if (R.ec != std::errc{})
        throw std::runtime_error("external loader: invalid HTTP status code");

    bool IsChunked = false;
    std::optional<std::size_t> ContentLength;
    std::size_t Pos = FirstLineEnd == std::string_view::npos ? HeaderBlock.size() : FirstLineEnd + 2;
    while (Pos < HeaderBlock.size())
    {
        auto Next = HeaderBlock.find("\r\n", Pos);
        auto Line = Next == std::string_view::npos ? HeaderBlock.substr(Pos) : HeaderBlock.substr(Pos, Next - Pos);
        Pos = Next == std::string_view::npos ? HeaderBlock.size() : Next + 2;
        auto Colon = Line.find(':');
        if (Colon == std::string_view::npos)
            continue;
        auto Key = ToLowerAscii(Line.substr(0, Colon));
        auto Val = Line.substr(Colon + 1);
        while (!Val.empty() && (Val.front() == ' ' || Val.front() == '\t'))
            Val.remove_prefix(1);
        while (!Val.empty() && (Val.back() == ' ' || Val.back() == '\t'))
            Val.remove_suffix(1);
        if (Key == "transfer-encoding" && ToLowerAscii(Val).find("chunked") != std::string::npos)
            IsChunked = true;
        else if (Key == "content-length")
        {
            std::size_t Len = 0;
            auto Lr = std::from_chars(Val.data(), Val.data() + Val.size(), Len);
            if (Lr.ec == std::errc{})
                ContentLength = Len;
        }
    }

    HttpResponse Response;
    Response.StatusCode = StatusCode;
    if (IsChunked)
        Response.Body = DecodeChunkedBody(BodyBlock);
    else if (ContentLength && BodyBlock.size() >= *ContentLength)
        Response.Body = std::string(BodyBlock.substr(0, *ContentLength));
    else
        Response.Body = std::string(BodyBlock);
    return Response;
}

std::optional<std::string> ExtractLoaderUrlFromEntry(const Json& Entry)
{
    if (Entry.IsString())
        return Entry.String();
    if (Entry.IsObject())
    {
        if (const auto* Url = Find(Entry.Members(), "url"); Url && Url->IsString())
            return Url->String();
    }
    return std::nullopt;
}

} // namespace

std::optional<ExternalLoaderConfig> FindExternalLoader(const std::filesystem::path& Path)
{
    auto ExtStr = PathText(Path.extension());
    if (ExtStr.empty())
        return std::nullopt;
    auto LowerExt = ToLowerAscii(ExtStr);
    if (IsBuiltinExtension(LowerExt))
        return std::nullopt;

    std::error_code Ec;
    auto BaseDir = std::filesystem::weakly_canonical(Path, Ec).parent_path();
    if (Ec || BaseDir.empty())
        BaseDir = Path.parent_path();

    // 1. 优先检查环境变量 FEATHER_LOADER_URL（支持 "http://..." 全局回退或 ".fgraph=http://...;.other=http://..." 映射）
    if (auto EnvUrl = GetEnvString("FEATHER_LOADER_URL"); !EnvUrl.empty())
    {
        if (EnvUrl.starts_with("http://"))
            return ExternalLoaderConfig{EnvUrl, BaseDir};
        std::size_t Start = 0;
        while (Start < EnvUrl.size())
        {
            auto Semi = EnvUrl.find(';', Start);
            auto Item = Semi == std::string::npos ? std::string_view(EnvUrl).substr(Start)
                                                  : std::string_view(EnvUrl).substr(Start, Semi - Start);
            Start = Semi == std::string::npos ? EnvUrl.size() : Semi + 1;
            auto Eq = Item.find('=');
            if (Eq == std::string_view::npos)
                continue;
            auto Key = ToLowerAscii(Item.substr(0, Eq));
            auto Val = Item.substr(Eq + 1);
            if ((Key == LowerExt || ("." + Key) == LowerExt) && !Val.empty())
                return ExternalLoaderConfig{std::string(Val), BaseDir};
        }
    }

    // 2. 沿目录树向上查找最近的 feather.loaders.json
    auto Cur = BaseDir;
    while (!Cur.empty())
    {
        auto ConfigPath = Cur / "feather.loaders.json";
        Ec.clear();
        if (std::filesystem::is_regular_file(ConfigPath, Ec) && !Ec)
        {
            auto Doc = ParseJson(ReadSource(ConfigPath));
            if (Doc.IsObject())
            {
                const auto* Loaders = Find(Doc.Members(), "loaders");
                if (Loaders && Loaders->IsObject())
                {
                    for (const auto& [Key, Val] : Loaders->Members())
                    {
                        auto LowerKey = ToLowerAscii(Key);
                        if (LowerKey == LowerExt || ("." + LowerKey) == LowerExt)
                        {
                            if (auto Url = ExtractLoaderUrlFromEntry(Val); Url && !Url->empty())
                                return ExternalLoaderConfig{*Url, Cur};
                        }
                    }
                }
            }
        }
        auto Parent = Cur.parent_path();
        if (Parent == Cur)
            break;
        Cur = std::move(Parent);
    }
    return std::nullopt;
}

bool HasExternalLoader(const std::filesystem::path& Path)
{
    return FindExternalLoader(Path).has_value();
}

ExternalLoadResult LoadExternalSource(const ExternalLoaderConfig& Config, const std::filesystem::path& FilePath,
                                      std::string_view Mode, std::string_view Specifier,
                                      std::optional<std::string_view> Content)
{
    auto Url = ParseHttpUrl(Config.Url);
    std::error_code Ec;
    auto Canonical = std::filesystem::weakly_canonical(FilePath, Ec);
    auto FileText = PathText(Ec ? FilePath : Canonical);

    Json::Object Payload;
    Payload["file"] = FileText;
    Payload["root"] = PathText(Config.RootDirectory);
    Payload["specifier"] = std::string(Specifier);
    Payload["mode"] = std::string(Mode);
    if (Content)
        Payload["content"] = std::string(*Content);
    else
        Payload["content"] = nullptr;

    auto Body = EncodeJson(Json(std::move(Payload)));
    auto Http = SendHttpPostJson(Url, Body);

    Json Parsed;
    try
    {
        Parsed = ParseJson(Http.Body);
    }
    catch (const std::exception&)
    {
        if (Http.StatusCode >= 400)
            throw std::runtime_error("external loader HTTP " + std::to_string(Http.StatusCode) + ": " + Http.Body);
        throw std::runtime_error("external loader returned invalid JSON");
    }

    if (!Parsed.IsObject())
        throw std::runtime_error("external loader response must be a JSON object");

    const auto& Obj = Parsed.Members();
    const auto* OkVal = Find(Obj, "ok");
    const auto* ErrVal = Find(Obj, "error");
    if (Http.StatusCode >= 400 || (OkVal && OkVal->IsBool() && !OkVal->Bool()))
    {
        if (ErrVal && ErrVal->IsString() && !ErrVal->String().empty())
            throw std::runtime_error("external loader error: " + ErrVal->String());
        throw std::runtime_error("external loader failed with HTTP " + std::to_string(Http.StatusCode));
    }

    const auto* CodeVal = Find(Obj, "code");
    if (!CodeVal || !CodeVal->IsString())
        throw std::runtime_error("external loader response missing string 'code' field");

    ExternalLoadResult Result;
    Result.Code = CodeVal->String();
    if (const auto* Sm = Find(Obj, "sourceMap"); Sm && Sm->IsObject())
    {
        for (const auto& [K, V] : Sm->Members())
        {
            if (V.IsString())
                Result.SourceMap.emplace(K, V.String());
        }
    }
    return Result;
}

std::optional<ExternalLoadResult> TryLoadExternalSource(const std::filesystem::path& FilePath, std::string_view Mode,
                                                        std::string_view Specifier,
                                                        std::optional<std::string_view> Content)
{
    auto Config = FindExternalLoader(FilePath);
    if (!Config)
        return std::nullopt;
    return LoadExternalSource(*Config, FilePath, Mode, Specifier, Content);
}

} // namespace Feather::Cli
