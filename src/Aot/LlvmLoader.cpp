// 实现 feather_llvm 插件的运行时动态加载与 C ABI 封装；仅搜索 featherc 相对目录，不回退到构建目录。
#include "LlvmLoader.h"
#include "LlvmAbi.h"

#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace Feather::Aot
{
namespace
{

constexpr std::size_t MaxSerializedBytes = 64 * 1024 * 1024;

std::string LibraryFilename()
{
#ifdef _WIN32
    return "feather_llvm.dll";
#elif defined(__APPLE__)
    return "libfeather_llvm.dylib";
#else
    return "libfeather_llvm.so";
#endif
}

std::string Utf8Path(const std::filesystem::path& Path)
{
    if (Path.empty())
        return {};
    auto Text = Path.u8string();
    return std::string(reinterpret_cast<const char*>(Text.data()), Text.size());
}

struct LoadedBackend
{
    void* Handle = nullptr;
    const FeatherLlvmBackendV1* Table = nullptr;
};

const FeatherLlvmBackendV1* LoadBackend(const std::filesystem::path& CompilerDir)
{
    static std::mutex Mutex;
    static LoadedBackend Cached;
    std::lock_guard Lock(Mutex);
    if (Cached.Table)
        return Cached.Table;

    const std::string LibName = LibraryFilename();
    std::vector<std::filesystem::path> Candidates;
    if (!CompilerDir.empty())
    {
        Candidates.push_back(CompilerDir / LibName);
        Candidates.push_back(CompilerDir / ".." / "lib" / LibName);
        Candidates.push_back(CompilerDir / ".." / "lib64" / LibName);
    }

    std::filesystem::path FoundPath;
    for (const auto& Candidate : Candidates)
    {
        std::error_code Ec;
        if (std::filesystem::is_regular_file(Candidate, Ec))
        {
            FoundPath = std::filesystem::canonical(Candidate);
            break;
        }
    }
    if (FoundPath.empty())
    {
        std::ostringstream Message;
        Message << "AOT compilation is unavailable: cannot find " << LibName << " (searched:";
        for (const auto& Candidate : Candidates)
            Message << ' ' << Utf8Path(Candidate);
        Message << ')';
        throw std::runtime_error(Message.str());
    }

#ifdef _WIN32
    auto* Handle = static_cast<void*>(
        LoadLibraryExW(FoundPath.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS));
    if (!Handle)
        throw std::runtime_error("AOT compilation is unavailable: cannot load " + Utf8Path(FoundPath) +
                                 " (Windows error " + std::to_string(GetLastError()) + ")");
    auto* RawSymbol = GetProcAddress(static_cast<HMODULE>(Handle), FeatherLlvmEntryName);
#else
    auto* Handle = dlopen(FoundPath.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!Handle)
        throw std::runtime_error("AOT compilation is unavailable: cannot load " + Utf8Path(FoundPath) + ": " +
                                 dlerror());
    auto* RawSymbol = dlsym(Handle, FeatherLlvmEntryName);
#endif

    auto Query = reinterpret_cast<FeatherQueryLlvmBackendFn>(RawSymbol);
    const auto* Table = Query ? Query() : nullptr;
    if (!Table || Table->AbiVersion != FeatherLlvmAbiVersion || Table->StructSize < sizeof(FeatherLlvmBackendV1) ||
        !Table->CompileModule || !Table->CompileStandalone || !Table->FreeString)
    {
#ifdef _WIN32
        FreeLibrary(static_cast<HMODULE>(Handle));
#else
        dlclose(Handle);
#endif
        throw std::runtime_error("incompatible feather_llvm plugin ABI: " + Utf8Path(FoundPath));
    }

    Cached.Handle = Handle;
    Cached.Table = Table;
    return Table;
}

struct PackedEmitOptions
{
    std::string MainLibUtf8;
    std::string ExtraLibsUtf8;
    FeatherLlvmEmitOptions Raw{};
};

PackedEmitOptions PackOptions(const EmitOptions& Options)
{
    PackedEmitOptions Out;
    Out.MainLibUtf8 = Utf8Path(Options.MainLib);
    for (std::size_t I = 0; I < Options.ExtraLibs.size(); ++I)
    {
        if (I > 0)
            Out.ExtraLibsUtf8.push_back(';');
        Out.ExtraLibsUtf8 += Utf8Path(Options.ExtraLibs[I]);
    }
    Out.Raw = {
        Options.DumpFunction.c_str(),
        Options.Cpu.c_str(),
        Options.KeepBytecode ? std::uint8_t{1} : std::uint8_t{0},
        Out.MainLibUtf8.c_str(),
        Out.ExtraLibsUtf8.c_str(),
        Options.GuiSubsystem ? std::uint8_t{1} : std::uint8_t{0},
    };
    return Out;
}

void ThrowIfFailed(const FeatherLlvmBackendV1* Backend, int Status, char* ErrorMessage, const char* Fallback)
{
    if (Status == 0)
        return;
    std::string Text = (ErrorMessage && ErrorMessage[0] != '\0') ? std::string(ErrorMessage) : std::string(Fallback);
    if (ErrorMessage)
        Backend->FreeString(ErrorMessage);
    throw std::runtime_error(std::move(Text));
}

} // namespace

void CompileViaLlvm(const CompiledProgram& Program, std::string_view ModuleName, const std::filesystem::path& Output,
                    const std::filesystem::path& CompilerDir, const EmitOptions& Options)
{
    const auto* Backend = LoadBackend(CompilerDir);
    auto Bytes = SerializeProgram(Program, MaxSerializedBytes);
    std::string Name(ModuleName);
    std::string OutputUtf8 = Utf8Path(Output);
    auto Packed = PackOptions(Options);
    char* ErrorMessage = nullptr;
    int Status = Backend->CompileModule(Bytes.data(), Bytes.size(), Name.c_str(), OutputUtf8.c_str(), &Packed.Raw,
                                        &ErrorMessage);
    ThrowIfFailed(Backend, Status, ErrorMessage, "LLVM AOT compilation failed");
}

void CompileStandaloneViaLlvm(std::span<const BundleUnit> Modules, const std::filesystem::path& Output,
                              const std::filesystem::path& RuntimeDir, const std::filesystem::path& CompilerDir,
                              const EmitOptions& Options)
{
    const auto* Backend = LoadBackend(CompilerDir);
    std::vector<std::vector<std::uint8_t>> Serialized;
    Serialized.reserve(Modules.size());
    std::vector<FeatherLlvmBundleUnit> Units;
    Units.reserve(Modules.size());
    for (const auto& Unit : Modules)
    {
        Serialized.push_back(SerializeProgram(Unit.Program, MaxSerializedBytes));
        const auto& Buffer = Serialized.back();
        Units.push_back({Unit.ModuleId.c_str(), Buffer.data(), Buffer.size()});
    }
    std::string OutputUtf8 = Utf8Path(Output);
    std::string RuntimeDirUtf8 = Utf8Path(RuntimeDir);
    std::string CompilerDirUtf8 = Utf8Path(CompilerDir);
    auto Packed = PackOptions(Options);
    char* ErrorMessage = nullptr;
    int Status = Backend->CompileStandalone(Units.data(), Units.size(), OutputUtf8.c_str(), RuntimeDirUtf8.c_str(),
                                            CompilerDirUtf8.c_str(), &Packed.Raw, &ErrorMessage);
    ThrowIfFailed(Backend, Status, ErrorMessage, "standalone AOT build failed");
}

} // namespace Feather::Aot
