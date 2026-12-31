// 声明 AOT 后端的 LLVM 目标机器配置、汇编转储、目标文件写出与本地共享库链接接口。
#pragma once
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <cstdint>

namespace llvm
{
class Module;
class TargetMachine;
} // namespace llvm

namespace Feather::Aot
{
// 已配置的 LLVM 目标机器与对应的平台/ISA 等级信息
struct ObjectTarget
{
    std::unique_ptr<llvm::TargetMachine> Machine;
    uint32_t Id, IsaLevel;
    std::string TuneCpu;
};

// 初始化宿主 LLVM TargetMachine，配置模块 DataLayout/Triple（Freestanding 为 true 且位于 Windows 下时注入 __chkstk 与 _fltused）
ObjectTarget ConfigureTarget(llvm::Module&, std::string_view Cpu, bool Freestanding = true);
bool MatchesDump(std::string_view Symbol, std::string_view Function);
// 在克隆模块上运行代码生成流水线并向 stderr 输出匹配函数的目标汇编
void DumpAssembly(llvm::Module&, llvm::TargetMachine&, std::string_view Function);
// 将优化后的 LLVM Module 发射为本地目标文件（.o / .obj）
void WriteObject(llvm::Module&, llvm::TargetMachine&, const std::filesystem::path&);
// 调用平台链接器（lld-link/link.exe 或 ld.lld/ld）将目标文件链接为无 CRT 依赖的原生 .fnc 共享库
void Link(const std::filesystem::path& Object, const std::filesystem::path& Output);
// 将多模块目标文件与无解释器静态运行时（libfeather_runtime + 入口静态库）链接为独立可执行文件
void LinkExecutable(const std::filesystem::path& Object, const std::filesystem::path& ExeMainLib,
                    const std::filesystem::path& RuntimeLib, const std::filesystem::path& Output,
                    std::span<const std::filesystem::path> ExtraLibs = {}, bool GuiSubsystem = false);
} // namespace Feather::Aot
