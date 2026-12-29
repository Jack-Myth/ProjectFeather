// process 模块 POSIX 平台实现：基于 fork/execvp、FD_CLOEXEC 错误回传管道与 poll 并发捕获 stdout/stderr。
#include "Process.hpp"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <signal.h>
#include <system_error>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#ifdef __APPLE__
#include <crt_externs.h>
#define environ (*_NSGetEnviron())
#else
extern char** environ;
#endif
namespace Feather::Process
{
namespace
{
void Fail(const char* Operation)
{
    throw std::system_error(errno, std::generic_category(), Operation);
}

struct Fd
{
    int Value = -1;

    void Close()
    {
        if (Value >= 0)
            close(Value);
        Value = -1;
    }

    ~Fd()
    {
        Close();
    }
};

// 封装 POSIX 管道：启用 CLOEXEC，并确保两端避开 0/1/2 标准描述符以免 dup2 重定向时冲突。
struct Pipe
{
    Fd Read, Write;

    Pipe()
    {
        int Pair[2];
#ifdef __linux__
        if (pipe2(Pair, O_CLOEXEC) < 0)
            Fail("pipe2");
#else
        if (pipe(Pair) < 0)
            Fail("pipe");
#endif
        Read.Value = Pair[0];
        Write.Value = Pair[1];
        for (auto* End : {&Read, &Write})
        {
            if (End->Value <= STDERR_FILENO)
            {
                int New = fcntl(End->Value, F_DUPFD_CLOEXEC, 3);
                if (New < 0)
                    Fail("dup pipe");
                End->Close();
                End->Value = New;
            }
#ifndef __linux__
            if (fcntl(End->Value, F_SETFD, FD_CLOEXEC) < 0)
                Fail("fcntl");
#endif
        }
    }
};

// 管理子进程 PID，析构时兜底 waitpid 防止僵尸进程泄漏。
struct Child
{
    pid_t Id = -1;

    int Wait()
    {
        int Status;
        while (waitpid(Id, &Status, 0) < 0)
            if (errno != EINTR)
                Fail("waitpid");
        Id = -1;
        return WIFEXITED(Status) ? WEXITSTATUS(Status) : 128 + WTERMSIG(Status);
    }

