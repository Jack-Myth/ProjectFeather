// 定义 AOT 产物（.fnc 原生模块）的二进制头部、模块表、函数入口表与固定宽度 C ABI 契约。
#pragma once
#include "../Codegen/RuntimeAbi.h"

namespace Feather::Codegen
{
struct SiteView;
}

// 固定宽度 C ABI 入口签名；FncLoader 在任何绑定存活期间持有映射镜像的生命周期。
using FeatherAotEntry = uint32_t (*)(const FeatherRuntimeAbi*, const Feather::Codegen::SiteView*, void* Registers,
                                     const bool* CollectFlag, FeatherNativeActivation* Activation,
                                     const void* Constants, uint32_t Pc);

// 单个已编译 AOT 函数的描述项（对应模块常量池中的函数槽位）
struct FeatherAotFunction
{
    uint32_t Constant;
    uint32_t Instructions;
    // 常规物理激活帧入口
    FeatherAotEntry Entry;
    // 供 FFI 回调快速路径使用的直调适配器入口
    const void* CallbackEntry;
    // 供原生脚本间调用使用的直接入口
    const void* CallableEntry;
    uint32_t MayCollect;
};

// 单个 AOT 模块的元数据：内嵌字节码镜像、符号表与已编译函数表
struct FeatherAotModule
{
    const char* Path;
    const char* Reserved;
    const uint8_t* Image;
    const uint8_t* Symbols;
    const FeatherAotFunction* Functions;
    uint32_t ImageSize, SymbolSize, FunctionCount, Flags;
};

// .fnc 原生模块导出表头（通过 FeatherAotQueryModule 导出函数返回）
struct FeatherAotHeader
{
    uint32_t Magic, Version, Target, AbiVersion, AbiSize, ModuleCount;
    uint32_t IsaLevel; // 累积式 x86-64 psABI 指令集等级（1 = 基线 x86-64）
    const FeatherAotModule* Modules;
    uint64_t Layout;
};

namespace Feather::Aot
{
// 文件魔数 "FNC1"（小端编码）与二进制格式版本号
inline constexpr uint32_t Magic = 0x31434e46;
inline constexpr uint32_t FormatVersion = 19;
inline constexpr uint32_t FncFlagHasBytecode = 1u;
inline constexpr uint32_t WindowsX64 = 1;
inline constexpr uint32_t LinuxX64 = 2;

inline constexpr uint32_t CurrentTarget()
{
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
    return WindowsX64;
#elif defined(__linux__) && defined(__x86_64__)
    return LinuxX64;
#else
    return 0;
#endif
}
} // namespace Feather::Aot
