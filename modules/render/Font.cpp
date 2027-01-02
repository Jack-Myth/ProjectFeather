// 基于 stb_truetype 实现 TTF/OTF/TTC 字体解析与校验、字距调整（Kerning）、文本排版测量、
// 单个字形栅格化与字形图集（GlyphAtlas）烘焙的脚本绑定。
#include "Assets.hpp"
#include <Feather/Utf8.hpp>
#include <unordered_set>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dwrite.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef __EMSCRIPTEN__
#include <emscripten/em_js.h>
#endif
#include <cctype>
#include <unordered_map>
#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include <stb/stb_truetype.h>

namespace Feather::Render
{
// 只读内存映射封装，避免将大型字体文件（如 19MB 的 msyh.ttc）完整拷贝进进程私有堆。
struct MappedFont
{
    const unsigned char* View{};
    size_t Length{};
#ifdef _WIN32
    HANDLE File{INVALID_HANDLE_VALUE};
    HANDLE Mapping{};
#else
    int Fd{-1};
#endif

    MappedFont() = default;
    MappedFont(const MappedFont&) = delete;
    MappedFont& operator=(const MappedFont&) = delete;

    MappedFont(MappedFont&& Other) noexcept
        : View(Other.View), Length(Other.Length),
#ifdef _WIN32
          File(Other.File), Mapping(Other.Mapping)
#else
          Fd(Other.Fd)
#endif
    {
        Other.View = nullptr;
        Other.Length = 0;
#ifdef _WIN32
        Other.File = INVALID_HANDLE_VALUE;
        Other.Mapping = nullptr;
#else
        Other.Fd = -1;
#endif
    }

    ~MappedFont()
    {
#ifdef _WIN32
        if (View)
            UnmapViewOfFile(View);
        if (Mapping)
            CloseHandle(Mapping);
        if (File != INVALID_HANDLE_VALUE)
            CloseHandle(File);
#else
        if (View && Length)
            munmap(const_cast<unsigned char*>(View), Length);
        if (Fd >= 0)
            close(Fd);
#endif
    }

    static bool TryOpen(const std::filesystem::path& Path, MappedFont& Out)
    {
#ifdef _WIN32
        HANDLE F = CreateFileW(Path.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (F == INVALID_HANDLE_VALUE)
            return false;
        LARGE_INTEGER Size{};
        if (!GetFileSizeEx(F, &Size) || Size.QuadPart <= 0 || Size.QuadPart > INT_MAX)
        {
            CloseHandle(F);
            return false;
        }
        HANDLE M = CreateFileMappingW(F, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!M)
        {
            CloseHandle(F);
            return false;
        }
        void* V = MapViewOfFile(M, FILE_MAP_READ, 0, 0, 0);
        if (!V)
        {
            CloseHandle(M);
            CloseHandle(F);
            return false;
        }
        Out.File = F;
        Out.Mapping = M;
        Out.View = static_cast<const unsigned char*>(V);
        Out.Length = static_cast<size_t>(Size.QuadPart);
        return true;
#else
        int Fd = open(Path.c_str(), O_RDONLY);
        if (Fd < 0)
            return false;
        struct stat St{};
        if (fstat(Fd, &St) != 0 || St.st_size <= 0 || St.st_size > INT_MAX)
        {
            close(Fd);
            return false;
        }
        void* V = mmap(nullptr, static_cast<size_t>(St.st_size), PROT_READ, MAP_PRIVATE, Fd, 0);
        if (V == MAP_FAILED)
        {
            close(Fd);
            return false;
        }
        Out.Fd = Fd;
        Out.View = static_cast<const unsigned char*>(V);
        Out.Length = static_cast<size_t>(St.st_size);
        return true;
#endif
    }
};

// 字体对象，持有只读内存映射或原始字体二进制数据，以及 stb_truetype 解析上下文；
// 在 Web（Emscripten）环境下还支持基于浏览器 Canvas 2D 的系统字体后端。
struct Font
{
    static constexpr auto Name = "Font";
    std::string Data;
    MappedFont Mapped;
    stbtt_fontinfo Info{};
#ifdef __EMSCRIPTEN__
    struct WebFontMetrics
    {
        float Ascent{}, Descent{}, Gap{}, Line{};
    };
    bool IsWebSystem{};
    std::string CssFamily;
    int Weight = 400;
    bool Italic{};
    std::unordered_map<int, WebFontMetrics> WebMetricsCache;
    std::unordered_map<int, std::unordered_map<int, double>> WebAdvanceCache;
#endif

    const unsigned char* Bytes() const
    {
        return Mapped.View ? Mapped.View : reinterpret_cast<const unsigned char*>(Data.data());
    }

