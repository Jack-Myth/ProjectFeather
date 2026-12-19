// 声明 AOT 后端的 LLVM IR 生成与目标文件发射入口（EmitObject）。
#pragma once
#include "Compiler.h"

namespace Feather::Aot
{
// 将字节码程序翻译为 LLVM IR、运行 O3 优化管线并输出本地目标文件
void EmitObject(const CompiledProgram&, std::string_view ModuleName, const std::filesystem::path&, const EmitOptions&);
} // namespace Feather::Aot
