#include "Linker.h"
#include "AotConfig.h"
#include "Format.h"
#include <Feather/FileModulePath.hpp>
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
ObjectTarget ConfigureTarget(llvm::Module& M) {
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
    if (Triple.isOSWindows()) {
        // A freestanding image has no CRT to provide the x64 stack probe.
        // RAX is the frame size. Touch every guard page before the caller
        // adjusts RSP, preserving its argument registers and the size in RAX.
        llvm::InitializeNativeTargetAsmParser();
        M.appendModuleInlineAsm(R"asm(
            .text
            .p2align 4
            .globl __chkstk
        __chkstk:
            leaq 8(%rsp), %r11
            movq %rax, %r10
        .Lfeather_probe_page:
            cmpq $4096, %r10
            jbe .Lfeather_probe_last
            subq $4096, %r11
            testb $0, (%r11)
            subq $4096, %r10
            jmp .Lfeather_probe_page
        .Lfeather_probe_last:
            subq %r10, %r11
            testb $0, (%r11)
            retq
        )asm");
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

void Link(const std::filesystem::path& Object, const std::filesystem::path& Output) {
    std::vector<std::string> Args;
#ifdef _WIN32
    auto Linker = std::filesystem::path(FEATHER_LLD_PATH);
    if (!std::filesystem::is_regular_file(Linker)) {
        auto Found = llvm::sys::findProgramByName("lld-link");
        if (!Found) Found = llvm::sys::findProgramByName("link.exe");
        if (!Found) throw std::runtime_error("cannot locate lld-link or MSVC link.exe");
        Linker = *Found;
    }
    Args = {FileModulePath::ToUtf8(Linker), "/nologo", "/machine:x64", "/incremental:no",
        "/opt:ref", "/out:" + FileModulePath::ToUtf8(Output), FileModulePath::ToUtf8(Object)};
    Args.insert(Args.end(), {"/dll", "/noentry", "/nodefaultlib", "/export:FeatherAotQueryModule"});
#else
    auto Linker = std::filesystem::path(FEATHER_LLD_PATH);
    if (!std::filesystem::is_regular_file(Linker)) {
        auto Found = llvm::sys::findProgramByName("ld.lld");
        if (!Found) Found = llvm::sys::findProgramByName("ld");
        if (!Found) throw std::runtime_error("cannot locate ld.lld or ld");
        Linker = *Found;
    }
    Args = {FileModulePath::ToUtf8(Linker), "-shared", "--gc-sections", "--no-undefined",
        "-o", FileModulePath::ToUtf8(Output), FileModulePath::ToUtf8(Object)};
#endif
    std::vector<llvm::StringRef> Refs(Args.begin(), Args.end());
    std::string Error;
    if (llvm::sys::ExecuteAndWait(Args.front(), Refs, {}, {}, 0, 0, &Error) != 0)
        throw std::runtime_error("native linker failed" + (Error.empty() ? Error : ": " + Error));
}
}
