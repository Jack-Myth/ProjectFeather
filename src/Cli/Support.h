// Feather CLI 工具链共享基础头文件：声明文件 I/O、源码/缓存加载、模块类型、JIT 模式解析及程序运行入口。
#pragma once

#include <Feather/Program.h>

#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

#if FEATHER_ENABLE_AOT
#include <Feather/Aot.h>
#endif

namespace Feather::Cli
{

// CLI 读写单个输入/输出文件的最大字节数上限（64 MiB）
constexpr std::size_t MaxFileBytes = 64 * 1024 * 1024;

std::filesystem::path ExecutablePath();
std::filesystem::path DefaultModulePath();
std::filesystem::path DefaultSyntaxPath();
std::filesystem::path ResolveSyntaxConfigPath(const std::filesystem::path& BaseDir, std::string_view Spec);
std::string PathText(const std::filesystem::path& Path);
std::vector<std::uint8_t> ReadFile(const std::filesystem::path& Path);
std::string ReadSource(const std::filesystem::path& Path);
void WriteFile(const std::filesystem::path& Path, std::span<const std::uint8_t> Bytes);
#ifdef FEATHER_CLI_SOURCE_LOADER
struct CompiledBundle
{
    CompiledProgram Entry;
    std::vector<std::pair<std::string, CompiledProgram>> Dependencies;
};

// 优先复用经过校验的同目录 .fbc 缓存（需匹配源码字节数且修改时间不早于 SourcePath）；
// 若缓存缺失、过期、不可读或校验失败，则回退到直接编译源码。
CompiledBundle CompileSourceBundle(const std::filesystem::path& SourcePath, std::optional<std::string_view> Source = {},
                                   std::optional<std::string_view> GrammarConfig = {});
CompiledProgram CompileSourceFile(const std::filesystem::path& SourcePath, std::optional<std::string_view> Source = {},
                                  std::optional<std::string_view> GrammarConfig = {});
CompiledProgram LoadSourceProgram(const std::filesystem::path& SourcePath);
#endif
// CLI 可执行的模块文件类型（源码 .fe、字节码 .fbc、AOT 原生镜像 .fnc）
enum class ModuleFileKind
{
    Source,
    Bytecode
#if FEATHER_ENABLE_AOT
        ,
    Native
#endif
};
#if FEATHER_ENABLE_AOT && !FEATHER_ENABLE_INTERPRETER
inline constexpr auto SourceInputs = "program.fnc";
inline constexpr auto BinaryInputs = "program.fnc";
#elif FEATHER_ENABLE_AOT
inline constexpr auto SourceInputs = "program.fe|program.fbc|program.fnc";
inline constexpr auto BinaryInputs = "program.fbc|program.fnc";
#else
inline constexpr auto SourceInputs = "program.fe|program.fbc";
inline constexpr auto BinaryInputs = "program.fbc";
#endif
// 解析 --jit=off|auto|eager 命令行选项
inline JitMode ParseJitMode(const std::filesystem::path& Option)
{
    if (Option == "--jit=off")
        return JitMode::Off;
    if (Option == "--jit=auto")
        return JitMode::Auto;
    if (Option == "--jit=eager")
        return JitMode::Eager;
    throw std::invalid_argument("expected --jit=off, --jit=auto or --jit=eager");
}

#if FEATHER_ENABLE_AOT
using StaticModuleMap = std::unordered_map<std::string, std::shared_ptr<const Aot::NativeImage>>;
#endif

// 传递给 RunProgram 的运行期配置（JIT 模式、脚本参数、调试器控制器与 AOT 入口镜像/静态模块包）
struct RunOptions
{
    std::optional<JitMode> Mode;
    std::optional<std::filesystem::path> SyntaxPath;
    std::vector<std::string> Arguments;
#if FEATHER_ENABLE_DEBUGGER
    std::shared_ptr<VmDebugController> Debugger;
#endif
#if FEATHER_ENABLE_AOT
    std::shared_ptr<const Aot::NativeImage> EntryImage;
    std::shared_ptr<const StaticModuleMap> StaticModules;
#endif
};

// 解析运行参数：可选 --jit 选项、入口程序路径，以及可选 "--" 分隔后的脚本参数（未分隔时禁止以 -- 开头的脚本选项）
template <class Char> std::filesystem::path ParseRunArguments(int Count, Char** Args, int Index, RunOptions& Options)
{
    while (Index < Count)
    {
        auto Current = PathText(Args[Index]);
        if (Current.starts_with("--jit="))
        {
            Options.Mode = ParseJitMode(Args[Index++]);
        }
        else if (Current == "--syntax")
        {
            if (Index + 1 >= Count)
                throw std::invalid_argument("missing syntax config path after --syntax");
            Options.SyntaxPath = std::filesystem::path(Args[Index + 1]);
            Index += 2;
        }
        else if (Current.starts_with("--syntax="))
        {
            Options.SyntaxPath = std::filesystem::path(Current.substr(9));
            ++Index;
        }
        else
        {
            break;
        }
    }
    if (Index == Count)
        throw std::invalid_argument("missing program path");
    std::filesystem::path Program(Args[Index++]);
    bool Separated = Index < Count && std::filesystem::path(Args[Index]) == "--";
    if (Separated)
        ++Index;
    for (; Index < Count; ++Index)
    {
        auto Arg = PathText(Args[Index]);
        if (!Separated && Arg.starts_with("--"))
            throw std::invalid_argument("use -- before script options");
        Options.Arguments.push_back(std::move(Arg));
    }
    return Program;
}

// 创建 VM、挂载模块加载器与原生模块，并依次执行程序初始化器与 main 函数
int RunProgram(const CompiledProgram& Program, const std::filesystem::path& EntryPath, ModuleFileKind Kind,
               RunOptions Options = {});

} // namespace Feather::Cli
