#include "FncLoader.hpp"
#include "../Cli/Support.hpp"
#include "../FileModulePath.hpp"
#include <iostream>

extern "C" int FeatherAotMain(const FeatherAotBundle* Info) {
    try {
        auto Bundle = Feather::Aot::Bundle::Open(Info);
        auto Path = Feather::FileModulePath::FromUtf8(Bundle->EntryPath);
        return Feather::Cli::RunProgram(Bundle->Entry().Program, Path, Feather::Cli::ModuleFileKind::Bundled, {}, {}, Bundle);
    } catch (const std::exception& Error) {
        std::cerr << Error.what() << '\n';
        return 1;
    }
}
