// Feather CLI 调试宿主头文件：声明在 TCP 调试协议监听下运行目标程序的入口函数。
#pragma once

#include "Support.h"

#include <string_view>

namespace Feather::Cli
{

// 在指定 TCP 端点监听调试器连接并在调试会话控制下执行目标程序（可选等待调试器附加后再启动）
int RunDebugProgram(const CompiledProgram& Program, const std::filesystem::path& EntryPath, ModuleFileKind Kind,
                    std::string_view ListenEndpoint, bool WaitForDebugger);

} // namespace Feather::Cli