    ~Child()
    {
        if (Id > 0)
            while (waitpid(Id, nullptr, 0) < 0 && errno == EINTR)
            {
            }
    }
};

// 通过 Launch 管道将 fork 后 execvp 前发生的 errno 回传给父进程并立即 _exit(127)。
[[noreturn]] void ChildError(int Output)
{
    int Error = errno;
    while (write(Output, &Error, sizeof Error) < 0 && errno == EINTR)
    {
    }
    _exit(127);
}

ssize_t Read(int Fd, void* Buffer, size_t Length)
{
    ssize_t Count;
    do
    {
        Count = read(Fd, Buffer, Length);
    } while (Count < 0 && errno == EINTR);
    if (Count < 0)
        Fail("read child output");
    return Count;
}
} // namespace

// 启动子进程并同步采集其标准输出、标准错误与退出状态码（信号终止按 128 + signal 编码）。
Result Execute(const Command& Input)
{
    std::vector<char*> Args;
    for (const auto& Arg : Input.Arguments)
        Args.push_back(const_cast<char*>(Arg.c_str()));
    Args.push_back(nullptr);
    std::vector<std::string> Vars;
    std::vector<char*> Env;
    if (!Input.Env.empty())
    {
        for (char** P = environ; *P; ++P)
        {
            std::string Entry(*P);
            if (!Input.Env.contains(Entry.substr(0, Entry.find('='))))
                Vars.push_back(std::move(Entry));
        }
        for (const auto& [Name, Text] : Input.Env)
            Vars.push_back(Name + "=" + Text);
        for (auto& Var : Vars)
            Env.push_back(Var.data());
        Env.push_back(nullptr);
    }
    Child Process;
    Pipe Out, Err, Launch;
    Process.Id = fork();
    if (Process.Id < 0)
        Fail("fork");
    if (Process.Id == 0)
    {
        if (Input.Cwd && chdir(Input.Cwd->c_str()) < 0)
            ChildError(Launch.Write.Value);
        int In = open("/dev/null", O_RDONLY);
        if (In < 0 || dup2(In, STDIN_FILENO) < 0)
            ChildError(Launch.Write.Value);
        if (In != STDIN_FILENO)
            close(In);
        if (dup2(Out.Write.Value, STDOUT_FILENO) < 0 || dup2(Err.Write.Value, STDERR_FILENO) < 0)
            ChildError(Launch.Write.Value);
        if (!Env.empty())
            environ = Env.data();
        execvp(Args.front(), Args.data());
        ChildError(Launch.Write.Value);
    }
    Launch.Write.Close();
    Out.Write.Close();
    Err.Write.Close();
    int Error;
    if (Read(Launch.Read.Value, &Error, sizeof Error))
        throw std::system_error(Error, std::generic_category(), "child setup/exec");
    Result Captured{};
    pollfd Streams[] = {{Out.Read.Value, POLLIN, 0}, {Err.Read.Value, POLLIN, 0}};
    std::string* Outputs[] = {&Captured.Stdout, &Captured.Stderr};
    while (Streams[0].fd >= 0 || Streams[1].fd >= 0)
    {
        if (poll(Streams, 2, -1) < 0)
        {
            if (errno == EINTR)
                continue;
            Fail("poll");
        }
        for (unsigned I = 0; I < 2; ++I)
        {
            if (!Streams[I].revents)
                continue;
            char Buffer[8192];
            auto Count = Read(Streams[I].fd, Buffer, sizeof Buffer);
            if (Count)
                Outputs[I]->append(Buffer, Count);
            else
                Streams[I].fd = -1;
        }
    }
    Captured.ExitCode = Process.Wait();
    return Captured;
}

class PosixChildProcess final : public ChildProcess
{
    pid_t Pid = -1;
    int InFd = -1;
    std::mutex Mutex;
    std::mutex WriteMutex;
    std::string OutBuf;
    std::string ErrBuf;
    std::thread OutThread;
    std::thread ErrThread;
    bool Waited = false;
    bool Disposed = false;
    double CachedExitCode = 0;

    void JoinReaders()
    {
        if (OutThread.joinable())
            OutThread.join();
        if (ErrThread.joinable())
            ErrThread.join();
    }

    static double DecodeStatus(int Status)
    {
        return static_cast<double>(WIFEXITED(Status) ? WEXITSTATUS(Status) : 128 + WTERMSIG(Status));
    }

public:
    PosixChildProcess(pid_t ProcessId, int InWriteFd, int OutFd, int ErrFd) : Pid(ProcessId), InFd(InWriteFd)
    {
        OutThread = std::thread(
            [this, OutFd]()
            {
                char Buffer[4096];
                for (;;)
                {
                    ssize_t Count = read(OutFd, Buffer, sizeof Buffer);
                    if (Count < 0 && errno == EINTR)
                        continue;
                    if (Count <= 0)
                        break;
                    std::lock_guard Lock(Mutex);
                    OutBuf.append(Buffer, size_t(Count));
                }
                close(OutFd);
            });
        ErrThread = std::thread(
            [this, ErrFd]()
            {
                char Buffer[4096];
                for (;;)
                {
                    ssize_t Count = read(ErrFd, Buffer, sizeof Buffer);
                    if (Count < 0 && errno == EINTR)
                        continue;
                    if (Count <= 0)
                        break;
                    std::lock_guard Lock(Mutex);
                    ErrBuf.append(Buffer, size_t(Count));
                }
                close(ErrFd);
            });
    }

    ~PosixChildProcess() override
    {
        Dispose();
    }

    double GetPid() const override
    {
        return static_cast<double>(Pid);
    }

    bool IsRunning() override
    {
        if (Disposed || Waited || Pid <= 0)
            return false;
        int Status = 0;
        pid_t R = waitpid(Pid, &Status, WNOHANG);
        if (R == 0)
            return true;
        if (R == Pid)
        {
            CachedExitCode = DecodeStatus(Status);
            Waited = true;
            Pid = -1;
        }
        return false;
    }

