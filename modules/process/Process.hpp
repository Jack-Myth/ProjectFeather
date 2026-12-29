// process 模块内部跨平台契约：定义子进程启动参数（Command）、执行结果（Result）、同步 Execute 与异步 Spawn 接口。
#pragma once
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Feather::Process
{
// 子进程执行配置：Arguments[0] 为可执行文件，Env 为增量覆盖的环境变量表。
struct Command
{
    std::vector<std::string> Arguments;
    std::optional<std::string> Cwd;
    std::map<std::string, std::string> Env;
    bool HideWindow = false;
};

// 子进程执行结果：包含退出码以及完整捕获的标准输出与标准错误。
struct Result
{
    double ExitCode;
    std::string Stdout, Stderr;
};

// 异步运行中的子进程句柄：支持非阻塞增量读取 stdout/stderr、写入 stdin、状态查询、强行终止与等待结束。
class ChildProcess
{
public:
    virtual ~ChildProcess() = default;
    virtual double GetPid() const = 0;
    virtual bool IsRunning() = 0;
    virtual double WriteStdin(const std::string& Data) = 0;
    virtual void CloseStdin() = 0;
    virtual std::string ReadStdout() = 0;
    virtual std::string ReadStderr() = 0;
    virtual bool Kill() = 0;
    virtual Result Wait() = 0;
    virtual void Dispose() = 0;
    virtual bool IsDisposed() const = 0;
};

Result Execute(const Command& Input);
std::shared_ptr<ChildProcess> Spawn(const Command& Input);
} // namespace Feather::Process
