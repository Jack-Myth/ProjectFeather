// process 模块 Win32 平台实现：基于 CreateProcessW、句柄白名单继承与异步管道排空捕获 stdout/stderr。
#include "Process.hpp"
#include "../SystemStrings.hpp"
#define NOMINMAX
#include <windows.h>
#include <future>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>

namespace Feather::Process
{
namespace
{
using namespace SystemStrings;

void Check(BOOL Ok, const char* Operation)
{
    if (!Ok)
        throw std::system_error(GetLastError(), std::system_category(), Operation);
}

struct Close
{
    void operator()(HANDLE H) const
    {
        CloseHandle(H);
    }
};

using Handle = std::unique_ptr<void, Close>;

struct Pipe
{
    Handle Read, Write;

    explicit Pipe(bool InheritRead = false)
    {
        SECURITY_ATTRIBUTES Attr{sizeof(Attr), nullptr, TRUE};
        HANDLE R, W;
        Check(CreatePipe(&R, &W, &Attr, 0), "CreatePipe");
        Read.reset(R);
        Write.reset(W);
        Check(SetHandleInformation(InheritRead ? W : R, HANDLE_FLAG_INHERIT, 0), "SetHandleInformation");
    }
};

std::string Drain(Handle Input)
{
    std::string Output;
    char Buffer[8192];
    DWORD Count;
    while (ReadFile(Input.get(), Buffer, sizeof Buffer, &Count, nullptr))
        Output.append(Buffer, Count);
    Check(GetLastError() == ERROR_BROKEN_PIPE, "ReadFile");
    return Output;
}

// 按 Windows CRT 规则转义单个命令行参数：闭合引号前的反斜杠翻倍，字面引号前加反斜杠转义。
std::wstring Quote(const std::wstring& Arg)
{
    std::wstring Text = L"\"";
    size_t Slashes = 0;
    for (auto C : Arg)
    {
        if (C == L'\\')
        {
            ++Slashes;
            continue;
        }
        Text.append(C == L'"' ? Slashes * 2 + 1 : Slashes, L'\\');
        Text += C;
        Slashes = 0;
    }
    Text.append(Slashes * 2, L'\\');
    return Text + L'"';
}

struct EnvLess
{
    bool operator()(const std::wstring& A, const std::wstring& B) const
    {
        return CompareStringOrdinal(A.c_str(), -1, B.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    }
};

// 合并当前进程环境与增量覆盖项，按不区分大小写的序构造双 NUL 结尾的 UTF-16 环境块。
std::wstring Environment(const Command& Input)
{
    std::unique_ptr<wchar_t, decltype(&FreeEnvironmentStringsW)> Block(GetEnvironmentStringsW(),
                                                                       FreeEnvironmentStringsW);
    Check(Block != nullptr, "GetEnvironmentStringsW");
    std::map<std::wstring, std::wstring, EnvLess> Vars;
    for (auto* P = Block.get(); *P; P += wcslen(P) + 1)
    {
        std::wstring Entry(P);
        auto Eq = Entry.find(L'=', 1); // 保留 Win32 盘符当前目录项（如 =C:=...）。
        if (Eq != Entry.npos)
            Vars.emplace(Entry.substr(0, Eq), Entry.substr(Eq + 1));
    }
    for (const auto& [Name, Text] : Input.Env)
        Vars[Wide(Name)] = Wide(Text);
    std::wstring Result;
    for (const auto& [Name, Text] : Vars)
    {
        Result += Name + L'=' + Text;
        Result.push_back(0);
    }
    return Result; // c_str() 提供末尾第二个 NUL 终止符。
}

struct Attributes
{
    std::vector<unsigned char> Storage;
    LPPROC_THREAD_ATTRIBUTE_LIST List;

    Attributes()
    {
        SIZE_T Size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &Size);
        Storage.resize(Size);
        List = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(Storage.data());
        Check(InitializeProcThreadAttributeList(List, 1, 0, &Size), "InitializeProcThreadAttributeList");
    }