    double WriteStdin(const std::string& Data) override
    {
        std::lock_guard Lock(WriteMutex);
        if (Disposed || InFd < 0)
            throw std::runtime_error("child process stdin is closed");
        size_t Total = 0;
        while (Total < Data.size())
        {
            ssize_t Count = write(InFd, Data.data() + Total, Data.size() - Total);
            if (Count < 0 && errno == EINTR)
                continue;
            if (Count < 0)
                Fail("write(stdin)");
            Total += size_t(Count);
        }
        return static_cast<double>(Total);
    }

    void CloseStdin() override
    {
        std::lock_guard Lock(WriteMutex);
        if (InFd >= 0)
        {
            close(InFd);
            InFd = -1;
        }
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
        if (!IsRunning())
            return false;
        return kill(Pid, SIGKILL) == 0;
    }

    Result Wait() override
    {
        if (!Disposed && !Waited && Pid > 0)
        {
            int Status = 0;
            while (waitpid(Pid, &Status, 0) < 0 && errno == EINTR)
            {
            }
            CachedExitCode = DecodeStatus(Status);
            Waited = true;
            Pid = -1;
        }
        JoinReaders();
        return {CachedExitCode, ReadStdout(), ReadStderr()};
    }

    void Dispose() override
    {
        if (Disposed)
            return;
        CloseStdin();
        if (IsRunning())
            kill(Pid, SIGKILL);
        if (!Waited && Pid > 0)
        {
            while (waitpid(Pid, nullptr, 0) < 0 && errno == EINTR)
            {
            }
            Waited = true;
            Pid = -1;
        }
        JoinReaders();
        Disposed = true;
    }

    bool IsDisposed() const override
    {
        return Disposed;
    }
};

std::shared_ptr<ChildProcess> Spawn(const Command& Input)
{
    std::vector<char*> Args;
    for (const auto& Arg : Input.Arguments)
        Args.push_back(const_cast<char*>(Arg.c_str()));
    Args.push_back(nullptr);
    std::vector<std::string> Vars;
    std::vector<char*> Env;
    if (!Input.Env.empty())
    {
        for (char** P = environ; *P; ++P)
        {
            std::string Entry(*P);
            if (!Input.Env.contains(Entry.substr(0, Entry.find('='))))
                Vars.push_back(std::move(Entry));
        }
        for (const auto& [Name, Text] : Input.Env)
            Vars.push_back(Name + "=" + Text);
        for (auto& Var : Vars)
            Env.push_back(Var.data());
        Env.push_back(nullptr);
    }
    Pipe In, Out, Err, Launch;
    pid_t Pid = fork();
    if (Pid < 0)
        Fail("fork");
    if (Pid == 0)
    {
        if (Input.Cwd && chdir(Input.Cwd->c_str()) < 0)
            ChildError(Launch.Write.Value);
        if (dup2(In.Read.Value, STDIN_FILENO) < 0 || dup2(Out.Write.Value, STDOUT_FILENO) < 0 ||
            dup2(Err.Write.Value, STDERR_FILENO) < 0)
            ChildError(Launch.Write.Value);
        if (!Env.empty())
            environ = Env.data();
        execvp(Args.front(), Args.data());
        ChildError(Launch.Write.Value);
    }
    Launch.Write.Close();
    In.Read.Close();
    Out.Write.Close();
    Err.Write.Close();
    int Error;
    if (Read(Launch.Read.Value, &Error, sizeof Error))
    {
        while (waitpid(Pid, nullptr, 0) < 0 && errno == EINTR)
        {
        }
        throw std::system_error(Error, std::generic_category(), "child setup/exec");
    }
    int InFd = In.Write.Value;
    int OutFd = Out.Read.Value;
    int ErrFd = Err.Read.Value;
    In.Write.Value = -1;
    Out.Read.Value = -1;
    Err.Read.Value = -1;
    return std::make_shared<PosixChildProcess>(Pid, InFd, OutFd, ErrFd);
}
} // namespace Feather::Process
