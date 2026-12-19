// `featherdbg` 交互式调试客户端入口：通过 TCP 连接 `feather debug` 宿主，以命令行交互方式收发 JSON 调试协议消息。
#include "Socket.h"
#include <Feather/Protocol/Json.h>

#include <atomic>
#include <charconv>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>

namespace
{

using Feather::Protocol::EncodeJson;
using Feather::Protocol::Find;
using Feather::Protocol::Integer;
using Feather::Protocol::Json;

constexpr std::size_t MaxDebugMessageBytes = 1024 * 1024;

void PrintHelp()
{
    std::cout << "commands:\n"
                 "  run                         start the waiting program\n"
                 "  break <line> [module]       set a source breakpoint\n"
                 "  breakif <line> <expression> set a conditional root breakpoint\n"
                 "  delete <breakpoint-id>      remove a breakpoint\n"
                 "  errors on | off             pause on Error results\n"
                 "  continue | c                resume execution\n"
                 "  pause                       pause at the next safe point\n"
                 "  step | s                    step into\n"
                 "  next | n                    step over\n"
                 "  out                         step out\n"
                 "  stack                       show the call stack\n"
                 "  locals <frame-id>           show locals\n"
                 "  globals <frame-id>          show module globals\n"
                 "  properties <object-id>      show object properties\n"
                 "  eval <frame-id> <expression> evaluate a Feather expression\n"
                 "  set <frame> <scope> <name> <expression>  modify a scope variable\n"
                 "  setprop <frame> <object> <name> <expression> modify an object property\n"
                 "  raw <json>                  send a raw Feather request\n"
                 "  help                        show this help\n"
                 "  quit                        disconnect\n";
}

std::optional<std::uint64_t> Number(std::string_view Text)
{
    std::uint64_t Value = 0;
    auto Result = std::from_chars(Text.data(), Text.data() + Text.size(), Value);
    if (Result.ec != std::errc{} || Result.ptr != Text.data() + Text.size())
        return std::nullopt;
    return Value;
}

// 构造带递增 id 的调试协议 JSON 请求消息
std::string Request(std::uint64_t Id, std::string Method, Json::Object Params = {})
{
    Json::Object Value{{"id", Json(Id)}, {"method", Json(std::move(Method))}};
    if (!Params.empty())
        Value.emplace("params", Json(std::move(Params)));
    return EncodeJson(Json(std::move(Value)));
}

// 解析并格式化输出调试目标发回的异步事件（paused/resumed/executionFinished 等）与请求响应
void PrintMessage(std::string_view Message)
{
    try
    {
        auto Parsed = Feather::Protocol::ParseJson(Message);
        if (!Parsed.IsObject())
            throw std::runtime_error("message is not an object");
        const auto& Object = Parsed.Members();
        if (auto Method = Find(Object, "method"); Method && Method->IsString())
        {
            const auto* Params = Find(Object, "params");
            if (Method->String() == "Debugger.paused" && Params && Params->IsObject())
            {
                const auto& Fields = Params->Members();
                std::cout << "paused";
                if (auto Reason = Find(Fields, "reason"); Reason && Reason->IsString())
                    std::cout << " (" << Reason->String() << ")";
                if (auto Module = Find(Fields, "moduleId"); Module && Module->IsString() && !Module->String().empty())
                    std::cout << " at " << Module->String();
                if (auto Line = Find(Fields, "line"))
                    std::cout << ':' << Integer(*Line, "line");
                if (auto Error = Find(Fields, "error"); Error && Error->IsObject())
                {
                    if (auto Description = Find(Error->Members(), "description");
                        Description && Description->IsString())
                        std::cout << " - " << Description->String();
                }
                if (auto Error = Find(Fields, "conditionError"); Error && Error->IsString())
                    std::cout << " - condition failed: " << Error->String();
                std::cout << '\n';
                return;
            }
            if (Method->String() == "Debugger.resumed")
            {
                std::cout << "resumed\n";
                return;
            }
            if (Method->String() == "Debugger.executionFinished")
            {
                std::cout << "execution finished";
                if (Params && Params->IsObject())
                {
                    if (auto Faulted = Find(Params->Members(), "faulted");
                        Faulted && Faulted->IsBool() && Faulted->Bool())
                        std::cout << " (faulted)";
                }
                std::cout << '\n';
                return;
            }
            if (Method->String() == "Debugger.breakpointResolved")
            {
                std::cout << "breakpoint resolved: " << Message << '\n';
                return;
            }
            std::cout << "event: " << Message << '\n';
            return;
        }
        if (auto Id = Find(Object, "id"))
        {
            std::cout << "response " << Integer(*Id, "id") << ": ";
            if (auto Error = Find(Object, "error"))
                std::cout << "error " << EncodeJson(*Error);
            else if (auto Result = Find(Object, "result"))
                std::cout << EncodeJson(*Result);
            else
                std::cout << Message;
            std::cout << '\n';
            return;
        }
        std::cout << "message: " << Message << '\n';
    }
    catch (const std::exception& Failure)
    {
        std::cout << "invalid target message (" << Failure.what() << "): " << Message << '\n';
    }
}

// 连接到调试目标：启动后台接收线程打印服务端事件，并在主线程运行 REPL 命令循环
int Run(std::string_view EndpointText)
{
    auto Connection = std::make_shared<Feather::Cli::TcpConnection>(
        Feather::Cli::TcpConnection::Connect(Feather::Cli::ParseTcpEndpoint(EndpointText)));
    std::atomic_bool Connected = true;
    std::mutex OutputMutex;
    std::jthread Receiver(
        [&]
        {
            try
            {
                while (auto Message = Connection->ReceiveMessage(MaxDebugMessageBytes))
                {
                    std::lock_guard Lock(OutputMutex);
                    std::cout << "\n";
                    PrintMessage(*Message);
                    std::cout << "debug> " << std::flush;
                }
            }
            catch (const std::exception& Failure)
            {
                if (Connected.exchange(false))
                {
                    std::lock_guard Lock(OutputMutex);
                    std::cout << "\ndebug connection failed: " << Failure.what() << '\n';
                }
            }
            Connected = false;
        });

    std::uint64_t NextId = 1;
    auto Send = [&](std::string Method, Json::Object Params = {})
    {
        Connection->SendMessage(Request(NextId++, std::move(Method), std::move(Params)));
    };
    // 建立连接后先启用调试会话，随后进入交互命令循环
    Send("Debugger.enable");
    PrintHelp();

    std::string Line;
    while (Connected)
    {
        {
            std::lock_guard Lock(OutputMutex);
            std::cout << "debug> " << std::flush;
        }
        if (!std::getline(std::cin, Line))
            break;
        std::istringstream Input(Line);
        std::string Command;
        Input >> Command;
        if (Command.empty())
            continue;
        try
        {
            if (Command == "quit" || Command == "q")
                break;
            if (Command == "help" || Command == "h")
            {
                PrintHelp();
                continue;
            }
            if (Command == "run")
            {
                Send("Runtime.runIfWaitingForDebugger");
                continue;
            }
            if (Command == "continue" || Command == "c")
            {
                Send("Debugger.resume");
                continue;
            }
            if (Command == "pause")
            {
                Send("Debugger.pause");
                continue;
            }
            if (Command == "step" || Command == "s")
            {
                Send("Debugger.stepInto");
                continue;
            }
            if (Command == "next" || Command == "n")
            {
                Send("Debugger.stepOver");
                continue;
            }
            if (Command == "out")
            {
                Send("Debugger.stepOut");
                continue;
            }
            if (Command == "stack")
            {
                Send("Debugger.getStackTrace");
                continue;
            }
            if (Command == "errors")
            {
                std::string Setting;
                Input >> Setting;
                if (Setting != "on" && Setting != "off")
                    throw std::invalid_argument("errors requires 'on' or 'off'");
                Send("Debugger.setPauseOnErrors", {{"enabled", Json(Setting == "on")}});
                continue;
            }
            if (Command == "break")
            {
                std::string LineText;
                Input >> LineText;
                auto LineNumber = Number(LineText);
                if (!LineNumber || *LineNumber == 0)
                    throw std::invalid_argument("line must be a positive integer");
                std::string Module;
                std::getline(Input >> std::ws, Module);
                Send("Debugger.setBreakpoint", {{"moduleId", Json(std::move(Module))}, {"line", Json(*LineNumber)}});
                continue;
            }
            if (Command == "breakif")
            {
                std::string LineText;
                Input >> LineText;
                auto LineNumber = Number(LineText);
                if (!LineNumber || *LineNumber == 0)
                    throw std::invalid_argument("line must be a positive integer");
                std::string Expression;
                std::getline(Input >> std::ws, Expression);
                if (Expression.empty())
                    throw std::invalid_argument("breakif requires an expression");
                Send("Debugger.setBreakpoint",
                     {{"moduleId", Json("")}, {"line", Json(*LineNumber)}, {"condition", Json(std::move(Expression))}});
                continue;
            }
            if (Command == "delete" || Command == "properties")
            {
                std::string IdText;
                Input >> IdText;
                auto Id = Number(IdText);
                if (!Id)
                    throw std::invalid_argument("an integer id is required");
                if (Command == "delete")
                    Send("Debugger.removeBreakpoint", {{"breakpointId", Json(*Id)}});
                else
                    Send("Debugger.getProperties", {{"objectId", Json(*Id)}});
                continue;
            }
            if (Command == "locals" || Command == "globals")
            {
                std::string FrameText;
                Input >> FrameText;
                auto Frame = Number(FrameText);
                if (!Frame)
                    throw std::invalid_argument("a frame id is required");
                const auto& Scope = Command;
                Send("Debugger.getVariables", {{"frameId", Json(*Frame)}, {"scope", Json(Scope)}});
                continue;
            }
            if (Command == "eval")
            {
                std::string FrameText, Expression;
                Input >> FrameText;
                auto Frame = Number(FrameText);
                std::getline(Input >> std::ws, Expression);
                if (!Frame || Expression.empty())
                    throw std::invalid_argument("eval requires a frame id and expression");
                Send("Debugger.evaluate", {{"frameId", Json(*Frame)}, {"expression", Json(std::move(Expression))}});
                continue;
            }
            if (Command == "set" || Command == "setprop")
            {
                std::string FrameText, TargetText, Name, Expression;
                Input >> FrameText >> TargetText >> Name;
                auto Frame = Number(FrameText);
                std::getline(Input >> std::ws, Expression);
                if (!Frame || Name.empty() || Expression.empty())
                    throw std::invalid_argument("set command arguments are incomplete");
                Json::Object Params{{"frameId", Json(*Frame)},
                                    {"name", Json(std::move(Name))},
                                    {"expression", Json(std::move(Expression))}};
                if (Command == "set")
                {
                    if (TargetText != "locals" && TargetText != "globals")
                        throw std::invalid_argument("scope must be locals or globals");
                    Params.emplace("scope", Json(std::move(TargetText)));
                }
                else
                {
                    auto Object = Number(TargetText);
                    if (!Object)
                        throw std::invalid_argument("setprop requires an object id");
                    Params.emplace("objectId", Json(*Object));
                }
                Send("Debugger.setVariable", std::move(Params));
                continue;
            }
            if (Command == "raw")
            {
                std::string JsonText;
                std::getline(Input >> std::ws, JsonText);
                if (JsonText.empty())
                    throw std::invalid_argument("raw requires one JSON object");
                Connection->SendMessage(JsonText);
                continue;
            }
            std::cout << "unknown command; type 'help'\n";
        }
        catch (const std::exception& Failure)
        {
            std::cout << "command error: " << Failure.what() << '\n';
        }
    }

    // 退出前尽力发送 Debugger.disable 通知目标端，再关闭连接并回收接收线程
    if (Connected)
    {
        try
        {
            Send("Debugger.disable");
        }
        catch (...)
        {
        }
    }
    Connected = false;
    Connection->Close();
    Receiver.join();
    return 0;
}

} // namespace

// Windows 使用 wmain 并将宽字符端点转换为 UTF-8，其他平台直接使用 main 参数
#ifdef _WIN32
int wmain(int ArgCount, wchar_t** Arguments)
{
    if (ArgCount != 3 || std::wstring_view(Arguments[1]) != L"--connect")
    {
        std::cerr << "usage: featherdbg --connect <host:port>\n";
        return 2;
    }
    std::filesystem::path EndpointPath(Arguments[2]);
    auto Utf8 = EndpointPath.u8string();
    std::string Endpoint(Utf8.begin(), Utf8.end());
#else
int main(int ArgCount, char** Arguments)
{
    if (ArgCount != 3 || std::string_view(Arguments[1]) != "--connect")
    {
        std::cerr << "usage: featherdbg --connect <host:port>\n";
        return 2;
    }
    std::string Endpoint(Arguments[2]);
#endif
    try
    {
        return Run(Endpoint);
    }
    catch (const std::exception& Failure)
    {
        std::cerr << "featherdbg: " << Failure.what() << '\n';
        return 1;
    }
}
