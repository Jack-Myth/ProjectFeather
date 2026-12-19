// process 模块内部跨平台契约：定义子进程启动参数（Command）、执行结果（Result）与 Execute 接口。
#pragma once
#include <map>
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

Result Execute(const Command& Input);
} // namespace Feather::Process
