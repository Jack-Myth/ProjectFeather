// feather_llvm 动态插件入口：通过纯 C ABI 暴露 LLVM AOT 编译能力，隔离 LLVM 依赖与 C++ 异常边界。
#include "Compiler.h"
#include "LlvmAbi.h"

#include <Feather/Export.h>

#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace
{

char* DuplicateMessage(std::string_view Message) noexcept
{
    auto* Buffer = static_cast<char*>(std::malloc(Message.size() + 1));
    if (!Buffer)
        return nullptr;
    if (!Message.empty())
        std::memcpy(Buffer, Message.data(), Message.size());
    Buffer[Message.size()] = '\0';
    return Buffer;
}

void WriteError(char** OutError, std::string_view Message) noexcept
{
    if (OutError)
        *OutError = DuplicateMessage(Message);
}

void FreeStringImpl(char* Text) noexcept
{
    std::free(Text);
}

std::filesystem::path PathFromUtf8(const char* Text)
{
    if (!Text || Text[0] == '\0')
        return {};
    std::u8string_view View(reinterpret_cast<const char8_t*>(Text));
    return std::filesystem::path(View);
}

Feather::Aot::EmitOptions ReadOptions(const FeatherLlvmEmitOptions* Raw)
{
    Feather::Aot::EmitOptions Options;
    if (!Raw)
        return Options;
    if (Raw->DumpFunction)
        Options.DumpFunction = Raw->DumpFunction;
    if (Raw->Cpu && Raw->Cpu[0] != '\0')
        Options.Cpu = Raw->Cpu;
    Options.KeepBytecode = Raw->KeepBytecode != 0;
    if (Raw->MainLibUtf8 && Raw->MainLibUtf8[0] != '\0')
        Options.MainLib = PathFromUtf8(Raw->MainLibUtf8);
    if (Raw->ExtraLibsUtf8 && Raw->ExtraLibsUtf8[0] != '\0')
    {
        std::string_view List(Raw->ExtraLibsUtf8);
        while (!List.empty())
        {
            const auto Sep = List.find(';');
            auto Item = Sep == List.npos ? List : List.substr(0, Sep);
            if (!Item.empty())
            {
                std::string Copy(Item);
                Options.ExtraLibs.push_back(PathFromUtf8(Copy.c_str()));
            }
            if (Sep == List.npos)
                break;
            List.remove_prefix(Sep + 1);
        }
    }
    Options.GuiSubsystem = Raw->GuiSubsystem != 0;
    return Options;
}

int CompileModuleImpl(const std::uint8_t* ProgramBytes, std::size_t ProgramSize, const char* ModuleName,
                      const char* OutputPathUtf8, const FeatherLlvmEmitOptions* Options, char** ErrorMessage)
{
    if (ErrorMessage)
        *ErrorMessage = nullptr;
    try
    {
        if (!ProgramBytes || ProgramSize == 0)
            throw std::invalid_argument("missing serialized program bytes for AOT compilation");
        if (!OutputPathUtf8 || OutputPathUtf8[0] == '\0')
            throw std::invalid_argument("missing output path for AOT compilation");
        auto Program = Feather::DeserializeProgram(std::span<const std::uint8_t>(ProgramBytes, ProgramSize));
        std::string_view Name = ModuleName ? std::string_view(ModuleName) : std::string_view{};
        Feather::Aot::Compile(Program, Name, PathFromUtf8(OutputPathUtf8), ReadOptions(Options));
        return 0;
    }
    catch (const std::exception& Error)
    {
        WriteError(ErrorMessage, Error.what());
        return 1;
    }
    catch (...)
    {
        WriteError(ErrorMessage, "unknown error during LLVM AOT compilation");
        return 1;
    }
}

int CompileStandaloneImpl(const FeatherLlvmBundleUnit* Units, std::size_t UnitCount, const char* OutputPathUtf8,
                          const char* RuntimeDirUtf8, const char* CompilerDirUtf8,
                          const FeatherLlvmEmitOptions* Options, char** ErrorMessage)
{
    if (ErrorMessage)
        *ErrorMessage = nullptr;
    try
    {
        if (!Units || UnitCount == 0)
            throw std::invalid_argument("cannot build standalone executable without an entry module");
        if (!OutputPathUtf8 || OutputPathUtf8[0] == '\0')
            throw std::invalid_argument("missing output path for standalone build");
        std::vector<Feather::Aot::BundleUnit> Bundle;
        Bundle.reserve(UnitCount);
        for (std::size_t I = 0; I < UnitCount; ++I)
        {
            if (!Units[I].ProgramBytes || Units[I].ProgramSize == 0)
                throw std::invalid_argument("missing serialized module bytes in standalone bundle");
            auto Program = Feather::DeserializeProgram(
                std::span<const std::uint8_t>(Units[I].ProgramBytes, Units[I].ProgramSize));
            std::string ModuleId = Units[I].ModuleId ? Units[I].ModuleId : "";
            Bundle.push_back({std::move(ModuleId), std::move(Program)});
        }
        Feather::Aot::CompileExecutable(Bundle, PathFromUtf8(OutputPathUtf8), PathFromUtf8(RuntimeDirUtf8),
                                        PathFromUtf8(CompilerDirUtf8), ReadOptions(Options));
        return 0;
    }
    catch (const std::exception& Error)
    {
        WriteError(ErrorMessage, Error.what());
        return 1;
    }
    catch (...)
    {
        WriteError(ErrorMessage, "unknown error during standalone AOT build");
        return 1;
    }
}

constexpr FeatherLlvmBackendV1 BackendTable = {
    FeatherLlvmAbiVersion,
    static_cast<std::uint32_t>(sizeof(FeatherLlvmBackendV1)),
    &CompileModuleImpl,
    &CompileStandaloneImpl,
    &FreeStringImpl,
};

} // namespace

extern "C" FEATHER_NATIVE_EXPORT const FeatherLlvmBackendV1* FeatherQueryLlvmBackend()
{
    return &BackendTable;
}
