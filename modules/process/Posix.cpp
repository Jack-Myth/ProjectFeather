#include "Process.hpp"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <system_error>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __APPLE__
#include <crt_externs.h>
#define environ (*_NSGetEnviron())
#else
extern char** environ;
#endif
namespace Feather::Process {
namespace {
void Fail(const char* Operation) { throw std::system_error(errno, std::generic_category(), Operation); }
struct Fd {
    int Value = -1;
    void Close() { if (Value >= 0) close(Value); Value = -1; }
    ~Fd() { Close(); }
};
struct Pipe {
    Fd Read, Write;
    Pipe() {
        int Pair[2];
#ifdef __linux__
        if (pipe2(Pair, O_CLOEXEC) < 0) Fail("pipe2");
#else
        if (pipe(Pair) < 0) Fail("pipe");
#endif
        Read.Value = Pair[0];
        Write.Value = Pair[1];
        for (auto* End : {&Read, &Write}) {
            if (End->Value <= STDERR_FILENO) {
                int New = fcntl(End->Value, F_DUPFD_CLOEXEC, 3);
                if (New < 0) Fail("dup pipe");
                End->Close();
                End->Value = New;
            }
#ifndef __linux__
            if (fcntl(End->Value, F_SETFD, FD_CLOEXEC) < 0) Fail("fcntl");
#endif
        }
    }
};
struct Child {
    pid_t Id = -1;
    int Wait() {
        int Status;
        while (waitpid(Id, &Status, 0) < 0) if (errno != EINTR) Fail("waitpid");
        Id = -1;
        return WIFEXITED(Status) ? WEXITSTATUS(Status) : 128 + WTERMSIG(Status);
    }
    ~Child() { if (Id > 0) while (waitpid(Id, nullptr, 0) < 0 && errno == EINTR) {} }
};
[[noreturn]] void ChildError(int Output) {
    int Error = errno;
    while (write(Output, &Error, sizeof Error) < 0 && errno == EINTR) {}
    _exit(127);
}
ssize_t Read(int Fd, void* Buffer, size_t Length) {
    ssize_t Count;
    do { Count = read(Fd, Buffer, Length); } while (Count < 0 && errno == EINTR);
    if (Count < 0) Fail("read child output");
    return Count;
}
}
Result Execute(const Command& Input) {
    std::vector<char*> Args;
    for (const auto& Arg : Input.Arguments) Args.push_back(const_cast<char*>(Arg.c_str()));
    Args.push_back(nullptr);
    std::vector<std::string> Vars;
    std::vector<char*> Env;
    if (!Input.Env.empty()) {
        for (char** P = environ; *P; ++P) {
            std::string Entry(*P);
            if (!Input.Env.contains(Entry.substr(0, Entry.find('=')))) Vars.push_back(std::move(Entry));
        }
        for (const auto& [Name, Text] : Input.Env) Vars.push_back(Name + "=" + Text);
        for (auto& Var : Vars) Env.push_back(Var.data());
        Env.push_back(nullptr);
    }
    Child Process;
    Pipe Out, Err, Launch;
    Process.Id = fork();
    if (Process.Id < 0) Fail("fork");
    if (Process.Id == 0) {
        if (Input.Cwd && chdir(Input.Cwd->c_str()) < 0) ChildError(Launch.Write.Value);
        int In = open("/dev/null", O_RDONLY);
        if (In < 0 || dup2(In, STDIN_FILENO) < 0) ChildError(Launch.Write.Value);
        if (In != STDIN_FILENO) close(In);
        if (dup2(Out.Write.Value, STDOUT_FILENO) < 0 || dup2(Err.Write.Value, STDERR_FILENO) < 0)
            ChildError(Launch.Write.Value);
        if (!Env.empty()) environ = Env.data();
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
    while (Streams[0].fd >= 0 || Streams[1].fd >= 0) {
        if (poll(Streams, 2, -1) < 0) {
            if (errno == EINTR) continue;
            Fail("poll");
        }
        for (unsigned I = 0; I < 2; ++I) {
            if (!Streams[I].revents) continue;
            char Buffer[8192];
            auto Count = Read(Streams[I].fd, Buffer, sizeof Buffer);
            if (Count) Outputs[I]->append(Buffer, Count);
            else Streams[I].fd = -1;
        }
    }
    Captured.ExitCode = Process.Wait();
    return Captured;
}
}
