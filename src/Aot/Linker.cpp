// 实现 AOT 的 LLVM TargetMachine 配置、Windows 独立镜像栈探测（__chkstk）注入、
// 目标文件发射与平台链接器调用（生成无默认库依赖的 .fnc 动态库）。
#include "Linker.h"
#include "AotConfig.h"
#include "Cpu.h"
#include "Format.h"
#include <Feather/FileModulePath.hpp>
#include <llvm/IR/Constants.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Module.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <cstdlib>

namespace Feather::Aot
{
ObjectTarget ConfigureTarget(llvm::Module& M, std::string_view Cpu, bool Freestanding)
{
    llvm::InitializeNativeTarget();
    llvm::InitializeNativeTargetAsmPrinter();
    llvm::Triple Triple(llvm::sys::getDefaultTargetTriple());
    std::string Error;
    const auto* Target = llvm::TargetRegistry::lookupTarget(Triple, Error);
    if (!Target)
        throw std::runtime_error(Error);
    uint32_t Level = 1;
    std::string Tune;
    if (Cpu == "native")
    {
        Level = HostIsaLevel();
        Tune = llvm::sys::getHostCPUName().str();
    }
    else if (Cpu == "x86-64-v3")
        Level = 3;
    else if (Cpu != "generic")
        throw std::invalid_argument("unknown AOT CPU");
    const auto Arch = Level > 1 ? "x86-64-v" + std::to_string(Level) : "generic";
    std::unique_ptr<llvm::TargetMachine> Machine(Target->createTargetMachine(
        Triple, Arch, "", llvm::TargetOptions{}, llvm::Reloc::PIC_, {}, llvm::CodeGenOptLevel::Aggressive));
    if (!Machine)
        throw std::runtime_error("cannot create LLVM target machine");
    M.setTargetTriple(Triple);
    M.setDataLayout(Machine->createDataLayout());
    if (Triple.isOSWindows() && Freestanding)
    {
        // 独立（freestanding）原生镜像不链接 CRT，因此需要内联提供 x64 栈探测函数 __chkstk：
        // RAX 传入所需栈帧大小，在调用方调整 RSP 前按 4 KiB 步长触碰每个保护页，并保持参数寄存器与 RAX 不变。
        llvm::InitializeNativeTargetAsmParser();
        M.appendModuleInlineAsm(llvm::StringRef(R"asm(
            .text
            .p2align 4
            .globl __chkstk
        __chkstk:
            pushq %r10
            pushq %r11
            leaq 24(%rsp), %r11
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
            popq %r11
            popq %r10
            retq
        )asm"));
        // MSVC COFF 后端在生成浮点代码时会引用 _fltused 外部符号
        auto I32 = llvm::Type::getInt32Ty(M.getContext());
        new llvm::GlobalVariable(M, I32, true, llvm::GlobalValue::ExternalLinkage, llvm::ConstantInt::get(I32, 0),
                                 "_fltused");
    }
    return {std::move(Machine), CurrentTarget(), Level, std::move(Tune)};
}

bool MatchesDump(std::string_view Symbol, std::string_view Function)
{
    if (Function == "*")
        return true;
    if (!Symbol.starts_with(Function))
        return false;
    Symbol.remove_prefix(Function.size());
    for (auto Suffix : {".ssa", ".direct", ".callback", ".resume", ".entry"})
        if (Symbol.starts_with(Suffix))
            return true;
    return false;
}

void DumpAssembly(llvm::Module& M, llvm::TargetMachine& Machine, std::string_view Function)
{
    // 在克隆副本上运行完整模块代码生成，避免后端机器 pass 修改原模块 IR
    auto Copy = llvm::CloneModule(M);
    llvm::SmallVector<char, 0> Bytes;
    llvm::raw_svector_ostream Output(Bytes);
    llvm::legacy::PassManager Codegen;
    Machine.Options.MCOptions.AsmVerbose = true;
    if (Machine.addPassesToEmitFile(Codegen, Output, nullptr, llvm::CodeGenFileType::AssemblyFile))
        throw std::runtime_error("LLVM target cannot emit assembly");
    Codegen.run(*Copy);
    llvm::errs() << "Target assembly\n";
    llvm::StringRef Lines(Bytes.data(), Bytes.size());
    if (Function == "*")
    {
        llvm::errs() << Lines;
        return;
    }
    bool Selected = false;
    while (!Lines.empty())
    {
        auto [Line, Rest] = Lines.split('\n');
        Lines = Rest;
        constexpr llvm::StringLiteral Begin = "-- Begin function ";
        if (auto Pos = Line.find(Begin); Pos != Line.npos)
            Selected = MatchesDump(Line.drop_front(Pos + Begin.size()).trim(), Function);
        if (Selected)
            llvm::errs() << Line << '\n';
        if (Line.contains("-- End function"))
            Selected = false;
    }
}

void WriteObject(llvm::Module& M, llvm::TargetMachine& Machine, const std::filesystem::path& Path)
{
    std::error_code Ec;
    llvm::raw_fd_ostream Output(FileModulePath::ToUtf8(Path), Ec, llvm::sys::fs::OF_None);
    if (Ec)
        throw std::system_error(Ec);
    llvm::legacy::PassManager Codegen;
    if (Machine.addPassesToEmitFile(Codegen, Output, nullptr, llvm::CodeGenFileType::ObjectFile))
        throw std::runtime_error("LLVM target cannot emit objects");
    Codegen.run(M);
    Output.close();
    if (Output.has_error())
        throw std::system_error(Output.error());
}

// 调用本地链接器生成独立共享库：Windows 下禁用入口与默认库并仅导出 FeatherAotQueryModule；Linux
// 下启用段回收与未定义符号检查
void Link(const std::filesystem::path& Object, const std::filesystem::path& Output)
{
    std::vector<std::string> Args;
#ifdef _WIN32
    auto Linker = std::filesystem::path(FEATHER_LLD_PATH);
    if (!std::filesystem::is_regular_file(Linker))
    {
        auto Found = llvm::sys::findProgramByName("lld-link");
        if (!Found)
            Found = llvm::sys::findProgramByName("link.exe");
        if (!Found)
            throw std::runtime_error("cannot locate lld-link or MSVC link.exe");
        Linker = *Found;
    }
    Args = {FileModulePath::ToUtf8(Linker),
            "/nologo",
            "/machine:x64",
            "/incremental:no",
            "/opt:ref",
            "/opt:icf",
            "/out:" + FileModulePath::ToUtf8(Output),
            FileModulePath::ToUtf8(Object)};
    Args.insert(Args.end(), {"/dll", "/noentry", "/nodefaultlib", "/export:FeatherAotQueryModule"});
#else
    auto Linker = std::filesystem::path(FEATHER_LLD_PATH);
    if (!std::filesystem::is_regular_file(Linker))
    {
        auto Found = llvm::sys::findProgramByName("ld.lld");
        if (!Found)
            Found = llvm::sys::findProgramByName("ld");
        if (!Found)
            throw std::runtime_error("cannot locate ld.lld or ld");
        Linker = *Found;
    }
    Args = {FileModulePath::ToUtf8(Linker),
            "-shared",
            "--gc-sections",
            "--no-undefined",
            "-o",
            FileModulePath::ToUtf8(Output),
            FileModulePath::ToUtf8(Object)};
#endif
    std::vector<llvm::StringRef> Refs(Args.begin(), Args.end());
    std::string Error;
    if (llvm::sys::ExecuteAndWait(Args.front(), Refs, {}, {}, 0, 0, &Error) != 0)
        throw std::runtime_error("native linker failed" + (Error.empty() ? Error : ": " + Error));
}

void LinkExecutable(const std::filesystem::path& Object, const std::filesystem::path& ExeMainLib,
                    const std::filesystem::path& RuntimeLib, const std::filesystem::path& Output,
                    std::span<const std::filesystem::path> ExtraLibs, bool GuiSubsystem)
{
    std::vector<std::string> Args;
#ifdef _WIN32
    auto Linker = std::filesystem::path(FEATHER_LLD_PATH);
    if (!std::filesystem::is_regular_file(Linker))
    {
        auto Found = llvm::sys::findProgramByName("lld-link");
        if (!Found)
            Found = llvm::sys::findProgramByName("link.exe");
        if (!Found)
            throw std::runtime_error("cannot locate lld-link or MSVC link.exe");
        Linker = *Found;
    }
    Args = {FileModulePath::ToUtf8(Linker),
            "/nologo",
            "/machine:x64",
            "/incremental:no",
            "/release",
            "/opt:ref",
            "/opt:icf",
            GuiSubsystem ? "/subsystem:windows" : "/subsystem:console",
            GuiSubsystem ? "/include:wWinMain" : "/include:wmain",
            "/out:" + FileModulePath::ToUtf8(Output),
            FileModulePath::ToUtf8(Object),
            FileModulePath::ToUtf8(ExeMainLib),
            FileModulePath::ToUtf8(RuntimeLib)};
    for (const auto& Extra : ExtraLibs)
        Args.push_back(FileModulePath::ToUtf8(Extra));
    Args.insert(Args.end(), {"kernel32.lib", "user32.lib", "gdi32.lib", "winspool.lib", "shell32.lib", "ole32.lib",
                             "oleaut32.lib", "uuid.lib", "comdlg32.lib", "advapi32.lib"});
    char* RawLibEnv = nullptr;
    size_t RawLibLen = 0;
    const bool HasLibEnv = _dupenv_s(&RawLibEnv, &RawLibLen, "LIB") == 0 && RawLibEnv && *RawLibEnv;
    std::unique_ptr<char, decltype(&std::free)> LibEnvGuard(RawLibEnv, &std::free);
    if (!HasLibEnv)
    {
        std::string_view Paths = FEATHER_WINDOWS_LIB_PATHS;
        while (!Paths.empty())
        {
            const auto Sep = Paths.find(';');
            const auto Entry = Sep == Paths.npos ? Paths : Paths.substr(0, Sep);
            if (!Entry.empty() && std::filesystem::is_directory(FileModulePath::FromUtf8(Entry)))
                Args.push_back("/libpath:" + std::string(Entry));
            if (Sep == Paths.npos)
                break;
            Paths.remove_prefix(Sep + 1);
        }
    }
#else
    (void)GuiSubsystem;
    auto Driver = llvm::sys::findProgramByName("c++");
    if (!Driver)
        Driver = llvm::sys::findProgramByName("clang++");
    if (!Driver)
        Driver = llvm::sys::findProgramByName("g++");
    if (!Driver)
        throw std::runtime_error("cannot locate C++ linker driver (c++, clang++, or g++)");
    Args = {*Driver,
            "-Wl,--gc-sections",
            "-u",
            "main",
            "-o",
            FileModulePath::ToUtf8(Output),
            FileModulePath::ToUtf8(Object),
            FileModulePath::ToUtf8(ExeMainLib),
            FileModulePath::ToUtf8(RuntimeLib)};
    for (const auto& Extra : ExtraLibs)
        Args.push_back(FileModulePath::ToUtf8(Extra));
    Args.insert(Args.end(), {"-ldl", "-lpthread"});
#endif
    std::vector<llvm::StringRef> Refs(Args.begin(), Args.end());
    std::string Error;
    if (llvm::sys::ExecuteAndWait(Args.front(), Refs, {}, {}, 0, 0, &Error) != 0)
        throw std::runtime_error("executable linker failed" + (Error.empty() ? Error : ": " + Error));
}
} // namespace Feather::Aot
