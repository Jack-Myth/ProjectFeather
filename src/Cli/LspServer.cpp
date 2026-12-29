// Feather LSP 语言服务实现：复用 Feather 编译器前端与语义分析，统一支持原生语法与任意 .fgrammar 方言。
#include "LspServer.h"
#include "ExternalLoader.h"
#include "NativeModules.h"
#include "Support.h"

#include <Feather/Compiler.h>
#include <Feather/FileModulePath.hpp>
#include <Feather/Protocol/Json.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Feather::Cli
{
namespace
{

using Protocol::EncodeJson;
using Protocol::Find;
using Protocol::Json;
using Protocol::ParseJson;

// ============================================================================
// 1. URI / 路径 / UTF-8 位置换算工具
// ============================================================================

std::string PercentDecode(std::string_view S)
{
    std::string Out;
    Out.reserve(S.size());
    for (std::size_t I = 0; I < S.size(); ++I)
    {
        if (S[I] == '%' && I + 2 < S.size())
        {
            unsigned int Val = 0;
            auto R = std::from_chars(S.data() + I + 1, S.data() + I + 3, Val, 16);
            if (R.ec == std::errc{})
            {
                Out.push_back(static_cast<char>(Val));
                I += 2;
                continue;
            }
        }
        Out.push_back(S[I]);
    }
    return Out;
}

std::string PercentEncodePath(std::string_view S)
{
    static constexpr char Hex[] = "0123456789ABCDEF";
    std::string Out;
    Out.reserve(S.size() + 8);
    for (unsigned char C : S)
    {
        if (C == '\\')
            Out.push_back('/');
        else if ((C >= 'A' && C <= 'Z') || (C >= 'a' && C <= 'z') || (C >= '0' && C <= '9') || C == '/' || C == '-' ||
                 C == '_' || C == '.' || C == '~' || C == ':')
            Out.push_back(static_cast<char>(C));
        else
        {
            Out.push_back('%');
            Out.push_back(Hex[(C >> 4) & 0xF]);
            Out.push_back(Hex[C & 0xF]);
        }
    }
    return Out;
}

std::filesystem::path UriToPath(std::string_view Uri)
{
    if (!Uri.starts_with("file://"))
        return FileModulePath::FromUtf8(Uri);
    std::string Decoded = PercentDecode(Uri.substr(7));
#ifdef _WIN32
    if (Decoded.size() >= 3 && Decoded[0] == '/' && std::isalpha(static_cast<unsigned char>(Decoded[1])) &&
        Decoded[2] == ':')
        Decoded.erase(Decoded.begin());
#endif
    return FileModulePath::FromUtf8(Decoded);
}

std::string PathToUri(const std::filesystem::path& Path)
{
    std::string Utf8 = PathText(std::filesystem::weakly_canonical(Path));
    std::string Enc = PercentEncodePath(Utf8);
    if (!Enc.empty() && Enc[0] != '/')
        return "file:///" + Enc;
    return "file://" + Enc;
}

std::string NormalizeKey(const std::filesystem::path& P)
{
    std::string S = PathText(std::filesystem::weakly_canonical(P));
#ifdef _WIN32
    for (char& C : S)
        if (C >= 'A' && C <= 'Z')
            C = static_cast<char>(C - 'A' + 'a');
#endif
    return S;
}

std::size_t LineColToOffset(std::string_view Text, std::size_t Line0, std::size_t Col0)
{
    std::size_t Pos = 0, Line = 0;
    while (Pos < Text.size() && Line < Line0)
    {
        if (Text[Pos++] == '\n')
            ++Line;
    }
    return std::min(Text.size(), Pos + Col0);
}

bool IsIdentByte(unsigned char C)
{
    return (C >= 'A' && C <= 'Z') || (C >= 'a' && C <= 'z') || (C >= '0' && C <= '9') || C == '_' || C >= 0x80;
}

struct WordAtCursor
{
    std::string Word;
    std::string Receiver; // 若形如 `recv.word` 或 `recv.`，为 `recv`（支持多段 `a.b`）
    bool AfterDot = false;
};

WordAtCursor ExtractCursorContext(std::string_view Text, std::size_t Offset)
{
    WordAtCursor Res;
    if (Offset > Text.size())
        Offset = Text.size();

    std::size_t Start = Offset;
    while (Start > 0 && IsIdentByte(static_cast<unsigned char>(Text[Start - 1])))
        --Start;
    std::size_t End = Offset;
    while (End < Text.size() && IsIdentByte(static_cast<unsigned char>(Text[End])))
        ++End;
    Res.Word = std::string(Text.substr(Start, End - Start));

    // 检查前面是否紧跟 '.'
    std::size_t Before = Start;
    while (Before > 0 && (Text[Before - 1] == ' ' || Text[Before - 1] == '\t'))
        --Before;
    if (Before > 0 && Text[Before - 1] == '.')
    {
        Res.AfterDot = true;
        std::size_t RecvEnd = Before - 1;
        while (RecvEnd > 0 && (Text[RecvEnd - 1] == ' ' || Text[RecvEnd - 1] == '\t'))
            --RecvEnd;
        std::size_t RecvStart = RecvEnd;
        while (RecvStart > 0)
        {
            unsigned char C = static_cast<unsigned char>(Text[RecvStart - 1]);
            if (IsIdentByte(C) || C == '.')
                --RecvStart;
            else
                break;
        }
        Res.Receiver = std::string(Text.substr(RecvStart, RecvEnd - RecvStart));
    }
    return Res;
}

struct CallContext
{
    std::string Callee;
    std::string Receiver;
    int ActiveParam = 0;
};

std::optional<CallContext> ExtractCallContext(std::string_view Text, std::size_t Offset)
{
    if (Offset > Text.size())
        Offset = Text.size();
    int Depth = 0;
    int Commas = 0;
    for (std::size_t I = Offset; I > 0; --I)
    {
        char C = Text[I - 1];
        if (C == ')' || C == ']' || C == '}')
            ++Depth;
        else if (C == '(')
        {
            if (Depth == 0)
            {
                auto W = ExtractCursorContext(Text, I - 1);
                if (!W.Word.empty())
                    return CallContext{W.Word, W.Receiver, Commas};
                return std::nullopt;
            }
            --Depth;
        }
        else if (C == '[' || C == '{')
        {
            if (Depth > 0)
                --Depth;
        }
        else if (C == ',' && Depth == 0)
        {
            ++Commas;
        }
    }
    return std::nullopt;
}

// ============================================================================
// 2. 文档状态与分析引擎封装
// ============================================================================

struct MemberInfo
{
    std::string Name;
    std::string Kind; // "method" | "field" | "function" | "class" | "enum"
    std::string Type;
    std::string Detail;
    std::vector<SymbolParam> Params;
    std::optional<std::filesystem::path> TargetFile;
    std::size_t TargetLine = 1;
    std::size_t TargetCol = 1;
};

struct DocumentState
{
    std::string Uri;
    std::filesystem::path Path;
    std::string Text;
    AnalysisResult Latest;
    AnalysisResult LastGood; // 上一次成功提取符号的快照（用于编辑态容错）
};

int CompletionKindCode(std::string_view Kind)
{
    if (Kind == "method") return 2;
    if (Kind == "function") return 3;
    if (Kind == "field") return 5;
    if (Kind == "variable" || Kind == "parameter") return 6;
    if (Kind == "class") return 7;
    if (Kind == "interface") return 8;
    if (Kind == "import") return 9;
    if (Kind == "enum") return 13;
    if (Kind == "keyword") return 14;
    if (Kind == "type" || Kind == "typealias") return 25;
    return 6;
}

std::string StripGenerics(std::string_view Type)
{
    auto Lt = Type.find('<');
    return std::string(Lt == std::string_view::npos ? Type : Type.substr(0, Lt));
}

class LspServer
{
public:
    explicit LspServer(std::optional<std::filesystem::path> ModulePathOverride)
        : ModulePathOverride(std::move(ModulePathOverride))
    {
    }

    int Run()
    {
#ifdef _WIN32
        _setmode(_fileno(stdin), _O_BINARY);
        _setmode(_fileno(stdout), _O_BINARY);
#endif
        while (auto MsgOpt = ReadMessage())
        {
            if (!MsgOpt->IsObject())
                continue;
            const auto& Obj = MsgOpt->Members();
            const auto* MethodV = Find(Obj, "method");
            const auto* IdV = Find(Obj, "id");
            const auto* ParamsV = Find(Obj, "params");
            std::string Method = (MethodV && MethodV->IsString()) ? MethodV->String() : "";

            if (Method == "exit")
                return ShutdownRequested ? 0 : 1;

            try
            {
                if (Method == "initialize")
                {
                    HandleInitialize(IdV, ParamsV);
                }
                else if (Method == "initialized")
                {
                    // no-op
                }
                else if (Method == "shutdown")
                {
                    ShutdownRequested = true;
                    SendResponse(IdV, Json(nullptr));
                }
                else if (Method == "textDocument/didOpen")
                {
                    HandleDidOpen(ParamsV);
                }
                else if (Method == "textDocument/didChange")
                {
                    HandleDidChange(ParamsV);
                }
                else if (Method == "textDocument/didClose")
                {
                    HandleDidClose(ParamsV);
                }
                else if (Method == "textDocument/semanticTokens/full")
                {
                    SendResponse(IdV, HandleSemanticTokens(ParamsV));
                }
                else if (Method == "textDocument/completion")
                {
                    SendResponse(IdV, HandleCompletion(ParamsV));
                }
                else if (Method == "textDocument/hover")
                {
                    SendResponse(IdV, HandleHover(ParamsV));
                }
                else if (Method == "textDocument/definition")
                {
                    SendResponse(IdV, HandleDefinition(ParamsV));
                }
                else if (Method == "textDocument/signatureHelp")
                {
                    SendResponse(IdV, HandleSignatureHelp(ParamsV));
                }
                else if (Method == "textDocument/inlayHint")
                {
                    SendResponse(IdV, HandleInlayHints(ParamsV));
                }
                else if (Method == "feather/moduleIndex")
                {
                    SendResponse(IdV, HandleModuleIndex());
                }
                else if (IdV)
                {
                    SendResponse(IdV, Json(nullptr));
                }
            }
            catch (const std::exception& E)
            {
                if (IdV)
                    SendError(IdV, -32603, E.what());
            }
        }
        return 0;
    }

private:
    std::optional<std::filesystem::path> ModulePathOverride;
    std::filesystem::path WorkspaceRoot;
    bool ShutdownRequested = false;
    std::unordered_map<std::string, DocumentState> OpenDocs; // key = NormalizeKey(Path)

    // ---- JSON-RPC 帧读写 ----
    std::optional<Json> ReadMessage()
    {
        std::size_t ContentLength = 0;
        std::string HeaderLine;
        while (std::getline(std::cin, HeaderLine))
        {
            if (!HeaderLine.empty() && HeaderLine.back() == '\r')
                HeaderLine.pop_back();
            if (HeaderLine.empty())
                break;
            constexpr std::string_view CL = "Content-Length:";
            if (HeaderLine.size() >= CL.size() &&
                std::equal(CL.begin(), CL.end(), HeaderLine.begin(),
                           [](char A, char B) { return std::tolower(static_cast<unsigned char>(A)) == std::tolower(static_cast<unsigned char>(B)); }))
            {
                std::string_view Val(HeaderLine.data() + CL.size(), HeaderLine.size() - CL.size());
                while (!Val.empty() && (Val.front() == ' ' || Val.front() == '\t'))
                    Val.remove_prefix(1);
                std::from_chars(Val.data(), Val.data() + Val.size(), ContentLength);
            }
        }
        if (ContentLength == 0 && std::cin.eof())
            return std::nullopt;
        if (ContentLength == 0)
            return std::nullopt;
        std::string Body(ContentLength, '\0');
        std::cin.read(Body.data(), static_cast<std::streamsize>(ContentLength));
        if (static_cast<std::size_t>(std::cin.gcount()) != ContentLength)
            return std::nullopt;
        return ParseJson(Body);
    }

    void WriteMessage(const Json& Payload)
    {
        std::string Body = EncodeJson(Payload);
        std::string Header = "Content-Length: " + std::to_string(Body.size()) + "\r\n\r\n";
        std::cout.write(Header.data(), static_cast<std::streamsize>(Header.size()));
        std::cout.write(Body.data(), static_cast<std::streamsize>(Body.size()));
        std::cout.flush();
    }

    void SendResponse(const Json* Id, Json Result)
    {
        if (!Id)
            return;
        Json::Object Obj;
        Obj["jsonrpc"] = "2.0";
        Obj["id"] = *Id;
        Obj["result"] = std::move(Result);
        WriteMessage(Json(std::move(Obj)));
    }

    void SendError(const Json* Id, int Code, std::string Message)
    {
        if (!Id)
            return;
        Json::Object Err;
        Err["code"] = static_cast<double>(Code);
        Err["message"] = std::move(Message);
        Json::Object Obj;
        Obj["jsonrpc"] = "2.0";
        Obj["id"] = *Id;
        Obj["error"] = Json(std::move(Err));
        WriteMessage(Json(std::move(Obj)));
    }

    void SendNotification(std::string Method, Json Params)
    {
        Json::Object Obj;
        Obj["jsonrpc"] = "2.0";
        Obj["method"] = std::move(Method);
        Obj["params"] = std::move(Params);
        WriteMessage(Json(std::move(Obj)));
    }

    // ---- 模块与语法配置解析 ----
    std::filesystem::path EffectiveModuleDir() const
    {
        if (ModulePathOverride && !ModulePathOverride->empty())
            return *ModulePathOverride;
        return DefaultModulePath();
    }

    std::string LoadHeaderGrammar(const std::filesystem::path& SourcePath, std::string_view Text) const
    {
        std::optional<std::string> Spec;
        for (const auto& D : ParseSourceDirectives(Text))
            if (D.Key == "syntax")
                Spec = D.Value;
        if (!Spec)
            return {};
        return ReadSource(ResolveSyntaxConfigPath(SourcePath.parent_path(), *Spec));
    }

    std::optional<std::filesystem::path> ResolveImportFilePath(const std::filesystem::path& FromPath,
                                                               std::string_view Spec) const
    {
        if (!Spec.starts_with("./") && !Spec.starts_with("../"))
        {
            auto Decl = EffectiveModuleDir() / (std::string(Spec) + ".fdecl");
            if (std::filesystem::is_regular_file(Decl))
                return Decl;
            auto ModFe = EffectiveModuleDir() / (std::string(Spec) + ".fe");
            if (std::filesystem::is_regular_file(ModFe))
                return ModFe;
            return std::nullopt;
        }
        auto Candidate = FromPath.parent_path() / FileModulePath::FromUtf8(Spec);
        if (Candidate.extension().empty())
            Candidate += ".fe";
        if (std::filesystem::is_regular_file(Candidate))
            return Candidate;
        return std::nullopt;
    }

    DeclarationResolver MakeResolver(const std::filesystem::path& BasePath,
                                     std::shared_ptr<std::set<std::string>> Active)
    {
        return [this, BasePath, Active](std::string_view Spec) -> std::optional<CompiledProgram>
        {
            if (!Spec.starts_with("./") && !Spec.starts_with("../"))
            {
                auto Decl = EffectiveModuleDir() / (std::string(Spec) + ".fdecl");
                if (std::filesystem::is_regular_file(Decl))
                    return CompileNativeDeclarations(ReadSource(Decl));
                const auto Lib = NativeModules::LibraryPath(EffectiveModuleDir(), Spec);
                if (std::filesystem::is_regular_file(Lib))
                {
                    if (auto Text = NativeModules::Export(Spec, Lib))
                        return CompileNativeDeclarations(*Text);
                }
                auto ModFe = EffectiveModuleDir() / (std::string(Spec) + ".fe");
                if (!std::filesystem::is_regular_file(ModFe))
                    return {};
                auto Key = NormalizeKey(ModFe);
                if (!Active->insert(Key).second)
                    return {};
                auto Src = ReadSource(ModFe);
                auto Gram = LoadHeaderGrammar(ModFe, Src);
                auto Res = CompileWithSyntax(Src, Gram, MakeResolver(ModFe, Active));
                Active->erase(Key);
                return Res;
            }
            auto Candidate = BasePath.parent_path() / FileModulePath::FromUtf8(Spec);
            if (Candidate.extension().empty())
                Candidate += ".fe";
            if (Candidate.extension() == ".fbc" && std::filesystem::is_regular_file(Candidate))
                return DeserializeProgram(ReadFile(Candidate));
            if (Candidate.extension() != ".fe")
            {
                auto Loader = FindExternalLoader(Candidate);
                if (!Loader)
                    return {};
                auto Key = NormalizeKey(Candidate);
                if (!Active->insert(Key).second)
                    return {};
                std::optional<std::string_view> Unsaved;
                if (auto It = OpenDocs.find(Key); It != OpenDocs.end())
                    Unsaved = It->second.Text;
                else if (!std::filesystem::is_regular_file(Candidate))
                {
                    Active->erase(Key);
                    return {};
                }
                try
                {
                    auto Ext = LoadExternalSource(*Loader, Candidate, "lsp", Spec, Unsaved);
                    auto Gram = LoadHeaderGrammar(Candidate, Ext.Code);
                    auto Res = CompileWithSyntax(Ext.Code, Gram, MakeResolver(Candidate, Active));
                    Active->erase(Key);
                    return Res;
                }
                catch (...)
                {
                    Active->erase(Key);
                    return {};
                }
            }
            auto Key = NormalizeKey(Candidate);
            if (!Active->insert(Key).second)
                return {};
            std::string Src;
            if (auto It = OpenDocs.find(Key); It != OpenDocs.end())
                Src = It->second.Text;
            else if (std::filesystem::is_regular_file(Candidate))
                Src = ReadSource(Candidate);
            else
            {
                Active->erase(Key);
                return {};
            }
            try
            {
                auto Gram = LoadHeaderGrammar(Candidate, Src);
                auto Res = CompileWithSyntax(Src, Gram, MakeResolver(Candidate, Active));
                Active->erase(Key);
                return Res;
            }
            catch (...)
            {
                Active->erase(Key);
                return {};
            }
        };
    }

    void AnalyzeDocument(DocumentState& Doc)
    {
        auto Active = std::make_shared<std::set<std::string>>();
        Active->insert(NormalizeKey(Doc.Path));
        std::string Grammar;
        try
        {
            Grammar = LoadHeaderGrammar(Doc.Path, Doc.Text);
        }
        catch (const std::exception& E)
        {
            Doc.Latest = AnalysisResult{};
            Doc.Latest.Diagnostics.push_back(DiagnosticItem{0, 1, 1, E.what()});
            PublishDiagnostics(Doc);
            return;
        }
        Doc.Latest = AnalyzeSource(Doc.Text, Grammar, MakeResolver(Doc.Path, Active));
        if (!Doc.Latest.Symbols.empty() || Doc.Latest.Ok)
            Doc.LastGood = Doc.Latest;
        PublishDiagnostics(Doc);
    }

    void PublishDiagnostics(const DocumentState& Doc)
    {
        Json::Array Diags;
        for (const auto& D : Doc.Latest.Diagnostics)
        {
            std::size_t L = D.Line > 0 ? (D.Line - 1) : 0;
            std::size_t C = D.Column > 0 ? (D.Column - 1) : 0;
            Json::Object Start{{"line", static_cast<double>(L)}, {"character", static_cast<double>(C)}};
            Json::Object End{{"line", static_cast<double>(L)}, {"character", static_cast<double>(C + 1)}};
            Json::Object Range{{"start", Json(std::move(Start))}, {"end", Json(std::move(End))}};
            Json::Object Item{{"range", Json(std::move(Range))},
                              {"severity", 1.0},
                              {"source", "featherc"},
                              {"message", D.Message}};
            Diags.push_back(Json(std::move(Item)));
        }
        Json::Object Params{{"uri", Doc.Uri}, {"diagnostics", Json(std::move(Diags))}};
        SendNotification("textDocument/publishDiagnostics", Json(std::move(Params)));
    }

    const AnalysisResult& EffectiveAnalysis(const DocumentState& Doc) const
    {
        return !Doc.Latest.Symbols.empty() ? Doc.Latest : Doc.LastGood;
    }

    // ---- 成员解析（支持本地类/枚举、内置类型、跨文件 import 模块与原生 .fdecl/.felib）----
    std::vector<MemberInfo> ResolveMembersForReceiver(const DocumentState& Doc, const AnalysisResult& Analysis,
                                                      const std::string& Receiver, std::size_t Offset)
    {
        std::vector<MemberInfo> Out;

        // 1. 先检查 Receiver 是不是当前文档里的符号（局部/参数/全局/导入/类名/枚举名）
        const SymbolEntry* RecvSym = FindVisibleSymbol(Analysis, Receiver, Offset);
        std::string TypeName;
        if (RecvSym)
        {
            if (RecvSym->Kind == "import")
            {
                return CollectModuleMembers(Doc.Path, RecvSym->ImportSpec);
            }
            if (RecvSym->Kind == "class" || RecvSym->Kind == "interface" || RecvSym->Kind == "enum")
            {
                TypeName = RecvSym->Name;
            }
            else
            {
                TypeName = StripGenerics(RecvSym->Type);
            }
        }
        else if (Receiver == "this" || Receiver == "Me" || Receiver == "self")
        {
            // 查找包围当前位置的类
            for (const auto& S : Analysis.Symbols)
                if (S.Kind == "class" && S.Offset <= Offset)
                    TypeName = S.Name;
        }
        else if (auto Dot = Receiver.find('.'); Dot != std::string::npos)
        {
            // 形如 mod.Class 或 obj.field
            std::string First = Receiver.substr(0, Dot);
            std::string Rest = Receiver.substr(Dot + 1);
            if (const auto* Imp = FindVisibleSymbol(Analysis, First, Offset); Imp && Imp->Kind == "import")
            {
                return CollectClassMembersInModule(Doc.Path, Imp->ImportSpec, Rest);
            }
            auto FirstMembers = ResolveMembersForReceiver(Doc, Analysis, First, Offset);
            for (const auto& M : FirstMembers)
            {
                if (M.Name == Rest)
                {
                    TypeName = StripGenerics(M.Type);
                    break;
                }
            }
        }

        if (TypeName.empty())
            return Out;

        // 2. 内置类型成员（string / Array / ByteBuffer）
        if (TypeName == "string")
        {
            for (const auto& [N, D] : std::vector<std::pair<const char*, const char*>>{
                     {"Length", "Length: number"},
                     {"Equals", "Equals(other: string): bool"},
                     {"Contains", "Contains(value: string): bool"},
                     {"StartsWith", "StartsWith(prefix: string): bool"},
                     {"EndsWith", "EndsWith(suffix: string): bool"},
                     {"IndexOf", "IndexOf(value: string, start?: number): number"},
                     {"LastIndexOf", "LastIndexOf(value: string, start?: number): number"},
                     {"ByteAt", "ByteAt(index: number): byte"},
                     {"Substring", "Substring(start: number, length?: number): string"},
                     {"Split", "Split(separator: string): Array"},
                     {"Trim", "Trim(): string"},
                     {"TrimStart", "TrimStart(): string"},
                     {"TrimEnd", "TrimEnd(): string"},
                     {"ToLower", "ToLower(): string"},
                     {"ToUpper", "ToUpper(): string"},
                     {"Replace", "Replace(oldValue: string, newValue: string): string"}})
                Out.push_back(MemberInfo{N, std::string(N) == "Length" ? "field" : "method", "", D, {}, Doc.Path, 1, 1});
            return Out;
        }
        if (TypeName == "Array")
        {
            for (const auto& [N, D] : std::vector<std::pair<const char*, const char*>>{
                     {"Length", "Length: number"},
                     {"Add", "Add(value): bool"},
                     {"Remove", "Remove(value): bool"},
                     {"RemoveAt", "RemoveAt(index: number): bool"},
                     {"Pop", "Pop()"},
                     {"Insert", "Insert(index: number, value): bool"},
                     {"Clear", "Clear(): void"},
                     {"Reserve", "Reserve(capacity: number): void"},
                     {"SetLength", "SetLength(length: number, fill?): void"},
                     {"Slice", "Slice(start: number, count?: number): Array"},
                     {"Contains", "Contains(value): bool"},
                     {"IndexOf", "IndexOf(value): number"}})
                Out.push_back(MemberInfo{N, std::string(N) == "Length" ? "field" : "method", "", D, {}, Doc.Path, 1, 1});
            return Out;
        }

        // 3. 当前模块内声明的类/枚举成员
        for (const auto& S : Analysis.Symbols)
        {
            if (S.Owner == TypeName && S.Name != "#ctor")
            {
                Out.push_back(MemberInfo{S.Name, S.Kind, S.Type, S.Detail, S.Params, Doc.Path, S.Line, S.Column});
            }
        }

        // 4. 跨模块限定类型（如 rules.Game、render.Context、window.WindowEvent）
        if (auto Dot = TypeName.find('.'); Dot != std::string::npos)
        {
            std::string Alias = TypeName.substr(0, Dot);
            std::string ClassName = TypeName.substr(Dot + 1);
            if (const auto* Imp = FindVisibleSymbol(Analysis, Alias, Offset); Imp && Imp->Kind == "import")
            {
                auto TargetMembers = CollectClassMembersInModule(Doc.Path, Imp->ImportSpec, ClassName);
                Out.insert(Out.end(), TargetMembers.begin(), TargetMembers.end());
            }
        }
        return Out;
    }

    std::vector<MemberInfo> CollectModuleMembers(const std::filesystem::path& FromPath, const std::string& Spec)
    {
        std::vector<MemberInfo> Out;
        auto TargetPath = ResolveImportFilePath(FromPath, Spec);
        if (TargetPath)
        {
            if (TargetPath->extension() == ".fdecl")
            {
                try
                {
                    std::string Src = ReadSource(*TargetPath);
                    auto Comp = CompileNativeDeclarations(Src);
                    AppendCompiledModuleMembers(Comp, *TargetPath, Out);
                    return Out;
                }
                catch (...) {}
            }
            else
            {
                std::string Src;
                if (TargetPath->extension() != ".fe")
                {
                    try
                    {
                        if (auto Ext = TryLoadExternalSource(*TargetPath, "lsp", Spec))
                            Src = std::move(Ext->Code);
                        else
                            return Out;
                    }
                    catch (...)
                    {
                        return Out;
                    }
                }
                else
                {
                    Src = ReadSource(*TargetPath);
                }
                std::string Gram;
                try { Gram = LoadHeaderGrammar(*TargetPath, Src); } catch (...) {}
                auto Active = std::make_shared<std::set<std::string>>();
                Active->insert(NormalizeKey(*TargetPath));
                auto Sub = AnalyzeSource(Src, Gram, MakeResolver(*TargetPath, Active));
                for (const auto& S : Sub.Symbols)
                {
                    if (!S.Owner.empty() || S.IsLocal)
                        continue;
                    Out.push_back(MemberInfo{S.Name, S.Kind, S.Type, S.Detail, S.Params, *TargetPath, S.Line, S.Column});
                }
                return Out;
            }
        }
        // Fallback：直接从 .felib 动态库导出原生声明
        if (!Spec.starts_with("./") && !Spec.starts_with("../"))
        {
            const auto Lib = NativeModules::LibraryPath(EffectiveModuleDir(), Spec);
            if (std::filesystem::is_regular_file(Lib))
            {
                try
                {
                    if (auto Text = NativeModules::Export(Spec, Lib))
                    {
                        auto Comp = CompileNativeDeclarations(*Text);
                        AppendCompiledModuleMembers(Comp, Lib, Out);
                    }
                }
                catch (...) {}
            }
        }
        return Out;
    }

    static void AppendCompiledClassMembers(const CompiledProgram& Comp, const std::string& ClassName,
                                           const std::filesystem::path& File, std::vector<MemberInfo>& Out)
    {
        std::unordered_set<std::string> Seen;
        auto EmitMethodMap = [&](const std::map<std::string, std::uint32_t>& Methods, bool IsStatic)
        {
            for (const auto& [MName, MId] : Methods)
            {
                if (MName == "#ctor" || !Seen.insert(MName).second)
                    continue;
                std::string Detail = (IsStatic ? "static " : "") + ClassName + "." + MName + "(";
                std::string RetType;
                std::vector<SymbolParam> Params;
                if (MId < Comp.Program->Constants.size() && Comp.Program->Constants[MId].Function)
                {
                    const auto& Fn = *Comp.Program->Constants[MId].Function;
                    RetType = Fn.ReturnType;
                    for (std::size_t I = 0; I < Fn.ParameterTypes.size(); ++I)
                    {
                        if (I > 0) Detail += ", ";
                        Detail += Fn.ParameterTypes[I];
                        Params.push_back(SymbolParam{"arg" + std::to_string(I), Fn.ParameterTypes[I], false, false});
                    }
                }
                Detail += ")";
                if (!RetType.empty())
                    Detail += ": " + RetType;
                Out.push_back(MemberInfo{MName, "method", RetType, Detail, std::move(Params), File, 1, 1});
            }
        };
        for (const auto& C : Comp.Program->Classes)
        {
            if (C.Name != ClassName)
                continue;
            for (const auto& F : C.Fields)
            {
                if (Seen.insert(F.Name).second)
                    Out.push_back(
                        MemberInfo{F.Name, "field", F.Type, C.Name + "." + F.Name + ": " + F.Type, {}, File, 1, 1});
            }
            if (C.Signature)
            {
                for (const auto& [FName, FType] : C.Signature->Fields)
                {
                    if (Seen.insert(FName).second)
                        Out.push_back(
                            MemberInfo{FName, "field", FType, C.Name + "." + FName + ": " + FType, {}, File, 1, 1});
                }
                for (const auto& [MName, Sig] : C.Signature->Methods)
                {
                    if (MName == "#ctor" || !Seen.insert(MName).second)
                        continue;
                    std::string Detail = C.Name + "." + MName + "(";
                    std::vector<SymbolParam> Params;
                    for (std::size_t I = 0; I < Sig.Parameters.size(); ++I)
                    {
                        if (I > 0) Detail += ", ";
                        Detail += Sig.Parameters[I];
                        Params.push_back(SymbolParam{"arg" + std::to_string(I), Sig.Parameters[I], false, false});
                    }
                    Detail += ")";
                    if (!Sig.Result.empty())
                        Detail += ": " + Sig.Result;
                    Out.push_back(MemberInfo{MName, "method", Sig.Result, Detail, std::move(Params), File, 1, 1});
                }
            }
            EmitMethodMap(C.Methods, false);
            EmitMethodMap(C.StaticMethods, true);
        }
    }

    std::vector<MemberInfo> CollectClassMembersInModule(const std::filesystem::path& FromPath, const std::string& Spec,
                                                        const std::string& ClassName)
    {
        std::vector<MemberInfo> Out;
        auto TargetPath = ResolveImportFilePath(FromPath, Spec);
        if (TargetPath)
        {
            std::string Src = ReadSource(*TargetPath);
            if (TargetPath->extension() == ".fdecl")
            {
                try
                {
                    auto Comp = CompileNativeDeclarations(Src);
                    AppendCompiledClassMembers(Comp, ClassName, *TargetPath, Out);
                    return Out;
                }
                catch (...) {}
            }
            else
            {
                std::string Gram;
                try { Gram = LoadHeaderGrammar(*TargetPath, Src); } catch (...) {}
                auto Active = std::make_shared<std::set<std::string>>();
                Active->insert(NormalizeKey(*TargetPath));
                auto Sub = AnalyzeSource(Src, Gram, MakeResolver(*TargetPath, Active));
                for (const auto& S : Sub.Symbols)
                    if (S.Owner == ClassName && S.Name != "#ctor")
                        Out.push_back(
                            MemberInfo{S.Name, S.Kind, S.Type, S.Detail, S.Params, *TargetPath, S.Line, S.Column});
                return Out;
            }
        }
        // Fallback：从 .felib 动态库导出
        if (!Spec.starts_with("./") && !Spec.starts_with("../"))
        {
            const auto Lib = NativeModules::LibraryPath(EffectiveModuleDir(), Spec);
            if (std::filesystem::is_regular_file(Lib))
            {
                try
                {
                    if (auto Text = NativeModules::Export(Spec, Lib))
                    {
                        auto Comp = CompileNativeDeclarations(*Text);
                        AppendCompiledClassMembers(Comp, ClassName, Lib, Out);
                    }
                }
                catch (...) {}
            }
        }
        return Out;
    }

    static void AppendCompiledModuleMembers(const CompiledProgram& Comp, const std::filesystem::path& File,
                                            std::vector<MemberInfo>& Out)
    {
        for (const auto& [Name, Id] : Comp.Functions)
        {
            const auto& Fn = *Comp.Program->Constants[Id].Function;
            std::string Detail = Name + "(...)";
            if (!Fn.ReturnType.empty())
                Detail += ": " + Fn.ReturnType;
            Out.push_back(MemberInfo{Name, "function", Fn.ReturnType, Detail, {}, File, 1, 1});
        }
        for (const auto& C : Comp.Program->Classes)
            Out.push_back(MemberInfo{C.Name, C.Interface ? "interface" : "class", C.Name,
                                     (C.Interface ? "interface " : "class ") + C.Name, {}, File, 1, 1});
        for (const auto& E : Comp.Program->Enums)
            Out.push_back(MemberInfo{E.Name, "enum", E.Name, "enum " + E.Name, {}, File, 1, 1});
    }

    static const SymbolEntry* FindVisibleSymbol(const AnalysisResult& Analysis, std::string_view Name,
                                                std::size_t Offset)
    {
        const SymbolEntry* Best = nullptr;
        for (const auto& S : Analysis.Symbols)
        {
            if (S.Name != Name || !S.Owner.empty())
                continue;
            if (S.IsLocal)
            {
                if (Offset >= S.ScopeStart && Offset <= S.ScopeEnd)
                    return &S;
            }
            else if (!Best)
            {
                Best = &S;
            }
        }
        return Best;
    }

    DocumentState* GetDocFromParams(const Json* ParamsV)
    {
        if (!ParamsV || !ParamsV->IsObject())
            return nullptr;
        const auto* Td = Find(ParamsV->Members(), "textDocument");
        if (!Td || !Td->IsObject())
            return nullptr;
        const auto* UriV = Find(Td->Members(), "uri");
        if (!UriV || !UriV->IsString())
            return nullptr;
        auto Key = NormalizeKey(UriToPath(UriV->String()));
        auto It = OpenDocs.find(Key);
        return It != OpenDocs.end() ? &It->second : nullptr;
    }

    static std::pair<std::size_t, std::size_t> GetPositionFromParams(const Json* ParamsV)
    {
        if (!ParamsV || !ParamsV->IsObject())
            return {0, 0};
        const auto* Pos = Find(ParamsV->Members(), "position");
        if (!Pos || !Pos->IsObject())
            return {0, 0};
        const auto* Ln = Find(Pos->Members(), "line");
        const auto* Ch = Find(Pos->Members(), "character");
        return {Ln && Ln->IsNumber() ? static_cast<std::size_t>(Ln->Number()) : 0,
                Ch && Ch->IsNumber() ? static_cast<std::size_t>(Ch->Number()) : 0};
    }

    // ---- LSP 请求处理器 ----

    void HandleInitialize(const Json* Id, const Json* ParamsV)
    {
        if (ParamsV && ParamsV->IsObject())
        {
            if (const auto* RootUri = Find(ParamsV->Members(), "rootUri"); RootUri && RootUri->IsString())
                WorkspaceRoot = UriToPath(RootUri->String());
            if (const auto* InitOpts = Find(ParamsV->Members(), "initializationOptions"); InitOpts && InitOpts->IsObject())
            {
                if (const auto* ModPath = Find(InitOpts->Members(), "modulePath");
                    ModPath && ModPath->IsString() && !ModPath->String().empty())
                {
                    auto P = FileModulePath::FromUtf8(ModPath->String());
                    ModulePathOverride = P.is_absolute() || WorkspaceRoot.empty() ? P : (WorkspaceRoot / P);
                }
            }
        }

        Json::Array TokenTypes{"keyword", "type", "function", "variable", "property", "string", "number", "comment",
                               "operator"};
        Json::Object Legend{{"tokenTypes", Json(std::move(TokenTypes))}, {"tokenModifiers", Json(Json::Array{})}};
        Json::Object SemanticTokens{{"legend", Json(std::move(Legend))}, {"full", true}};
        Json::Object Completion{{"triggerCharacters", Json(Json::Array{"."})}};
        Json::Object SignatureHelp{{"triggerCharacters", Json(Json::Array{"(", ","})}};
        Json::Object Caps{
            {"textDocumentSync", 1.0}, // Full
            {"completionProvider", Json(std::move(Completion))},
            {"hoverProvider", true},
            {"definitionProvider", true},
            {"signatureHelpProvider", Json(std::move(SignatureHelp))},
            {"inlayHintProvider", true},
            {"semanticTokensProvider", Json(std::move(SemanticTokens))},
        };
        Json::Object ServerInfo{{"name", "featherc-lsp"}, {"version", "0.4.0"}};
        SendResponse(Id, Json(Json::Object{{"capabilities", Json(std::move(Caps))},
                                           {"serverInfo", Json(std::move(ServerInfo))}}));
    }

    void HandleDidOpen(const Json* ParamsV)
    {
        if (!ParamsV || !ParamsV->IsObject())
            return;
        const auto* Td = Find(ParamsV->Members(), "textDocument");
        if (!Td || !Td->IsObject())
            return;
        const auto* UriV = Find(Td->Members(), "uri");
        const auto* TextV = Find(Td->Members(), "text");
        if (!UriV || !UriV->IsString() || !TextV || !TextV->IsString())
            return;
        auto Path = UriToPath(UriV->String());
        auto Key = NormalizeKey(Path);
        auto& Doc = OpenDocs[Key];
        Doc.Uri = UriV->String();
        Doc.Path = std::move(Path);
        Doc.Text = TextV->String();
        AnalyzeDocument(Doc);
    }

    void HandleDidChange(const Json* ParamsV)
    {
        auto* Doc = GetDocFromParams(ParamsV);
        if (!Doc)
            return;
        const auto* Changes = Find(ParamsV->Members(), "contentChanges");
        if (!Changes || !Changes->IsArray() || Changes->Items().empty())
            return;
        const auto& Last = Changes->Items().back();
        if (Last.IsObject())
        {
            if (const auto* TextV = Find(Last.Members(), "text"); TextV && TextV->IsString())
            {
                Doc->Text = TextV->String();
                AnalyzeDocument(*Doc);
            }
        }
    }

    void HandleDidClose(const Json* ParamsV)
    {
        auto* Doc = GetDocFromParams(ParamsV);
        if (!Doc)
            return;
        SendNotification("textDocument/publishDiagnostics",
                         Json(Json::Object{{"uri", Doc->Uri}, {"diagnostics", Json(Json::Array{})}}));
        OpenDocs.erase(NormalizeKey(Doc->Path));
    }

    Json HandleSemanticTokens(const Json* ParamsV)
    {
        auto* Doc = GetDocFromParams(ParamsV);
        if (!Doc)
            return Json(Json::Object{{"data", Json(Json::Array{})}});
        Json::Array Data;
        std::size_t PrevLine = 0, PrevCol = 0;
        for (const auto& T : Doc->Latest.Tokens)
        {
            std::size_t Ln = T.Line > 0 ? (T.Line - 1) : 0;
            std::size_t Cl = T.Column > 0 ? (T.Column - 1) : 0;
            if (Ln < PrevLine || (Ln == PrevLine && Cl < PrevCol))
                continue;
            std::size_t DeltaLine = Ln - PrevLine;
            std::size_t DeltaStart = (DeltaLine == 0) ? (Cl - PrevCol) : Cl;
            Data.push_back(static_cast<double>(DeltaLine));
            Data.push_back(static_cast<double>(DeltaStart));
            Data.push_back(static_cast<double>(T.Length));
            Data.push_back(static_cast<double>(static_cast<std::uint8_t>(T.Kind)));
            Data.push_back(0.0);
            PrevLine = Ln;
            PrevCol = Cl;
        }
        return Json(Json::Object{{"data", Json(std::move(Data))}});
    }

    // 当当前文件因光标处的残缺语句（如刚敲完 `a.`）无法解析时，临时抹掉光标所在行做一次修复分析，
    // 这样刚刚新声明的局部变量（如上一行的 `Dim a As math.RandomGenerator`）也能立刻被识别！
    AnalysisResult TryRepairedAnalysis(const DocumentState& Doc, std::size_t Offset)
    {
        if (!Doc.Latest.Symbols.empty())
            return Doc.Latest;
        std::string Patched = Doc.Text;
        std::size_t LineStart = Offset;
        while (LineStart > 0 && Patched[LineStart - 1] != '\n')
            --LineStart;
        std::size_t LineEnd = Offset;
        while (LineEnd < Patched.size() && Patched[LineEnd] != '\r' && Patched[LineEnd] != '\n')
            ++LineEnd;
        for (std::size_t I = LineStart; I < LineEnd; ++I)
            Patched[I] = ' ';

        std::string Grammar;
        try { Grammar = LoadHeaderGrammar(Doc.Path, Patched); } catch (...) { return Doc.LastGood; }
        auto Active = std::make_shared<std::set<std::string>>();
        Active->insert(NormalizeKey(Doc.Path));
        auto Repaired = AnalyzeSource(Patched, Grammar, MakeResolver(Doc.Path, Active));
        if (!Repaired.Symbols.empty())
            return Repaired;
        return Doc.LastGood;
    }

    Json HandleCompletion(const Json* ParamsV)
    {
        auto* Doc = GetDocFromParams(ParamsV);
        if (!Doc)
            return Json(Json::Array{});
        auto [Ln, Ch] = GetPositionFromParams(ParamsV);
        std::size_t Offset = LineColToOffset(Doc->Text, Ln, Ch);
        auto Ctx = ExtractCursorContext(Doc->Text, Offset);
        const auto Analysis = TryRepairedAnalysis(*Doc, Offset);

        Json::Array Items;
        std::unordered_set<std::string> Seen;

        if (Ctx.AfterDot && !Ctx.Receiver.empty())
        {
            auto Members = ResolveMembersForReceiver(*Doc, Analysis, Ctx.Receiver, Offset);
            for (const auto& M : Members)
            {
                if (!Seen.insert(M.Name).second)
                    continue;
                Items.push_back(Json(Json::Object{{"label", M.Name},
                                                  {"kind", static_cast<double>(CompletionKindCode(M.Kind))},
                                                  {"detail", M.Detail}}));
            }
            return Json(std::move(Items));
        }

        // 当前作用域可见符号
        for (const auto& S : Analysis.Symbols)
        {
            if (!S.Owner.empty())
                continue;
            if (S.IsLocal && (Offset < S.ScopeStart || Offset > S.ScopeEnd))
                continue;
            if (!Seen.insert(S.Name).second)
                continue;
            Items.push_back(Json(Json::Object{{"label", S.Name},
                                              {"kind", static_cast<double>(CompletionKindCode(S.Kind))},
                                              {"detail", S.Detail}}));
        }
        // 方言类型与关键字
        for (const auto& T : Doc->Latest.Types)
            if (Seen.insert(T).second)
                Items.push_back(Json(Json::Object{{"label", T}, {"kind", 25.0}, {"detail", "type"}}));
        for (const auto& K : Doc->Latest.Keywords)
            if (Seen.insert(K).second)
                Items.push_back(Json(Json::Object{{"label", K}, {"kind", 14.0}, {"detail", "keyword"}}));
        return Json(std::move(Items));
    }

    Json HandleHover(const Json* ParamsV)
    {
        auto* Doc = GetDocFromParams(ParamsV);
        if (!Doc)
            return Json(nullptr);
        auto [Ln, Ch] = GetPositionFromParams(ParamsV);
        std::size_t Offset = LineColToOffset(Doc->Text, Ln, Ch);
        auto Ctx = ExtractCursorContext(Doc->Text, Offset);
        if (Ctx.Word.empty())
            return Json(nullptr);

        std::string Detail;
        const auto& Analysis = EffectiveAnalysis(*Doc);
        if (Ctx.AfterDot && !Ctx.Receiver.empty())
        {
            for (const auto& M : ResolveMembersForReceiver(*Doc, Analysis, Ctx.Receiver, Offset))
                if (M.Name == Ctx.Word)
                {
                    Detail = M.Detail;
                    break;
                }
        }
        else if (const auto* S = FindVisibleSymbol(Analysis, Ctx.Word, Offset))
        {
            Detail = S->Detail;
        }
        if (Detail.empty())
            return Json(nullptr);
        Json::Object Contents{{"kind", "markdown"}, {"value", "```feather\n" + Detail + "\n```"}};
        return Json(Json::Object{{"contents", Json(std::move(Contents))}});
    }

    Json HandleDefinition(const Json* ParamsV)
    {
        auto* Doc = GetDocFromParams(ParamsV);
        if (!Doc)
            return Json(nullptr);
        auto [Ln, Ch] = GetPositionFromParams(ParamsV);
        std::size_t Offset = LineColToOffset(Doc->Text, Ln, Ch);
        auto Ctx = ExtractCursorContext(Doc->Text, Offset);
        if (Ctx.Word.empty())
            return Json(nullptr);

        auto MakeLoc = [](const std::filesystem::path& File, std::size_t Line1, std::size_t Col1)
        {
            std::size_t L = Line1 > 0 ? (Line1 - 1) : 0;
            std::size_t C = Col1 > 0 ? (Col1 - 1) : 0;
            Json::Object Pos{{"line", static_cast<double>(L)}, {"character", static_cast<double>(C)}};
            return Json(Json::Object{{"uri", PathToUri(File)},
                                     {"range", Json(Json::Object{{"start", Pos}, {"end", Pos}})}});
        };

        const auto& Analysis = EffectiveAnalysis(*Doc);
        if (Ctx.AfterDot && !Ctx.Receiver.empty())
        {
            for (const auto& M : ResolveMembersForReceiver(*Doc, Analysis, Ctx.Receiver, Offset))
                if (M.Name == Ctx.Word && M.TargetFile)
                    return MakeLoc(*M.TargetFile, M.TargetLine, M.TargetCol);
            return Json(nullptr);
        }

        if (const auto* S = FindVisibleSymbol(Analysis, Ctx.Word, Offset))
        {
            if (S->Kind == "import")
            {
                if (auto Target = ResolveImportFilePath(Doc->Path, S->ImportSpec))
                    return MakeLoc(*Target, 1, 1);
            }
            return MakeLoc(Doc->Path, S->Line, S->Column);
        }
        return Json(nullptr);
    }

    Json HandleSignatureHelp(const Json* ParamsV)
    {
        auto* Doc = GetDocFromParams(ParamsV);
        if (!Doc)
            return Json(nullptr);
        auto [Ln, Ch] = GetPositionFromParams(ParamsV);
        std::size_t Offset = LineColToOffset(Doc->Text, Ln, Ch);
        auto CallOpt = ExtractCallContext(Doc->Text, Offset);
        if (!CallOpt)
            return Json(nullptr);

        std::string Label;
        std::vector<SymbolParam> Params;
        const auto& Analysis = EffectiveAnalysis(*Doc);
        if (!CallOpt->Receiver.empty())
        {
            for (const auto& M : ResolveMembersForReceiver(*Doc, Analysis, CallOpt->Receiver, Offset))
                if (M.Name == CallOpt->Callee)
                {
                    Label = M.Detail;
                    Params = M.Params;
                    break;
                }
        }
        else if (const auto* S = FindVisibleSymbol(Analysis, CallOpt->Callee, Offset))
        {
            Label = S->Detail;
            Params = S->Params;
        }
        if (Label.empty())
            return Json(nullptr);

        Json::Array ParamItems;
        for (const auto& P : Params)
        {
            std::string PLabel = (P.ByRef ? "byref " : "") + P.Name + (P.Type.empty() ? "" : (": " + P.Type));
            ParamItems.push_back(Json(Json::Object{{"label", PLabel}}));
        }
        Json::Object Sig{{"label", Label}, {"parameters", Json(std::move(ParamItems))}};
        int ActiveParam = Params.empty() ? 0 : std::min(CallOpt->ActiveParam, static_cast<int>(Params.size()) - 1);
        return Json(Json::Object{{"signatures", Json(Json::Array{Json(std::move(Sig))})},
                                 {"activeSignature", 0.0},
                                 {"activeParameter", static_cast<double>(ActiveParam)}});
    }

    Json HandleModuleIndex()
    {
        Json::Array Modules;
        Json::Array Entries;
        std::set<std::string> SeenModules;

        auto EmitEntry = [&](const std::string& ModName, const std::string& Owner, const std::string& Name,
                             const std::string& Kind, const std::string& CallTarget, const std::string& ReceiverType,
                             const std::string& ReturnType, const std::vector<SymbolParam>& Params)
        {
            Json::Array ParamArr;
            for (const auto& P : Params)
            {
                ParamArr.push_back(Json(Json::Object{{"name", P.Name},
                                                     {"type", P.Type},
                                                     {"optional", P.HasDefault}}));
            }
            Entries.push_back(Json(Json::Object{{"module", ModName},
                                                {"owner", Owner},
                                                {"name", Name},
                                                {"kind", Kind},
                                                {"callTarget", CallTarget},
                                                {"receiverType", ReceiverType},
                                                {"returnType", ReturnType},
                                                {"params", Json(std::move(ParamArr))}}));
        };

        // 1. 内置 string 实例方法
        EmitEntry("", "string", "Contains", "instanceMethod", "Contains", "string", "bool",
                  {{"value", "string", false, false}});
        EmitEntry("", "string", "StartsWith", "instanceMethod", "StartsWith", "string", "bool",
                  {{"prefix", "string", false, false}});
        EmitEntry("", "string", "EndsWith", "instanceMethod", "EndsWith", "string", "bool",
                  {{"suffix", "string", false, false}});
        EmitEntry("", "string", "Substring", "instanceMethod", "Substring", "string", "string",
                  {{"start", "number", false, false}, {"length", "number", true, false}});
        EmitEntry("", "string", "Replace", "instanceMethod", "Replace", "string", "string",
                  {{"oldValue", "string", false, false}, {"newValue", "string", false, false}});
        EmitEntry("", "string", "Trim", "instanceMethod", "Trim", "string", "string", {});
        EmitEntry("", "string", "ToLower", "instanceMethod", "ToLower", "string", "string", {});
        EmitEntry("", "string", "ToUpper", "instanceMethod", "ToUpper", "string", "string", {});

        // 2. 扫描模块目录下所有 .fdecl 和 .fe 文件，使用真实编译器前端 AnalyzeSource 提取完整符号
        auto ModDir = EffectiveModuleDir();
        std::error_code Ec;
        if (std::filesystem::is_directory(ModDir, Ec))
        {
            std::vector<std::filesystem::path> DeclFiles, ScriptFiles;
            for (const auto& It : std::filesystem::directory_iterator(ModDir, Ec))
            {
                if (!It.is_regular_file(Ec))
                    continue;
                auto Ext = It.path().extension().string();
                if (Ext == ".fdecl")
                    DeclFiles.push_back(It.path());
                else if (Ext == ".fe")
                    ScriptFiles.push_back(It.path());
            }
            std::sort(DeclFiles.begin(), DeclFiles.end());
            std::sort(ScriptFiles.begin(), ScriptFiles.end());

            auto ScanFile = [&](const std::filesystem::path& FilePath)
            {
                std::string ModName = FilePath.stem().string();
                if (!SeenModules.insert(ModName).second)
                    return;
                Modules.push_back(Json(ModName));
                try
                {
                    std::string Src = ReadSource(FilePath);
                    std::string Gram;
                    try { Gram = LoadHeaderGrammar(FilePath, Src); } catch (...) {}
                    auto Active = std::make_shared<std::set<std::string>>();
                    Active->insert(NormalizeKey(FilePath));
                    auto Res = AnalyzeSource(Src, Gram, MakeResolver(FilePath, Active));
                    std::set<std::string> Dedup;
                    for (const auto& S : Res.Symbols)
                    {
                        if (S.IsLocal || S.Name.empty() || S.Name == "#ctor")
                            continue;
                        if (S.Owner.empty())
                        {
                            if (S.Kind == "function")
                            {
                                std::string Target = ModName + "." + S.Name;
                                if (Dedup.insert("fn:" + Target).second)
                                    EmitEntry(ModName, "", S.Name, "function", Target, "", S.Type, S.Params);
                            }
                            else if (S.Kind == "variable")
                            {
                                std::string Target = ModName + "." + S.Name;
                                if (Dedup.insert("var:" + Target).second)
                                    EmitEntry(ModName, "", S.Name, "const", Target, "", S.Type, {});
                            }
                        }
                        else if (S.Kind == "method")
                        {
                            bool IsStatic = S.Static || S.Detail.starts_with("static ");
                            if (IsStatic)
                            {
                                std::string Target = ModName + "." + S.Owner + "." + S.Name;
                                if (Dedup.insert("sm:" + Target).second)
                                    EmitEntry(ModName, S.Owner, S.Name, "staticMethod", Target, "", S.Type, S.Params);
                            }
                            else
                            {
                                std::string RecvType = ModName + "." + S.Owner;
                                std::string Key = "im:" + RecvType + "." + S.Name;
                                if (Dedup.insert(Key).second)
                                    EmitEntry(ModName, S.Owner, S.Name, "instanceMethod", S.Name, RecvType, S.Type,
                                              S.Params);
                            }
                        }
                    }
                }
                catch (...)
                {
                }
            };

            for (const auto& P : DeclFiles)
                ScanFile(P);
            for (const auto& P : ScriptFiles)
                ScanFile(P);
        }

        return Json(Json::Object{{"modules", Json(std::move(Modules))}, {"entries", Json(std::move(Entries))}});
    }

    Json HandleInlayHints(const Json* ParamsV)
    {
        auto* Doc = GetDocFromParams(ParamsV);
        if (!Doc)
            return Json(Json::Array{});
        Json::Array Hints;
        for (const auto& S : EffectiveAnalysis(*Doc).Symbols)
        {
            if (S.Kind == "variable" && !S.ExplicitType && !S.Type.empty())
            {
                std::size_t L = S.Line > 0 ? (S.Line - 1) : 0;
                std::size_t C = (S.Column > 0 ? (S.Column - 1) : 0) + S.Length;
                Json::Object Pos{{"line", static_cast<double>(L)}, {"character", static_cast<double>(C)}};
                Hints.push_back(Json(Json::Object{{"position", Json(std::move(Pos))},
                                                  {"label", ": " + S.Type},
                                                  {"kind", 1.0}}));
            }
        }
        return Json(std::move(Hints));
    }
};

} // namespace

int RunLspServer(std::optional<std::filesystem::path> ModulePathOverride)
{
    LspServer Server(std::move(ModulePathOverride));
    return Server.Run();
}

} // namespace Feather::Cli
