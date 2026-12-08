#pragma once
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace Feather::Process {
struct Command {
    std::vector<std::string> Arguments;
    std::optional<std::string> Cwd;
    std::map<std::string, std::string> Env;
    bool HideWindow = false;
};
struct Result {
    double ExitCode;
    std::string Stdout, Stderr;
};
Result Execute(const Command& Input);
}
