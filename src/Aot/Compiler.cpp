// 实现 AOT 顶层编译流水线：在临时工作目录中发射目标文件、调用链接器生成 .fnc 并原子重命名输出。
#include "Compiler.h"
#include "Linker.h"
#include "LlvmEmitter.h"
#include <random>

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
        std::random_device Random;
        do
        {
            Path = Parent / (".feather-aot-" + std::to_string(Random()));
        } while (!std::filesystem::create_directory(Path));
    }

    ~WorkDirectory()
    {
        std::error_code Error;
        std::filesystem::remove_all(Path, Error);
    }
};
} // namespace

void Compile(const CompiledProgram& Program, std::string_view ModuleName, const std::filesystem::path& Output,
             const EmitOptions& Options)
{
    WorkDirectory Work(Output.parent_path());
    auto Object = Work.Path / "module.o";
    auto Artifact = Work.Path / "module.fnc";
    EmitObject(Program, ModuleName, Object, Options);
    Link(Object, Artifact);
    std::filesystem::rename(Artifact, Output);
}
} // namespace Feather::Aot