    ~Attributes()
    {
        DeleteProcThreadAttributeList(List);
    }
};
} // namespace

// 使用 PROC_THREAD_ATTRIBUTE_HANDLE_LIST 仅继承标准流句柄，并并行排空 stderr/stdout 避免管道死锁。
Result Execute(const Command& Input)
{
    std::wstring Line;
    for (const auto& Arg : Input.Arguments)
    {
        if (!Line.empty())
            Line += L' ';
        Line += Quote(Wide(Arg));
    }
    auto Cwd = Input.Cwd ? Wide(*Input.Cwd) : std::wstring{};
    auto Env = Input.Env.empty() ? std::wstring{} : Environment(Input);
    Pipe Out, Err;
    SECURITY_ATTRIBUTES Security{sizeof(Security), nullptr, TRUE};
    Handle In(
        CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &Security, OPEN_EXISTING, 0, nullptr));
    Check(In.get() != INVALID_HANDLE_VALUE, "open NUL");
    HANDLE Inherit[] = {In.get(), Out.Write.get(), Err.Write.get()};
    Attributes Attr;
    Check(UpdateProcThreadAttribute(Attr.List, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, Inherit, sizeof(Inherit), nullptr,
                                    nullptr),
          "UpdateProcThreadAttribute");
    STARTUPINFOEXW Start{};
    Start.StartupInfo.cb = sizeof(Start);
    Start.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    Start.StartupInfo.hStdInput = In.get();
    Start.StartupInfo.hStdOutput = Out.Write.get();
    Start.StartupInfo.hStdError = Err.Write.get();
    Start.lpAttributeList = Attr.List;
    PROCESS_INFORMATION Info{};
    auto ReadError = std::async(std::launch::async, Drain, std::move(Err.Read));
    DWORD Flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT;
    if (Input.HideWindow)
        Flags |= CREATE_NO_WINDOW;
    BOOL Ok =
        CreateProcessW(nullptr, Line.data(), nullptr, nullptr, TRUE, Flags, Input.Env.empty() ? nullptr : Env.data(),
                       Input.Cwd ? Cwd.c_str() : nullptr, &Start.StartupInfo, &Info);
    auto Error = GetLastError();
    Out.Write.reset();
    Err.Write.reset();
    if (!Ok)
        throw std::system_error(Error, std::system_category(), "CreateProcessW");
    Handle Child(Info.hProcess), Thread(Info.hThread);
    auto Stdout = Drain(std::move(Out.Read));
    auto Stderr = ReadError.get();
    Check(WaitForSingleObject(Child.get(), INFINITE) == WAIT_OBJECT_0, "WaitForSingleObject");
    DWORD Code;
    Check(GetExitCodeProcess(Child.get(), &Code), "GetExitCodeProcess");
    return {static_cast<double>(Code), std::move(Stdout), std::move(Stderr)};
}

// Win32 异步子进程实现：后台线程持续排空 stdout/stderr 管道到互斥缓冲区，主线程非阻塞读取。
class WinChildProcess final : public ChildProcess
{
    Handle Child;
    Handle Thread;
    Handle InWrite;
    DWORD Pid = 0;
    std::mutex Mutex;
    std::mutex WriteMutex;
    std::string OutBuf;
    std::string ErrBuf;
    std::thread OutThread;
    std::thread ErrThread;
    bool Waited = false;
    bool Disposed = false;
    double CachedExitCode = 0;

    void StartReaders(Handle OutRead, Handle ErrRead)
    {
        OutThread = std::thread(
            [this, Pipe = std::move(OutRead)]() mutable
            {
                char Buffer[4096];
                DWORD Count = 0;
                while (ReadFile(Pipe.get(), Buffer, sizeof Buffer, &Count, nullptr) && Count > 0)
                {
                    std::lock_guard Lock(Mutex);
                    OutBuf.append(Buffer, Count);
                }
            });
        ErrThread = std::thread(
            [this, Pipe = std::move(ErrRead)]() mutable
            {
                char Buffer[4096];
                DWORD Count = 0;
                while (ReadFile(Pipe.get(), Buffer, sizeof Buffer, &Count, nullptr) && Count > 0)
                {
                    std::lock_guard Lock(Mutex);
                    ErrBuf.append(Buffer, Count);
                }
            });
    }

    void JoinReaders()
    {
        if (OutThread.joinable())
            OutThread.join();
        if (ErrThread.joinable())
            ErrThread.join();
    }

public:
    WinChildProcess(HANDLE ProcessHandle, HANDLE ThreadHandle, DWORD ProcessId, Handle InWriteHandle, Handle OutRead,
                    Handle ErrRead)
        : Child(ProcessHandle), Thread(ThreadHandle), InWrite(std::move(InWriteHandle)), Pid(ProcessId)
    {
        StartReaders(std::move(OutRead), std::move(ErrRead));
    }

    ~WinChildProcess() override
    {
        Dispose();
    }

    double GetPid() const override
    {
        return static_cast<double>(Pid);
    }

