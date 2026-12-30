// 独立 AOT 可执行文件入口：从静态链接的多模块镜像包（FeatherAotQueryStaticBundle）启动无解释器 VM，
// 并将命令行参数直接透传给脚本的 os.Args()。
#include "Support.h"
#include <Feather/Aot.h>
#include <iostream>
#include <memory>

extern "C" const FeatherAotHeader* FeatherAotQueryStaticBundle();

#ifdef _WIN32
int wmain(int ArgCount, wchar_t** Arguments)
{
#else
int main(int ArgCount, char** Arguments)
{
#endif
    try
    {
        auto Bundle = Feather::Aot::NativeBundle::OpenStatic(FeatherAotQueryStaticBundle());
        Feather::Cli::RunOptions Options;
        Options.EntryImage = Bundle.Entry;
        if (!Bundle.Modules.empty())
        {
            auto Map = std::make_shared<Feather::Cli::StaticModuleMap>();
            Map->reserve(Bundle.Modules.size());
            for (auto& [Id, Image] : Bundle.Modules)
                Map->emplace(std::move(Id), std::move(Image));
            Options.StaticModules = std::move(Map);
        }
        Options.Arguments.reserve(ArgCount > 1 ? static_cast<size_t>(ArgCount - 1) : 0);
        for (int I = 1; I < ArgCount; ++I)
            Options.Arguments.push_back(Feather::Cli::PathText(Arguments[I]));
        return Feather::Cli::RunProgram(Bundle.Entry->Program, Feather::Cli::ExecutablePath(),
                                        Feather::Cli::ModuleFileKind::Native, std::move(Options));
    }
    catch (const std::exception& Failure)
    {
        std::cerr << "feather: " << Failure.what() << '\n';
        return 1;
    }
}
