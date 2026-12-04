#include "Linker.hpp"
#include "AotConfig.hpp"
#include "Format.hpp"
#include "../FileModulePath.hpp"
#include "../Cli/Support.hpp"
#include <llvm/IR/Constants.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Module.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/Support/Program.h>

namespace Feather::Aot {
ObjectTarget ConfigureTarget(llvm::Module& M, bool Standalone) {
    llvm::InitializeNativeTarget();
    llvm::InitializeNativeTargetAsmPrinter();
    llvm::Triple Triple(llvm::sys::getDefaultTargetTriple());
    std::string Error;
    const auto* Target = llvm::TargetRegistry::lookupTarget(Triple, Error);
    if (!Target) throw std::runtime_error(Error);
    std::unique_ptr<llvm::TargetMachine> Machine(Target->createTargetMachine(Triple, "generic", "",
        llvm::TargetOptions{}, llvm::Reloc::PIC_, {}, llvm::CodeGenOptLevel::Aggressive));
    if (!Machine) throw std::runtime_error("cannot create LLVM target machine");
    M.setTargetTriple(Triple);
    M.setDataLayout(Machine->createDataLayout());
    if (!Standalone && Triple.isOSWindows()) {
        // MSVC's COFF backend references this marker for floating-point operations.
        auto I32 = llvm::Type::getInt32Ty(M.getContext());
        new llvm::GlobalVariable(M, I32, true, llvm::GlobalValue::ExternalLinkage,
                                 llvm::ConstantInt::get(I32, 0), "_fltused");
    }
    return {std::move(Machine), CurrentTarget()};
}

void WriteObject(llvm::Module& M, llvm::TargetMachine& Machine, const std::filesystem::path& Path) {
    std::error_code Ec;
    llvm::raw_fd_ostream Output(FileModulePath::ToUtf8(Path), Ec, llvm::sys::fs::OF_None);
    if (Ec) throw std::system_error(Ec);
    llvm::legacy::PassManager Codegen;
    if (Machine.addPassesToEmitFile(Codegen, Output, nullptr, llvm::CodeGenFileType::ObjectFile))
        throw std::runtime_error("LLVM target cannot emit objects");
    Codegen.run(M);
    Output.close();
    if (Output.has_error()) throw std::system_error(Output.error());
}

void Link(const std::filesystem::path& Object, const std::filesystem::path& Output, bool Standalone) {
    std::vector<std::string> Args;
#ifdef _WIN32
    auto Linker = std::filesystem::path(FEATHER_LLD_PATH);
    if (Standalone && FEATHER_MSVC_LTCG) {
        auto Found = llvm::sys::findProgramByName("link.exe");
        if (!Found) throw std::runtime_error("MSVC LTCG archives require link.exe");
        Linker = *Found;
    } else if (!std::filesystem::is_regular_file(Linker)) {
        auto Found = llvm::sys::findProgramByName("lld-link");
        if (!Found) Found = llvm::sys::findProgramByName("link.exe");
        if (!Found) throw std::runtime_error("cannot locate lld-link or MSVC link.exe");
        Linker = *Found;
    }
    Args = {Cli::PathText(Linker), "/nologo", "/machine:x64", "/incremental:no",
        "/opt:ref", "/out:" + Cli::PathText(Output), Cli::PathText(Object)};
    if (Standalone) {
        if (FEATHER_MSVC_LTCG) Args.push_back("/ltcg:nostatus");
        const auto Sdk = Cli::DefaultModulePath().parent_path() / FEATHER_SDK_NAME;
        Args.insert(Args.end(), {Cli::PathText(Sdk), "/subsystem:console", "kernel32.lib", "user32.lib",
            "advapi32.lib", "shell32.lib", "ole32.lib", "uuid.lib", "ws2_32.lib"});
    } else {
        Args.insert(Args.end(), {"/dll", "/noentry", "/nodefaultlib", "/export:FeatherAotQueryModule"});
    }
#else
    if (Standalone) {
        auto Found = llvm::sys::findProgramByName("c++");
        if (!Found) Found = llvm::sys::findProgramByName("g++");
        if (!Found) Found = llvm::sys::findProgramByName("clang++");
        if (!Found) throw std::runtime_error("cannot locate C++ linker driver");
        const auto Sdk = Cli::DefaultModulePath().parent_path() / FEATHER_SDK_NAME;
        Args = {*Found, "-Wl,--gc-sections", "-o", Cli::PathText(Output), Cli::PathText(Object), Cli::PathText(Sdk)};
#ifdef FEATHER_ENABLE_FFI
        Args.push_back("-lffi");
#endif
        Args.insert(Args.end(), {"-ldl", "-lpthread"});
    } else {
        auto Linker = std::filesystem::path(FEATHER_LLD_PATH);
        if (!std::filesystem::is_regular_file(Linker)) {
            auto Found = llvm::sys::findProgramByName("ld.lld");
            if (!Found) Found = llvm::sys::findProgramByName("ld");
            if (!Found) throw std::runtime_error("cannot locate ld.lld or ld");
            Linker = *Found;
        }
        Args = {Cli::PathText(Linker), "-shared", "--gc-sections", "--no-undefined",
            "-o", Cli::PathText(Output), Cli::PathText(Object)};
    }
#endif
    std::vector<llvm::StringRef> Refs(Args.begin(), Args.end());
    std::string Error;
    if (llvm::sys::ExecuteAndWait(Args.front(), Refs, {}, {}, 0, 0, &Error) != 0)
        throw std::runtime_error("native linker failed" + (Error.empty() ? Error : ": " + Error));
}
}