    bool IsRunning() override
    {
        if (Disposed || !Child)
            return false;
        return WaitForSingleObject(Child.get(), 0) == WAIT_TIMEOUT;
    }

    double WriteStdin(const std::string& Data) override
    {
        std::lock_guard Lock(WriteMutex);
        if (Disposed || !InWrite)
            throw std::runtime_error("child process stdin is closed");
        size_t Total = 0;
        while (Total < Data.size())
        {
            DWORD Chunk = static_cast<DWORD>(std::min<size_t>(Data.size() - Total, 65536));
            DWORD Written = 0;
            Check(WriteFile(InWrite.get(), Data.data() + Total, Chunk, &Written, nullptr), "WriteFile(stdin)");
            if (Written == 0)
                break;
            Total += Written;
        }
        return static_cast<double>(Total);
    }

    void CloseStdin() override
    {
        std::lock_guard Lock(WriteMutex);
        InWrite.reset();
    }

    std::string ReadStdout() override
    {
        std::lock_guard Lock(Mutex);
        std::string Out;
        Out.swap(OutBuf);
        return Out;
    }

    std::string ReadStderr() override
    {
        std::lock_guard Lock(Mutex);
        std::string Err;
        Err.swap(ErrBuf);
        return Err;
    }

    bool Kill() override
    {
        if (Disposed || !Child)
            return false;
        if (WaitForSingleObject(Child.get(), 0) != WAIT_TIMEOUT)
            return false;
        return TerminateProcess(Child.get(), 1) != 0;
    }

    Result Wait() override
    {
        if (Disposed)
            return {CachedExitCode, ReadStdout(), ReadStderr()};
        if (Child && !Waited)
        {
            WaitForSingleObject(Child.get(), INFINITE);
            DWORD Code = 0;
            if (GetExitCodeProcess(Child.get(), &Code))
                CachedExitCode = static_cast<double>(Code);
            Waited = true;
        }
        JoinReaders();
        return {CachedExitCode, ReadStdout(), ReadStderr()};
    }

    void Dispose() override
    {
        if (Disposed)
            return;
        CloseStdin();
        if (Child && WaitForSingleObject(Child.get(), 0) == WAIT_TIMEOUT)
        {
            TerminateProcess(Child.get(), 1);
            WaitForSingleObject(Child.get(), INFINITE);
        }
        JoinReaders();
        Child.reset();
        Thread.reset();
        Disposed = true;
    }

    bool IsDisposed() const override
    {
        return Disposed;
    }
};

std::shared_ptr<ChildProcess> Spawn(const Command& Input)
{
    std::wstring Line;
    for (const auto& Arg : Input.Arguments)
    {
        if (!Line.empty())
            Line += L' ';
        Line += Quote(Wide(Arg));
    }
    auto Cwd = Input.Cwd ? Wide(*Input.Cwd) : std::wstring{};
    auto Env = Input.Env.empty() ? std::wstring{} : Environment(Input);
    Pipe In(true), Out(false), Err(false);
    HANDLE Inherit[] = {In.Read.get(), Out.Write.get(), Err.Write.get()};
    Attributes Attr;
    Check(UpdateProcThreadAttribute(Attr.List, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, Inherit, sizeof(Inherit), nullptr,
                                    nullptr),
          "UpdateProcThreadAttribute");
    STARTUPINFOEXW Start{};
    Start.StartupInfo.cb = sizeof(Start);
    Start.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    Start.StartupInfo.hStdInput = In.Read.get();
    Start.StartupInfo.hStdOutput = Out.Write.get();
    Start.StartupInfo.hStdError = Err.Write.get();
    Start.lpAttributeList = Attr.List;
    PROCESS_INFORMATION Info{};
    DWORD Flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT;
    if (Input.HideWindow)
        Flags |= CREATE_NO_WINDOW;
    BOOL Ok =
        CreateProcessW(nullptr, Line.data(), nullptr, nullptr, TRUE, Flags, Input.Env.empty() ? nullptr : Env.data(),
                       Input.Cwd ? Cwd.c_str() : nullptr, &Start.StartupInfo, &Info);
    auto Error = GetLastError();
    In.Read.reset();
    Out.Write.reset();
    Err.Write.reset();
    if (!Ok)
        throw std::system_error(Error, std::system_category(), "CreateProcessW");
    return std::make_shared<WinChildProcess>(Info.hProcess, Info.hThread, Info.dwProcessId, std::move(In.Write),
                                             std::move(Out.Read), std::move(Err.Read));
}
} // namespace Feather::Process
