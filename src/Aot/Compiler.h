// 声明 AOT 顶层编译入口（Compile）及代码生成选项（EmitOptions）。
#pragma once

#include <Feather/Program.h>
#include <filesystem>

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
};

// 将已编译的字节码程序通过 LLVM 后端发射目标文件并链接为原生 .fnc 模块
void Compile(const CompiledProgram& Program, std::string_view ModuleName, const std::filesystem::path& Output,
             const EmitOptions& Options = {});
} // namespace Feather::Aot