    size_t Size() const
    {
        return Mapped.View ? Mapped.Length : Data.size();
    }
};

#ifdef __EMSCRIPTEN__
namespace
{
EM_JS(void, FeatherWebFontMetrics,
      (const char* FamilyPtr, int Weight, int Italic, double SizePx, double* OutAscent, double* OutDescent,
       double* OutLine),
      {
          var st = globalThis.__featherWebFont;
          if (!st)
          {
              var canvas = null;
              if (typeof OffscreenCanvas !== "undefined")
                  canvas = new OffscreenCanvas(64, 64);
              else if (typeof document !== "undefined" && document.createElement)
              {
                  canvas = document.createElement("canvas");
                  canvas.width = 64;
                  canvas.height = 64;
              }
              var ctx = canvas ? canvas.getContext("2d", {willReadFrequently : true}) : null;
              st = globalThis.__featherWebFont = {canvas : canvas, ctx : ctx};
          }
          if (!st.ctx)
          {
              var a = SizePx * 0.8;
              var d = SizePx * 0.2;
              HEAPF64[OutAscent >> 3] = a;
              HEAPF64[OutDescent >> 3] = -d;
              HEAPF64[OutLine >> 3] = SizePx * 1.15;
              return;
          }
          var family = UTF8ToString(FamilyPtr);
          var ctx = st.ctx;
          ctx.font = (Italic ? "italic " : "") + Weight + " " + SizePx + "px " + family;
          ctx.textBaseline = "alphabetic";
          ctx.textAlign = "left";
          var m = ctx.measureText("Hg\u4e2d");
          var a = (typeof m.fontBoundingBoxAscent === "number" && m.fontBoundingBoxAscent > 0)
                      ? m.fontBoundingBoxAscent
                      : ((typeof m.actualBoundingBoxAscent === "number" && m.actualBoundingBoxAscent > 0)
                             ? m.actualBoundingBoxAscent
                             : SizePx * 0.8);
          var d = (typeof m.fontBoundingBoxDescent === "number" && m.fontBoundingBoxDescent > 0)
                      ? m.fontBoundingBoxDescent
                      : ((typeof m.actualBoundingBoxDescent === "number" && m.actualBoundingBoxDescent > 0)
                             ? m.actualBoundingBoxDescent
                             : SizePx * 0.2);
          HEAPF64[OutAscent >> 3] = a;
          HEAPF64[OutDescent >> 3] = -d;
          HEAPF64[OutLine >> 3] = Math.max(a + d, SizePx * 1.1);
      });

EM_JS(double, FeatherWebFontMeasureCodepoint,
      (const char* FamilyPtr, int Weight, int Italic, double SizePx, int Codepoint),
      {
          var st = globalThis.__featherWebFont;
          if (!st || !st.ctx)
              return Codepoint > 0x2e7f ? SizePx : SizePx * 0.55;
          var family = UTF8ToString(FamilyPtr);
          var ctx = st.ctx;
          ctx.font = (Italic ? "italic " : "") + Weight + " " + SizePx + "px " + family;
          ctx.textBaseline = "alphabetic";
          ctx.textAlign = "left";
          return ctx.measureText(String.fromCodePoint(Codepoint)).width;
      });

EM_JS(void, FeatherWebFontGlyphBox,
      (const char* FamilyPtr, int Weight, int Italic, double SizePx, int Codepoint, int* OutX, int* OutY, int* OutW,
       int* OutH, double* OutAdvance),
      {
          var st = globalThis.__featherWebFont;
          if (!st || !st.ctx)
          {
              var adv = Codepoint > 0x2e7f ? SizePx : SizePx * 0.55;
              HEAP32[OutX >> 2] = 0;
              HEAP32[OutY >> 2] = 0;
              HEAP32[OutW >> 2] = 0;
              HEAP32[OutH >> 2] = 0;
              HEAPF64[OutAdvance >> 3] = adv;
              return;
          }
          var family = UTF8ToString(FamilyPtr);
          var ctx = st.ctx;
          ctx.font = (Italic ? "italic " : "") + Weight + " " + SizePx + "px " + family;
          ctx.textBaseline = "alphabetic";
          ctx.textAlign = "left";
          var ch = String.fromCodePoint(Codepoint);
          var m = ctx.measureText(ch);
          HEAPF64[OutAdvance >> 3] = m.width;
          if (Codepoint === 32 || Codepoint === 9 || Codepoint === 160)
          {
              HEAP32[OutX >> 2] = 0;
              HEAP32[OutY >> 2] = 0;
              HEAP32[OutW >> 2] = 0;
              HEAP32[OutH >> 2] = 0;
              return;
          }
          var abL = typeof m.actualBoundingBoxLeft === "number" ? m.actualBoundingBoxLeft : 0;
          var abR = typeof m.actualBoundingBoxRight === "number" ? m.actualBoundingBoxRight : m.width;
          var abA = typeof m.actualBoundingBoxAscent === "number" ? m.actualBoundingBoxAscent : SizePx * 0.8;
          var abD = typeof m.actualBoundingBoxDescent === "number" ? m.actualBoundingBoxDescent : SizePx * 0.2;
          if (abL + abR <= 0 || abA + abD <= 0)
          {
              HEAP32[OutX >> 2] = 0;
              HEAP32[OutY >> 2] = 0;
              HEAP32[OutW >> 2] = 0;
              HEAP32[OutH >> 2] = 0;
              return;
          }
          var x0 = Math.floor(-abL) - 1;
          var y0 = Math.floor(-abA) - 1;
          var x1 = Math.ceil(abR) + 1;
          var y1 = Math.ceil(abD) + 1;
          HEAP32[OutX >> 2] = x0;
          HEAP32[OutY >> 2] = y0;
          HEAP32[OutW >> 2] = Math.max(0, x1 - x0);
          HEAP32[OutH >> 2] = Math.max(0, y1 - y0);
      });

EM_JS(void, FeatherWebFontPaintGlyph,
      (const char* FamilyPtr, int Weight, int Italic, double SizePx, int Codepoint, int BoxX, int BoxY, int BoxW,
       int BoxH, unsigned char* OutAlpha, int OutStride),
      {
          var st = globalThis.__featherWebFont;
          if (!st || !st.ctx || BoxW <= 0 || BoxH <= 0)
              return;
          var canvas = st.canvas;
          if (canvas.width < BoxW)
              canvas.width = Math.max(BoxW, canvas.width * 2);
          if (canvas.height < BoxH)
              canvas.height = Math.max(BoxH, canvas.height * 2);
          var ctx = st.ctx;
          ctx.clearRect(0, 0, BoxW, BoxH);
          ctx.font = (Italic ? "italic " : "") + Weight + " " + SizePx + "px " + UTF8ToString(FamilyPtr);
          ctx.textBaseline = "alphabetic";
          ctx.textAlign = "left";
          ctx.fillStyle = "#ffffff";
          ctx.fillText(String.fromCodePoint(Codepoint), -BoxX, -BoxY);
          var data = ctx.getImageData(0, 0, BoxW, BoxH).data;
          for (var y = 0; y < BoxH; ++y)
          {
              var dstRow = OutAlpha + y * OutStride;
              var srcRow = y * BoxW * 4;
              for (var x = 0; x < BoxW; ++x)
                  HEAPU8[dstRow + x] = data[srcRow + x * 4 + 3];
          }
      });

int WebSizeKey(double SizePx)
{
    return std::max(1, int(std::lround(SizePx * 64.0)));
}

const Font::WebFontMetrics& GetWebMetrics(Font& P, double SizePx)
{
    int Key = WebSizeKey(SizePx);
    if (auto It = P.WebMetricsCache.find(Key); It != P.WebMetricsCache.end())
        return It->second;
    double A = 0, D = 0, L = 0;
    double Quantized = Key / 64.0;
    FeatherWebFontMetrics(P.CssFamily.c_str(), P.Weight, P.Italic ? 1 : 0, Quantized, &A, &D, &L);
    Font::WebFontMetrics M;
    M.Ascent = float(A);
    M.Descent = float(D);
    M.Line = float(L);
    M.Gap = std::max(0.f, M.Line - (M.Ascent - M.Descent));
    return P.WebMetricsCache.emplace(Key, M).first->second;
}

double GetWebAdvance(Font& P, double SizePx, int Cp)
{
    int Key = WebSizeKey(SizePx);
    auto& Table = P.WebAdvanceCache[Key];
    if (auto It = Table.find(Cp); It != Table.end())
        return It->second;
    double Adv = FeatherWebFontMeasureCodepoint(P.CssFamily.c_str(), P.Weight, P.Italic ? 1 : 0, Key / 64.0, Cp);
    Table.emplace(Cp, Adv);
    return Adv;
}
} // namespace
#endif

Ptr<Font> FontArg(Frame& F)
{
    return Get<Font>(F, F.Argument(0));
}

float Kern(Font& P, int LeftGlyph, int RightGlyph, float Scale)
{
#ifdef __EMSCRIPTEN__
    if (P.IsWebSystem)
        return 0.f;
#endif
    return stbtt_GetGlyphKernAdvance(&P.Info, LeftGlyph, RightGlyph) * Scale;
}

// 校验 TTC/TTF/OTF 文件头与核心表（head/hhea/maxp/cmap）边界后初始化 stb_truetype 字体。
static Value InitFontAt(Frame& F, Ptr<Font> P, int Index)
{
    size_t Len = P->Size();
    Check(Len >= 12 && Len <= INT_MAX, "invalid font header");
    auto B = P->Bytes();
    auto U32 = [](const unsigned char* S)
    {
        return uint32_t(S[0]) << 24 | uint32_t(S[1]) << 16 | uint32_t(S[2]) << 8 | S[3];
    };
    if (U32(B) == 0x74746366)
    {
        uint32_t Faces = U32(B + 8);
        Check(Faces <= (Len - 12) / 4 && uint32_t(Index) < Faces, "invalid TTC face directory");
    }
    int Offset = stbtt_GetFontOffsetForIndex(B, Index);
    Check(Offset >= 0 && size_t(Offset) <= Len - 12, "invalid font face index or offset");
    auto Face = B + Offset;
    Check(U32(Face) == 0x00010000 || U32(Face) == 0x4f54544f || U32(Face) == 0x74727565, "expected TTF or OTF");
    int Tables = Face[4] * 256 + Face[5];
    Check(size_t(Offset) + 12u + 16u * Tables <= Len, "truncated font directory");
    for (int I = 0; I < Tables; ++I)
    {
        auto Entry = Face + 12 + I * 16;
        auto Start = U32(Entry + 8), Length = U32(Entry + 12);
        Check(uint64_t(Start) + Length <= Len, "truncated font table");
        std::string_view Tag(reinterpret_cast<const char*>(Entry), 4);
        if (Tag == "head")
            Check(Length >= 54, "truncated font header table");
        if (Tag == "hhea")
            Check(Length >= 36, "truncated horizontal metrics header");
        if (Tag == "maxp")
            Check(Length >= 6, "truncated glyph count");
        if (Tag == "cmap")
        {
            Check(Length >= 4, "truncated character map");
            auto Map = B + Start;
            unsigned Records = unsigned(Map[2]) * 256 + Map[3];
            Check(Records <= (Length - 4) / 8, "truncated character map directory");
            for (unsigned J = 0; J < Records; ++J)
                Check(U32(Map + 8 + 8 * J) <= Length - 4, "invalid character map offset");
        }
    }
    Check(stbtt_InitFont(&P->Info, B, Offset) != 0, "unsupported font");
    return Wrap(F, P);
}

static Value InitFont(Frame& F, Ptr<Font> P)
{
    int Index = UInt(F.ArgumentOrDefault(1), 0, INT_MAX);
    return InitFontAt(F, std::move(P), Index);
}

static Value Decode(Frame& F, std::string Data)
{
    auto P = std::make_shared<Font>();
    P->Data = std::move(Data);
    return InitFont(F, std::move(P));
}

static Value LoadFont(Frame& F)
{
    auto Path = AssetPath(F.Argument(0).AsString());
    bool UseMap = F.ArgumentOrDefault(2).GetType() == ValueType::Null ? true : F.ArgumentOrDefault(2).AsBool();
    if (UseMap)
    {
        auto P = std::make_shared<Font>();
        if (MappedFont::TryOpen(Path, P->Mapped))
            return InitFont(F, std::move(P));
    }
    return Decode(F, ReadAsset(Path));
}

namespace
{
std::string TrimFontToken(std::string_view S)
{
    size_t B = 0, E = S.size();
    while (B < E && std::isspace(static_cast<unsigned char>(S[B])))
        ++B;
    while (E > B && std::isspace(static_cast<unsigned char>(S[E - 1])))
        --E;
    if (E - B >= 2 && ((S[B] == '"' && S[E - 1] == '"') || (S[B] == '\'' && S[E - 1] == '\'')))
    {
        ++B;
        --E;
    }
    return std::string(S.substr(B, E - B));
}

std::string LowerAscii(std::string_view S)
{
    std::string Out;
    Out.reserve(S.size());
    for (unsigned char C : S)
        Out.push_back(static_cast<char>(std::tolower(C)));
    return Out;
}

std::vector<std::string> SplitFontFamilies(const std::string& List)
{
    std::vector<std::string> Result;
    size_t Start = 0;
    while (Start <= List.size())
    {
        size_t Comma = List.find(',', Start);
        auto Part = TrimFontToken(Comma == std::string::npos ? std::string_view(List).substr(Start)
                                                             : std::string_view(List).substr(Start, Comma - Start));
        if (!Part.empty())
            Result.push_back(std::move(Part));
        if (Comma == std::string::npos)
            break;
        Start = Comma + 1;
    }
    return Result;
}

#ifdef __EMSCRIPTEN__
bool IsCssGenericFamily(const std::string& Lower)
{
    return Lower == "sans-serif" || Lower == "serif" || Lower == "monospace" || Lower == "cursive" ||
           Lower == "fantasy" || Lower == "system-ui" || Lower == "ui-sans-serif" || Lower == "ui-serif" ||
           Lower == "ui-monospace" || Lower == "ui-rounded";
}

std::string BuildCssFontFamily(const std::string& FamilyList)
{
    auto Tokens = SplitFontFamilies(FamilyList);
    if (Tokens.empty())
        return "system-ui, sans-serif";
    std::string Out;
    for (const auto& Tok : Tokens)
    {
        if (!Out.empty())
            Out += ", ";
        auto Lower = LowerAscii(Tok);
        if (IsCssGenericFamily(Lower))
        {
            Out += Lower;
            continue;
        }
        Out.push_back('"');
        for (char C : Tok)
        {
            if (C == '"' || C == '\\')
                Out.push_back('\\');
            Out.push_back(C);
        }
        Out.push_back('"');
    }
    return Out;
}
#elif defined(_WIN32)
template <class I> struct ComRef
{
    I* Ptr{};
    ComRef() = default;
    ComRef(const ComRef&) = delete;
    ComRef& operator=(const ComRef&) = delete;
    ~ComRef()
    {
        if (Ptr)
            Ptr->Release();
    }
    I** Put()
    {
        if (Ptr)
        {
            Ptr->Release();
            Ptr = nullptr;
        }
        return &Ptr;
    }
};

std::wstring Utf8ToWide(const std::string& S)
{
    if (S.empty())
        return {};
    int Len = MultiByteToWideChar(CP_UTF8, 0, S.data(), static_cast<int>(S.size()), nullptr, 0);
    if (Len <= 0)
        return {};
    std::wstring Out(static_cast<size_t>(Len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, S.data(), static_cast<int>(S.size()), Out.data(), Len);
    return Out;
}

bool TryResolveDirectWriteFont(const std::vector<std::string>& Candidates, int Weight, bool Italic,
                               std::filesystem::path& OutPath, int& OutFaceIndex)
{
    using CreateFactoryFn = HRESULT(WINAPI*)(DWRITE_FACTORY_TYPE, REFIID, IUnknown**);
    HMODULE Mod = LoadLibraryW(L"dwrite.dll");
    if (!Mod)
        return false;
    auto Guard = std::shared_ptr<void>(nullptr, [Mod](void*) { FreeLibrary(Mod); });
    auto CreateFactory = reinterpret_cast<CreateFactoryFn>(GetProcAddress(Mod, "DWriteCreateFactory"));
    if (!CreateFactory)
        return false;

    ComRef<IDWriteFactory> Factory;
    if (FAILED(CreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                             reinterpret_cast<IUnknown**>(Factory.Put()))) ||
        !Factory.Ptr)
        return false;

    ComRef<IDWriteFontCollection> Collection;
    if (FAILED(Factory.Ptr->GetSystemFontCollection(Collection.Put(), FALSE)) || !Collection.Ptr)
        return false;

    auto DWeight = static_cast<DWRITE_FONT_WEIGHT>(std::clamp(Weight, 1, 999));
    auto DStyle = Italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL;

    for (const auto& Name : Candidates)
    {
        auto Wide = Utf8ToWide(Name);
        if (Wide.empty())
            continue;
        UINT32 FamilyIndex = 0;
        BOOL Exists = FALSE;
        if (FAILED(Collection.Ptr->FindFamilyName(Wide.c_str(), &FamilyIndex, &Exists)) || !Exists)
            continue;

        ComRef<IDWriteFontFamily> Family;
        if (FAILED(Collection.Ptr->GetFontFamily(FamilyIndex, Family.Put())) || !Family.Ptr)
            continue;

        ComRef<IDWriteFont> Match;
        if (FAILED(Family.Ptr->GetFirstMatchingFont(DWeight, DWRITE_FONT_STRETCH_NORMAL, DStyle, Match.Put())) ||
            !Match.Ptr)
            continue;

        ComRef<IDWriteFontFace> Face;
        if (FAILED(Match.Ptr->CreateFontFace(Face.Put())) || !Face.Ptr)
            continue;

        UINT32 FileCount = 1;
        ComRef<IDWriteFontFile> FontFile;
        if (FAILED(Face.Ptr->GetFiles(&FileCount, FontFile.Put())) || FileCount == 0 || !FontFile.Ptr)
            continue;

        ComRef<IDWriteFontFileLoader> Loader;
        if (FAILED(FontFile.Ptr->GetLoader(Loader.Put())) || !Loader.Ptr)
            continue;

        ComRef<IDWriteLocalFontFileLoader> LocalLoader;
        if (FAILED(Loader.Ptr->QueryInterface(__uuidof(IDWriteLocalFontFileLoader),
                                              reinterpret_cast<void**>(LocalLoader.Put()))) ||
            !LocalLoader.Ptr)
            continue;

        const void* Key = nullptr;
        UINT32 KeySize = 0;
        if (FAILED(FontFile.Ptr->GetReferenceKey(&Key, &KeySize)) || !Key)
            continue;

        UINT32 PathLen = 0;
        if (FAILED(LocalLoader.Ptr->GetFilePathLengthFromKey(Key, KeySize, &PathLen)) || PathLen == 0)
            continue;

        std::wstring PathBuf(PathLen + 1, L'\0');
        if (FAILED(LocalLoader.Ptr->GetFilePathFromKey(Key, KeySize, PathBuf.data(), PathLen + 1)))
            continue;
        PathBuf.resize(PathLen);
        OutPath = std::filesystem::path(PathBuf);
        OutFaceIndex = static_cast<int>(Face.Ptr->GetIndex());
        return true;
    }
    return false;
}
#endif
} // namespace

static Value LoadSystemFont(Frame& F)
{
    std::string Family = Null(F.ArgumentOrDefault(0)) ? std::string() : F.ArgumentOrDefault(0).AsString();
    int Weight = Null(F.ArgumentOrDefault(1)) ? 400 : int(UInt(F.ArgumentOrDefault(1), 100, 900));
    bool Italic = Null(F.ArgumentOrDefault(2)) ? false : F.ArgumentOrDefault(2).AsBool();

#ifdef __EMSCRIPTEN__
    auto P = std::make_shared<Font>();
    P->IsWebSystem = true;
    P->CssFamily = BuildCssFontFamily(Family);
    P->Weight = Weight;
    P->Italic = Italic;
    return Wrap(F, std::move(P));
#elif defined(_WIN32)
    auto RawTokens = SplitFontFamilies(Family);
    if (RawTokens.empty())
        RawTokens.push_back("sans-serif");
    std::vector<std::string> Candidates;
    auto PushExpanded = [&](const std::string& Tok)
    {
        auto Low = LowerAscii(Tok);
        if (Low == "sans-serif" || Low == "system-ui" || Low == "ui-sans-serif")
        {
            for (const char* N : {"Microsoft YaHei UI", "Microsoft YaHei", "Segoe UI", "Arial"})
                Candidates.emplace_back(N);
        }
        else if (Low == "serif" || Low == "ui-serif")
        {
            for (const char* N : {"SimSun", "Georgia", "Times New Roman"})
                Candidates.emplace_back(N);
        }
        else if (Low == "monospace" || Low == "ui-monospace")
        {
            for (const char* N : {"Cascadia Mono", "Consolas", "Courier New"})
                Candidates.emplace_back(N);
        }
        else
        {
            Candidates.push_back(Tok);
        }
    };
    for (const auto& Tok : RawTokens)
        PushExpanded(Tok);

    std::filesystem::path ResolvedPath;
    int FaceIndex = 0;
    if (TryResolveDirectWriteFont(Candidates, Weight, Italic, ResolvedPath, FaceIndex))
    {
        auto P = std::make_shared<Font>();
        if (MappedFont::TryOpen(ResolvedPath, P->Mapped))
            return InitFontAt(F, std::move(P), FaceIndex);
        P->Data = ReadAsset(ResolvedPath);
        return InitFontAt(F, std::move(P), FaceIndex);
    }
    throw std::runtime_error("unable to locate system font: " + (Family.empty() ? std::string("default") : Family));
#else
    (void)Weight;
    (void)Italic;
    static const char* PosixFallbacks[] = {
        "/System/Library/Fonts/PingFang.ttc",
        "/System/Library/Fonts/Helvetica.ttc",
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    };
    for (const char* Candidate : PosixFallbacks)
    {
        auto P = std::make_shared<Font>();
        if (MappedFont::TryOpen(Candidate, P->Mapped))
            return InitFontAt(F, std::move(P), 0);
    }
    throw std::runtime_error("unable to locate system font: " + (Family.empty() ? std::string("default") : Family));
#endif
}

std::vector<int> Codepoints(const std::string& Text)
{
    ValidateUtf8(Text);
    std::vector<int> Result;
    for (size_t I = 0; I < Text.size();)
    {
        unsigned char C = Text[I++];
        int Extra = C < 128 ? 0 : C < 224 ? 1 : C < 240 ? 2 : 3;
        int Point = Extra ? C & (127 >> (Extra + 1)) : C;
        while (Extra--)
            Point = (Point << 6) | (Text[I++] & 63);
        Result.push_back(Point);
    }
    return Result;
}

int Point(const Value& V)
{
    int C = UInt(V, 0, 0x10ffff);
    Check(C < 0xd800 || C > 0xdfff, "invalid Unicode scalar");
    return C;
}

Metrics::Metrics(Font& P, const Value& Size)
{
    double S = Size.AsNumber();
    Check(S > 0 && S <= 65535, "invalid font size");
#ifdef __EMSCRIPTEN__
    if (P.IsWebSystem)
    {
        Scale = float(S);
        const auto& M = GetWebMetrics(P, S);
        Ascent = M.Ascent;
        Descent = M.Descent;
        Gap = M.Gap;
        Line = M.Line;
        return;
    }
#endif
    Scale = stbtt_ScaleForPixelHeight(&P.Info, float(S));
    int A, D, G;
    stbtt_GetFontVMetrics(&P.Info, &A, &D, &G);
    Check(std::isfinite(Scale) && Scale > 0, "invalid font metrics");
    Ascent = A * Scale;
    Descent = D * Scale;
    Gap = G * Scale;
    Line = Ascent - Descent + Gap;
}

Glyph::Glyph(Font& P, int C, float Scale)
{
#ifdef __EMSCRIPTEN__
    if (P.IsWebSystem)
    {
        Id = C;
        int Bx = 0, By = 0, Bw = 0, Bh = 0;
        double Adv = 0.0;
        FeatherWebFontGlyphBox(P.CssFamily.c_str(), P.Weight, P.Italic ? 1 : 0, double(Scale), C, &Bx, &By, &Bw, &Bh,
                               &Adv);
        X = Bx;
        Y = By;
        W = Bw;
        H = Bh;
        Advance = Adv;
        P.WebAdvanceCache[WebSizeKey(double(Scale))].emplace(C, Adv);
        return;
    }
#endif
    Id = stbtt_FindGlyphIndex(&P.Info, C);
    int Right, Bottom, Ax, Bearing;
    stbtt_GetGlyphBitmapBox(&P.Info, Id, Scale, Scale, &X, &Y, &Right, &Bottom);
    W = Right - X;
    H = Bottom - Y;
    stbtt_GetGlyphHMetrics(&P.Info, Id, &Ax, &Bearing);
    Advance = Ax * Scale;
}

void Glyph::Paint(Font& P, float Scale, Image& Out, int Left, int Top) const
{
    if (!W || !H)
        return;
#ifdef __EMSCRIPTEN__
    if (P.IsWebSystem)
    {
        auto* Dst = reinterpret_cast<unsigned char*>(Out.Pixels.data()) + size_t(Top) * Out.Width + Left;
        FeatherWebFontPaintGlyph(P.CssFamily.c_str(), P.Weight, P.Italic ? 1 : 0, double(Scale), Id, X, Y, W, H, Dst,
                                 Out.Width);
        return;
    }
#endif
    stbtt_MakeGlyphBitmap(&P.Info,
                          reinterpret_cast<unsigned char*>(Out.Pixels.data()) + size_t(Top) * Out.Width + Left, W, H,
                          Out.Width, Scale, Scale, Id);
}

struct RasterizedGlyph
{
    Glyph Shape;
    Value Image;
};

struct AtlasGlyph
{
    Glyph Shape;
    int Codepoint, X, Y;
    double U0, V0, U1, V1;
};

struct GlyphAtlas
{
    Value Image, Glyphs;
    int Width, Height;
    Metrics FontMetrics;
};

template <class Registration> void GlyphProperties(Registration& Type)
{
    Type.Property("Width", T::Number, [](const auto& G) { return N(G.Shape.W); });
    Type.Property("Height", T::Number, [](const auto& G) { return N(G.Shape.H); });
    Type.Property("Advance", T::Number, [](const auto& G) { return N(G.Shape.Advance); });
    Type.Property("BearingX", T::Number, [](const auto& G) { return N(G.Shape.X); });
    Type.Property("BearingY", T::Number, [](const auto& G) { return N(-G.Shape.Y); });
}

// 按行架式（shelf packing）将去重后的字符集光栅化到单张字形图集，并计算每个字形的 UV 坐标。
Value Atlas(Font& P, Frame& F, NativeRegistry::ClassKey<AtlasGlyph> EntryKey,
            NativeRegistry::ClassKey<GlyphAtlas> AtlasKey)
{
    auto& Input = F.Argument(0);
    std::vector<int> Points;
    if (Input.GetType() == ValueType::String)
        Points = Codepoints(Input.AsString());
    else
    {
        auto& A = Array(Input);
        for (size_t I = 0; I < A.GetArrayLength(); ++I)
            Points.push_back(Point(A.GetArrayElement(I)));
    }
    Metrics M(P, F.Argument(1));
    int W = Dimension(F.ArgumentOrDefault(2)), H = Dimension(F.ArgumentOrDefault(3)),
        Pad = UInt(F.ArgumentOrDefault(4), 0, 65535);
    auto Format = F.ArgumentOrDefault(5).AsString();
    Check(Format == "R8" || Format == "RGBA8", "expected R8 or RGBA8");
    auto Img = BlankImage(W, H, 1);
    auto Entries = F.Machine().CreateArray(F.Machine().NativeDescriptor(EntryKey.Id));
    std::unordered_set<int> Seen;
    int X = Pad, Y = Pad, Row = 0;
    for (int C : Points)
    {
        if (!Seen.insert(C).second)
            continue;
        Glyph G(P, C, M.Scale);
        int Left = 0, Top = 0;
        if (G.W && G.H)
        {
            Check(G.W <= W - 2 * Pad, "glyph exceeds atlas width");
            if (X > W - G.W - Pad)
            {
                X = Pad;
                Y += Row + Pad;
                Row = 0;
            }
            Check(Y <= H - G.H - Pad, "font atlas is full");
            Left = X;
            Top = Y;
            G.Paint(P, M.Scale, *Img, X, Y);
            X += G.W + Pad;
            Row = std::max(Row, G.H);
        }
        Entries->AppendArray(EntryKey.In(F.Machine())
                                 .New(AtlasGlyph{G, C, Left, Top, double(Left) / W, double(Top) / H,
                                                 double(Left + G.W) / W, double(Top + G.H) / H}));
    }
    if (Format == "RGBA8")
    {
        auto Rgba = BlankImage(W, H, 4);
        WriteWhiteCoverage(reinterpret_cast<uint8_t*>(Rgba->Pixels.data()), Img->Pixels);
        Img = std::move(Rgba);
    }
    auto Glyphs = Value::FromScript(Entries);
    auto Result = AtlasKey.In(F.Machine()).New(GlyphAtlas{Wrap(F, Img), Glyphs, W, H, M});
    Result.AsNativeObject()->SetGcVisibleMember("Glyphs", Glyphs);
    return Result;
}

// 向 NativeRegistry 导出 FontMetrics、TextMetrics、RasterizedGlyph、AtlasGlyph、GlyphAtlas 与 Font 类。
void ExportFont(NativeRegistry& R)
{
    auto FontMetrics = R.Class<Metrics>("FontMetrics");
    FontMetrics.Property("Ascent", T::Number, [](const auto& V) { return Value::Number(V.Ascent); });
    FontMetrics.Property("Descent", T::Number, [](const auto& V) { return Value::Number(V.Descent); });
    FontMetrics.Property("LineGap", T::Number, [](const auto& V) { return Value::Number(V.Gap); });
    FontMetrics.Property("LineHeight", T::Number, [](const auto& V) { return Value::Number(V.Line); });

    struct Measurement
    {
        double Width, Height, Baseline, LineHeight;
    };

    auto TextMetrics = R.Class<Measurement>("TextMetrics");
    TextMetrics.Property("Width", T::Number, [](const auto& V) { return Value::Number(V.Width); });
    TextMetrics.Property("Height", T::Number, [](const auto& V) { return Value::Number(V.Height); });
    TextMetrics.Property("Baseline", T::Number, [](const auto& V) { return Value::Number(V.Baseline); });
    TextMetrics.Property("LineHeight", T::Number, [](const auto& V) { return Value::Number(V.LineHeight); });
    auto Raster = R.Class<RasterizedGlyph>("RasterizedGlyph");
    GlyphProperties(Raster);
    Raster.Property("Image", Key<Image>().Id, [](const auto& G) { return G.Image; });
    auto Entry = R.Class<AtlasGlyph>("AtlasGlyph");
    GlyphProperties(Entry);
    Entry.Property("Codepoint", T::Number, [](const auto& G) { return N(G.Codepoint); });
    Entry.Property("X", T::Number, [](const auto& G) { return N(G.X); });
    Entry.Property("Y", T::Number, [](const auto& G) { return N(G.Y); });
    Entry.Property("U0", T::Number, [](const auto& G) { return N(G.U0); });
    Entry.Property("V0", T::Number, [](const auto& G) { return N(G.V0); });
    Entry.Property("U1", T::Number, [](const auto& G) { return N(G.U1); });
    Entry.Property("V1", T::Number, [](const auto& G) { return N(G.V1); });
    auto AtlasType = R.Class<GlyphAtlas>("GlyphAtlas");
    AtlasType.Property("Image", Key<Image>().Id, [](const auto& A) { return A.Image; });
    AtlasType.Property("Glyphs", AtlasType.Type("Array<AtlasGlyph>"), [](const auto& A) { return A.Glyphs; });
    AtlasType.Property("Width", T::Number, [](const auto& A) { return N(A.Width); });
    AtlasType.Property("Height", T::Number, [](const auto& A) { return N(A.Height); });
    AtlasType.Property("Ascent", T::Number, [](const auto& A) { return N(A.FontMetrics.Ascent); });
    AtlasType.Property("Descent", T::Number, [](const auto& A) { return N(A.FontMetrics.Descent); });
    AtlasType.Property("LineHeight", T::Number, [](const auto& A) { return N(A.FontMetrics.Line); });
    auto C = R.Class<Ptr<Font>>(Font::Name);
    C.StaticMethod("Load",
                   {C.Key.Id, {{"path", T::String}, {"faceIndex", T::Number, N(0)}, {"memoryMap", T::Bool, Value::Bool(true)}}},
                   LoadFont);
    C.StaticMethod("LoadSystem",
                   {C.Key.Id,
                    {{"family", T::String, Value::String("")},
                     {"weight", T::Number, N(400)},
                     {"italic", T::Bool, Value::Bool(false)}}},
                   LoadSystemFont);
    C.StaticMethod("Decode", {C.Key.Id, {{"bytes", T::Buffer}, {"faceIndex", T::Number, N(0)}}},
                   [](Frame& F) { return Decode(F, Bytes(F.Argument(0))); });
    Method(C, "GetKerning", {T::Number, {{"codepoint1", T::Number}, {"codepoint2", T::Number}, {"size", T::Number}}},
           [](Font& P, Frame& F)
           {
               Metrics M(P, F.Argument(2));
#ifdef __EMSCRIPTEN__
               if (P.IsWebSystem)
                   return N(0.0);
#endif
               return N(stbtt_GetCodepointKernAdvance(&P.Info, Point(F.Argument(0)), Point(F.Argument(1))) * M.Scale);
           });
    Method(C, "GetMetrics", {FontMetrics.Key.Id, {{"size", T::Number}}},
           [Key = FontMetrics.Key](Font& P, Frame& F) { return Key.In(F.Machine()).New(P, F.Argument(0)); });
    Method(C, "MeasureText", {TextMetrics.Key.Id, {{"text", T::String}, {"size", T::Number}}},
           [Key = TextMetrics.Key](Font& P, Frame& F)
           {
               Metrics M(P, F.Argument(1));
               double Width = 0, Line = 0;
               int Lines = 1, Prev = -1;
               for (int Cp : Codepoints(F.Argument(0).AsString()))
               {
                   if (Cp == '\n')
                   {
                       Width = std::max(Width, Line);
                       Line = 0;
                       ++Lines;
                       Prev = -1;
                       continue;
                   }
#ifdef __EMSCRIPTEN__
                   if (P.IsWebSystem)
                   {
                       Line += GetWebAdvance(P, double(M.Scale), Cp);
                       Prev = Cp;
                       continue;
                   }
#endif
                   int Id = stbtt_FindGlyphIndex(&P.Info, Cp), Advance, Bearing;
                   stbtt_GetGlyphHMetrics(&P.Info, Id, &Advance, &Bearing);
                   if (Prev >= 0)
                       Line += stbtt_GetGlyphKernAdvance(&P.Info, Prev, Id) * M.Scale;
                   Line += Advance * M.Scale;
                   Prev = Id;
               }
               return Key.In(F.Machine()).New(Measurement{std::max(Width, Line), Lines * M.Line, M.Ascent, M.Line});
           });
    Method(C, "RasterizeGlyph", {Raster.Key.Id, {{"codepoint", T::Number}, {"size", T::Number}}},
           [Key = Raster.Key](Font& P, Frame& F)
           {
               Metrics M(P, F.Argument(1));
               Glyph G(P, Point(F.Argument(0)), M.Scale);
               auto I = BlankImage(G.W, G.H, 1);
               G.Paint(P, M.Scale, *I, 0, 0);
               return Key.In(F.Machine()).New(RasterizedGlyph{G, Wrap(F, I)});
           });
    Method(C, "BakeAtlas",
           {AtlasType.Key.Id,
            {{"textOrCodepoints", T::Dynamic},
             {"size", T::Number},
             {"atlasWidth", T::Number, N(512)},
             {"atlasHeight", T::Number, N(512)},
             {"padding", T::Number, N(1)},
             {"format", T::String, Value::String("R8")}}},
           [GlyphKey = Entry.Key, Key = AtlasType.Key](Font& P, Frame& F) { return Atlas(P, F, GlyphKey, Key); });
}
} // namespace Feather::Render
