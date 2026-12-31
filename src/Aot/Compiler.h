// 声明 AOT 顶层编译入口（Compile）及代码生成选项（EmitOptions）。
#pragma once

#include <Feather/Program.h>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace Feather::Aot
{
// AOT 代码生成配置项
struct EmitOptions
{
    // 非空时输出指定函数（或 "*" 表示全部）的 IR 与目标汇编，用于调试分析
    std::string DumpFunction;
    // "native" 自动选择宿主 ISA 等级并针对宿主 CPU 调优指令调度；亦支持 "generic" 与 "x86-64-v3"
    std::string Cpu = "generic";
    // 为 true 时保留函数字节码与 .resume 入口，供调试器/指令预算回退使用；默认生成无字节码纯原生 .fnc。
    bool KeepBytecode = false;
    // 可选：覆盖默认入口静态库（libfeather_exe_main.a），例如 FeatherPack 静态 AOT stub。
    std::filesystem::path MainLib;
    // 可选：附加静态库或系统库（如 libzstd.a、ws2_32.lib）。
    std::vector<std::filesystem::path> ExtraLibs;
    // Windows 下是否使用 GUI 子系统（/subsystem:windows /include:wWinMain）。
    bool GuiSubsystem = false;
};

// 静态可执行文件打包中的单个脚本模块单元（第 0 项为入口模块）。
struct BundleUnit
{
    std::string ModuleId;
    CompiledProgram Program;
};

// 将已编译的字节码程序通过 LLVM 后端发射目标文件并链接为原生 .fnc 模块
void Compile(const CompiledProgram& Program, std::string_view ModuleName, const std::filesystem::path& Output,
             const EmitOptions& Options = {});

// 将入口模块及其依赖脚本模块编译为多模块目标文件，并与 libfeather_runtime + libfeather_exe_main 链接为独立可执行文件。
void CompileExecutable(std::span<const BundleUnit> Modules, const std::filesystem::path& Output,
                       const std::filesystem::path& RuntimeDir = {}, const std::filesystem::path& CompilerDir = {},
                       const EmitOptions& Options = {});
} // namespace Feather::Aot
