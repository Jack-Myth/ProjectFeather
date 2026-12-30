// Feather CLI 文件与源码加载实现：提供跨平台可执行文件定位、UTF-8 路径转换、二进制/源码读写及带缓存的递归编译。
#include "Support.h"
#include "NativeModules.h"
#ifdef FEATHER_CLI_SOURCE_LOADER
#include "ExternalLoader.h"
#include <Feather/Compiler.h>
#endif

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#include <fstream>
#include <map>
#include <set>
#include <unordered_set>
#include <Feather/FileModulePath.hpp>
#include <stdexcept>

namespace Feather::Cli
{

// 获取当前 CLI 可执行文件的规范路径（Windows/macOS/Linux 平台各自实现）
std::filesystem::path ExecutablePath()
{
#ifdef _WIN32
    std::wstring Buffer(260, L'\0');
    while (true)
    {
        auto Count = GetModuleFileNameW(nullptr, Buffer.data(), static_cast<DWORD>(Buffer.size()));
        if (!Count)
            throw std::runtime_error("cannot find executable path");
        if (Count < Buffer.size())
        {
            Buffer.resize(Count);
            return std::filesystem::path(Buffer);
        }
        Buffer.resize(Buffer.size() * 2);
    }
#elif defined(__APPLE__)
    std::uint32_t Length = 0;
    _NSGetExecutablePath(nullptr, &Length);
    std::string Buffer(Length, '\0');
    if (_NSGetExecutablePath(Buffer.data(), &Length) != 0)
        throw std::runtime_error("cannot find executable path");
    return std::filesystem::canonical(Buffer.c_str());
#else
    return std::filesystem::read_symlink("/proc/self/exe");
#endif
}

// 返回默认内置模块搜索目录（与可执行文件同级的 modules 目录）
std::filesystem::path DefaultModulePath()
{
    return ExecutablePath().parent_path() / "modules";
}

// 返回默认语法配置搜索目录（与可执行文件同级的 syntaxes 目录）
std::filesystem::path DefaultSyntaxPath()
{
    return ExecutablePath().parent_path() / "syntaxes";
}

// 按基准目录及默认 syntaxes 目录解析语法配置（`// <!syntax ...>` 或 `--syntax`）路径
std::filesystem::path ResolveSyntaxConfigPath(const std::filesystem::path& BaseDir, std::string_view Spec)
{
    if (Spec.size() >= 2 && ((Spec.front() == '"' && Spec.back() == '"') || (Spec.front() == '\'' && Spec.back() == '\'')))
        Spec = Spec.substr(1, Spec.size() - 2);
    if (Spec.empty() || Spec.find('\0') != std::string_view::npos)
        throw std::runtime_error("invalid syntax config specifier");
    auto TryCandidate = [](std::filesystem::path Candidate) -> std::optional<std::filesystem::path>
    {
        if (std::filesystem::is_regular_file(Candidate))
            return Candidate;
        if (Candidate.extension() != ".fgrammar")
        {
            Candidate += ".fgrammar";
            if (std::filesystem::is_regular_file(Candidate))
                return Candidate;
        }
        return {};
    };
    auto Rel = FileModulePath::FromUtf8(Spec);
    if (auto Found = TryCandidate(Rel.is_absolute() ? Rel : (BaseDir / Rel)))
        return *Found;
    if (!Rel.is_absolute() && !Spec.starts_with("./") && !Spec.starts_with("../"))
    {
        if (auto Found = TryCandidate(DefaultSyntaxPath() / Rel))
            return *Found;
    }
    throw std::runtime_error("cannot find syntax config: " + std::string(Spec));
}

std::string PathText(const std::filesystem::path& Path)
{
    return FileModulePath::ToUtf8(Path);
}

// 读取文件全部字节并限制大小不超过 MaxFileBytes
std::vector<std::uint8_t> ReadFile(const std::filesystem::path& Path)
{
    std::ifstream Input(Path, std::ios::binary | std::ios::ate);
    if (!Input)
        throw std::runtime_error("cannot open input file");
    auto End = Input.tellg();
    if (End < 0 || static_cast<std::uintmax_t>(End) > MaxFileBytes)
        throw std::runtime_error("input file exceeds 64 MiB limit");
    std::vector<std::uint8_t> Bytes(static_cast<std::size_t>(End));
    Input.seekg(0);
    if (!Bytes.empty())
        Input.read(reinterpret_cast<char*>(Bytes.data()), Bytes.size());
    if (!Input)
        throw std::runtime_error("cannot read input file");
    return Bytes;
}

std::string ReadSource(const std::filesystem::path& Path)
{
    auto Bytes = ReadFile(Path);
    return {Bytes.begin(), Bytes.end()};
}

void WriteFile(const std::filesystem::path& Path, std::span<const std::uint8_t> Bytes)
{
    std::ofstream Output(Path, std::ios::binary | std::ios::trunc);
    if (!Output)
        throw std::runtime_error("cannot open output file");
    Output.write(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
    Output.close();
    if (!Output)
        throw std::runtime_error("cannot write output file");
}

#ifdef FEATHER_CLI_SOURCE_LOADER
// 递归编译入口 .fe 源码及其依赖模块；支持原生声明(.fdecl/.felib)、.fnc/.fbc/.fe 解析，并通过 Active
// 集合防止循环依赖与过深嵌套。返回的 Dependencies 收集所有非剥离脚本依赖（以逻辑模块 ID 标识）。
CompiledBundle CompileSourceBundle(const std::filesystem::path& SourcePath, std::optional<std::string_view> Source,
                                   std::optional<std::string_view> GrammarConfig)
{
    const auto RootCanonical = std::filesystem::canonical(SourcePath);
    const auto RootDirectory = RootCanonical.parent_path();
    std::map<std::filesystem::path, CompiledProgram> Cache;
    std::set<std::filesystem::path> Active;
    std::vector<std::pair<std::string, CompiledProgram>> Dependencies;
    std::unordered_set<std::string> BundledIds;
    auto RecordDependency = [&](const std::string& Id, const CompiledProgram& Program)
    {
        if (Id.empty() || !Program.Program || Program.Program->BytecodeStripped)
            return;
        if (BundledIds.insert(Id).second)
            Dependencies.emplace_back(Id, Program);
    };
    auto NormalizeRelativeId = [&](const std::filesystem::path& DepPath)
    {
        auto CanonicalDep = std::filesystem::canonical(DepPath);
        auto Id = FileModulePath::Id(RootDirectory, CanonicalDep);
        auto Logical = FileModulePath::FromUtf8(Id);
        if (Logical.extension() == ".fe" || Logical.extension() == ".fbc" || Logical.extension().empty())
            Logical.replace_extension(".fnc");
        auto Text = FileModulePath::ToUtf8(Logical);
#ifdef _WIN32
        std::replace(Text.begin(), Text.end(), '\\', '/');
#endif
        if (!Text.starts_with("./") && !Text.starts_with("../"))
            Text.insert(0, "./");
        return Text;
    };
    auto Load = [&](auto&& Self, const std::filesystem::path& Path, std::string_view ImportSpec) -> CompiledProgram
    {
        auto Canonical = std::filesystem::canonical(Path);
        if (auto It = Cache.find(Canonical); It != Cache.end())
            return It->second;
        if (Active.size() >= 256)
            throw std::runtime_error("module declaration nesting limit exceeded");
        const bool IsEntry = Active.empty();
        Active.insert(Canonical);
        std::string Bytes;
        std::string_view Text;
        if (IsEntry && Source)
            Text = *Source;
        else
        {
            if (auto Ext = TryLoadExternalSource(Canonical, "compile", ImportSpec))
                Bytes = std::move(Ext->Code);
            else
                Bytes = ReadSource(Canonical);
            Text = Bytes;
        }
        auto Resolve = [&](std::string_view Spec) -> std::optional<CompiledProgram>
        {
            const bool IsRelative = Spec.starts_with("./") || Spec.starts_with("../");
            auto Candidate = Canonical.parent_path() / FileModulePath::FromUtf8(Spec);
            // 非相对路径导入：按模块名依次查找默认目录下的 .fdecl 声明、原生库导出声明或普通模块文件
            if (!IsRelative)
            {
                if (Spec.empty() ||
                    Spec.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789") !=
                        Spec.npos)
                    return {};
                auto Decl = DefaultModulePath() / (std::string(Spec) + ".fdecl");
                if (std::filesystem::is_regular_file(Decl))
                    return CompileNativeDeclarations(ReadSource(Decl));
                const auto Library = NativeModules::LibraryPath(DefaultModulePath(), Spec);
                if (std::filesystem::is_regular_file(Library))
                {
                    auto Text = NativeModules::Export(Spec, Library);
                    if (Text)
                        return CompileNativeDeclarations(*Text);
                }
                Candidate = DefaultModulePath() / std::string(Spec);
            }
            if (Candidate.extension().empty())
                Candidate += ".fe";
#if FEATHER_ENABLE_AOT
            if (Candidate.extension() == ".fnc" && std::filesystem::is_regular_file(Candidate))
                return Aot::NativeImage::Load(Candidate)->Program;
#endif
            auto Capture = [&](const std::filesystem::path& ResolvedPath, CompiledProgram Dep) -> CompiledProgram
            {
                if (std::filesystem::canonical(ResolvedPath) != RootCanonical)
                    RecordDependency(IsRelative ? NormalizeRelativeId(ResolvedPath) : std::string(Spec), Dep);
                return Dep;
            };
            if (Candidate.extension() == ".fbc" && std::filesystem::is_regular_file(Candidate))
                return Capture(Candidate, DeserializeProgram(ReadFile(Candidate)));
            if (Candidate.extension() != ".fe")
            {
                if (HasExternalLoader(Candidate) && std::filesystem::is_regular_file(Candidate))
                {
                    if (Active.contains(std::filesystem::canonical(Candidate)))
                        return {};
                    return Capture(Candidate, Self(Self, Candidate, Spec));
                }
                return {};
            }
            if (!std::filesystem::is_regular_file(Candidate))
            {
                Candidate.replace_extension(".fbc");
                if (std::filesystem::is_regular_file(Candidate))
                    return Capture(Candidate, DeserializeProgram(ReadFile(Candidate)));
#if FEATHER_ENABLE_AOT
                Candidate.replace_extension(".fnc");
                if (std::filesystem::is_regular_file(Candidate))
                    return Aot::NativeImage::Load(Candidate)->Program;
#endif
                return {};
            }
            if (Active.contains(std::filesystem::canonical(Candidate)))
                return {};
            return Capture(Candidate, Self(Self, Candidate, Spec));
        };
        auto P = [&]() -> CompiledProgram
        {
            if (IsEntry && GrammarConfig && !GrammarConfig->empty())
                return CompileWithSyntax(Text, *GrammarConfig, Resolve);
            std::optional<std::string> HeaderSyntax;
            for (const auto& D : ParseSourceDirectives(Text))
            {
                if (D.Key == "syntax")
                    HeaderSyntax = D.Value;
            }
            if (HeaderSyntax)
            {
                auto GrammarPath = ResolveSyntaxConfigPath(Canonical.parent_path(), *HeaderSyntax);
                auto LoadedGrammar = ReadSource(GrammarPath);
                return CompileWithSyntax(Text, LoadedGrammar, Resolve);
            }
            return Compile(Text, Resolve);
        }();
        Active.erase(Canonical);
        Cache.emplace(Canonical, P);
        return P;
    };
    auto Entry = Load(Load, RootCanonical, {});
    return {std::move(Entry), std::move(Dependencies)};
}

CompiledProgram CompileSourceFile(const std::filesystem::path& SourcePath, std::optional<std::string_view> Source,
                                  std::optional<std::string_view> GrammarConfig)
{
    return CompileSourceBundle(SourcePath, Source, GrammarConfig).Entry;
}

// 加载源码程序：若存在有效且未过期、且不含外部 Import 绑定的同目录 .fbc 缓存则直接反序列化，否则重新编译
CompiledProgram LoadSourceProgram(const std::filesystem::path& SourcePath)
{
    auto BytecodePath = SourcePath;
    BytecodePath.replace_extension(".fbc");
    std::error_code Error;
    const bool HasBytecode = std::filesystem::is_regular_file(BytecodePath, Error);
    Error.clear();
    const auto SourceTime = std::filesystem::last_write_time(SourcePath, Error);
    if (!Error && HasBytecode)
    {
        Error.clear();
        const auto BytecodeTime = std::filesystem::last_write_time(BytecodePath, Error);
        if (!Error && BytecodeTime >= SourceTime)
        {
            try
            {
                const auto Size = std::filesystem::file_size(SourcePath);
                auto Cached = DeserializeProgram(ReadFile(BytecodePath), MaxFileBytes, Size);
                if (std::ranges::none_of(Cached.Program->Bindings,
                                         [](const auto& Entry) { return Entry.second.Kind == BindingKind::Import; }))
                    return Cached;
            }
            catch (const std::exception&)
            {
                // 缓存仅用于加速；读取或校验失败时回退到编译权威源码。
            }
        }
    }
    return CompileSourceFile(SourcePath);
}
#endif

} // namespace Feather::Cli
