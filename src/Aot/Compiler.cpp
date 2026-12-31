// 实现 AOT 顶层编译流水线：在临时工作目录中发射目标文件、调用链接器生成 .fnc 或独立可执行文件并原子重命名输出。
#include "Compiler.h"
#include "AotConfig.h"
#include "Linker.h"
#include "LlvmEmitter.h"
#include <random>
#include <sstream>

namespace Feather::Aot
{
namespace
{
// RAII 临时工作目录，确保编译成功或异常退出时自动清理中间目标文件
struct WorkDirectory
{
    std::filesystem::path Path;

    explicit WorkDirectory(const std::filesystem::path& Parent)
    {
        auto Base = Parent.empty() ? std::filesystem::path(".") : Parent;
        std::filesystem::create_directories(Base);
        std::random_device Random;
        do
        {
            Path = Base / (".feather-aot-" + std::to_string(Random()));
        } while (!std::filesystem::create_directory(Path));
    }

    ~WorkDirectory()
    {
        std::error_code Error;
        std::filesystem::remove_all(Path, Error);
    }
};

struct RuntimeLibraries
{
    std::filesystem::path Runtime;
    std::filesystem::path ExeMain;
};

RuntimeLibraries LocateRuntimeLibraries(const std::filesystem::path& ExplicitDir,
                                        const std::filesystem::path& CompilerDir,
                                        const std::filesystem::path& CustomMainLib)
{
    std::vector<std::filesystem::path> Candidates;
    if (!ExplicitDir.empty())
        Candidates.push_back(ExplicitDir);
    if (!CompilerDir.empty())
    {
        Candidates.push_back(CompilerDir);
        Candidates.push_back(CompilerDir / ".." / "lib");
    }
    const std::string BuildDir = FEATHER_BUILD_LIB_DIR;
    if (!BuildDir.empty())
        Candidates.emplace_back(BuildDir);

    if (!CustomMainLib.empty())
    {
        if (!std::filesystem::is_regular_file(CustomMainLib))
            throw std::runtime_error("cannot locate custom main library: " + CustomMainLib.string());
        for (const auto& Dir : Candidates)
        {
            auto Runtime = Dir / "libfeather_runtime.a";
            if (std::filesystem::is_regular_file(Runtime))
                return {std::filesystem::absolute(Runtime), std::filesystem::absolute(CustomMainLib)};
        }
        std::ostringstream Message;
        Message << "cannot locate libfeather_runtime.a (searched:";
        for (const auto& Dir : Candidates)
            Message << ' ' << Dir.string();
        Message << ')';
        throw std::runtime_error(Message.str());
    }

    for (const auto& Dir : Candidates)
    {
        auto Runtime = Dir / "libfeather_runtime.a";
        auto ExeMain = Dir / "libfeather_exe_main.a";
        if (std::filesystem::is_regular_file(Runtime) && std::filesystem::is_regular_file(ExeMain))
            return {std::filesystem::absolute(Runtime), std::filesystem::absolute(ExeMain)};
    }
    std::ostringstream Message;
    Message << "cannot locate libfeather_runtime.a and libfeather_exe_main.a (searched:";
    for (const auto& Dir : Candidates)
        Message << ' ' << Dir.string();
    Message << ')';
    throw std::runtime_error(Message.str());
}

void ReplaceFile(const std::filesystem::path& Source, const std::filesystem::path& Destination)
{
    std::error_code Ec;
    if (std::filesystem::exists(Destination, Ec))
        std::filesystem::remove(Destination);
    std::filesystem::rename(Source, Destination);
}
} // namespace

void Compile(const CompiledProgram& Program, std::string_view ModuleName, const std::filesystem::path& Output,
             const EmitOptions& Options)
{
    WorkDirectory Work(Output.parent_path());
    auto Object = Work.Path / "module.o";
    auto Artifact = Work.Path / "module.fnc";
    EmitObject(Program, ModuleName, Object, Options);
    Link(Object, Artifact);
    ReplaceFile(Artifact, Output);
}

void CompileExecutable(std::span<const BundleUnit> Modules, const std::filesystem::path& Output,
                       const std::filesystem::path& RuntimeDir, const std::filesystem::path& CompilerDir,
                       const EmitOptions& Options)
{
    if (Modules.empty())
        throw std::invalid_argument("cannot build executable without an entry module");
    auto Libs = LocateRuntimeLibraries(RuntimeDir, CompilerDir, Options.MainLib);
    WorkDirectory Work(Output.parent_path());
    auto Object = Work.Path / "bundle.o";
#ifdef _WIN32
    auto Artifact = Work.Path / "program.exe";
#else
    auto Artifact = Work.Path / "program";
#endif
    EmitBundleObject(Modules, Object, Options);
    LinkExecutable(Object, Libs.ExeMain, Libs.Runtime, Artifact, Options.ExtraLibs, Options.GuiSubsystem);
    ReplaceFile(Artifact, Output);
}
} // namespace Feather::Aot
