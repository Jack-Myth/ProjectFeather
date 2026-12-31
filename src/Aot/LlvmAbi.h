#pragma once
// 定义 feather_llvm 动态插件的纯 C ABI，使 featherc 能在运行时按需加载 LLVM AOT 后端。
#include <cstddef>
#include <cstdint>

extern "C"
{

inline constexpr std::uint32_t FeatherLlvmAbiVersion = 2;
inline constexpr const char* FeatherLlvmEntryName = "FeatherQueryLlvmBackend";

struct FeatherLlvmEmitOptions
{
    const char* DumpFunction;
    const char* Cpu;
    std::uint8_t KeepBytecode;
    const char* MainLibUtf8;
    const char* ExtraLibsUtf8;
    std::uint8_t GuiSubsystem;
};

struct FeatherLlvmBundleUnit
{
    const char* ModuleId;
    const std::uint8_t* ProgramBytes;
    std::size_t ProgramSize;
};

struct FeatherLlvmBackendV1
{
    std::uint32_t AbiVersion;
    std::uint32_t StructSize;

    int (*CompileModule)(const std::uint8_t* ProgramBytes, std::size_t ProgramSize, const char* ModuleName,
                         const char* OutputPathUtf8, const FeatherLlvmEmitOptions* Options, char** ErrorMessage);

    int (*CompileStandalone)(const FeatherLlvmBundleUnit* Units, std::size_t UnitCount, const char* OutputPathUtf8,
                             const char* RuntimeDirUtf8, const char* CompilerDirUtf8,
                             const FeatherLlvmEmitOptions* Options, char** ErrorMessage);

    void (*FreeString)(char* Text);
};

using FeatherQueryLlvmBackendFn = const FeatherLlvmBackendV1* (*)();

} // extern "C"
