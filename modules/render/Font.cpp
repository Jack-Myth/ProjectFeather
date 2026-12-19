// 基于 stb_truetype 实现 TTF/OTF/TTC 字体解析与校验、字距调整（Kerning）、文本排版测量、
// 单个字形栅格化与字形图集（GlyphAtlas）烘焙的脚本绑定。
#include "Assets.hpp"
#include <Feather/Utf8.hpp>
#include <unordered_set>
#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include <stb/stb_truetype.h>

namespace Feather::Render
{
// 字体对象，持有原始字体二进制数据与 stb_truetype 解析上下文。
struct Font
{
    static constexpr auto Name = "Font";
    std::string Data;
    stbtt_fontinfo Info{};
};

Ptr<Font> FontArg(Frame& F)
{
    return Get<Font>(F, F.Argument(0));
}

float Kern(Font& P, int LeftGlyph, int RightGlyph, float Scale)
{
    return stbtt_GetGlyphKernAdvance(&P.Info, LeftGlyph, RightGlyph) * Scale;
}

// 校验 TTC/TTF/OTF 文件头与核心表（head/hhea/maxp/cmap）边界后初始化 stb_truetype 字体。
static Value Decode(Frame& F, std::string Data)
{
    Check(Data.size() >= 12 && Data.size() <= INT_MAX, "invalid font header");
    auto P = std::make_shared<Font>();
    P->Data = std::move(Data);
    auto B = reinterpret_cast<const unsigned char*>(P->Data.data());
    auto U32 = [](const unsigned char* S)
    {
        return uint32_t(S[0]) << 24 | uint32_t(S[1]) << 16 | uint32_t(S[2]) << 8 | S[3];
    };
    int Index = UInt(F.ArgumentOrDefault(1), 0, INT_MAX);
    if (U32(B) == 0x74746366)
    {
        uint32_t Faces = U32(B + 8);
        Check(Faces <= (P->Data.size() - 12) / 4 && uint32_t(Index) < Faces, "invalid TTC face directory");
    }
    int Offset = stbtt_GetFontOffsetForIndex(B, Index);
    Check(Offset >= 0 && size_t(Offset) <= P->Data.size() - 12, "invalid font face index or offset");
    auto Face = B + Offset;
    Check(U32(Face) == 0x00010000 || U32(Face) == 0x4f54544f || U32(Face) == 0x74727565, "expected TTF or OTF");
    int Tables = Face[4] * 256 + Face[5];
    Check(size_t(Offset) + 12u + 16u * Tables <= P->Data.size(), "truncated font directory");
    for (int I = 0; I < Tables; ++I)
    {
        auto Entry = Face + 12 + I * 16;
        auto Start = U32(Entry + 8), Length = U32(Entry + 12);
        Check(uint64_t(Start) + Length <= P->Data.size(), "truncated font table");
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
    if (W && H)
        stbtt_MakeGlyphBitmap(&P.Info,
                              reinterpret_cast<unsigned char*>(Out.Pixels.data()) + size_t(Top) * Out.Width + Left, W,
                              H, Out.Width, Scale, Scale, Id);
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
    C.StaticMethod("Load", {C.Key.Id, {{"path", T::String}, {"faceIndex", T::Number, N(0)}}},
                   [](Frame& F) { return Decode(F, ReadAsset(AssetPath(F.Argument(0).AsString()))); });
    C.StaticMethod("Decode", {C.Key.Id, {{"bytes", T::Buffer}, {"faceIndex", T::Number, N(0)}}},
                   [](Frame& F) { return Decode(F, Bytes(F.Argument(0))); });
    Method(C, "GetKerning", {T::Number, {{"codepoint1", T::Number}, {"codepoint2", T::Number}, {"size", T::Number}}},
           [](Font& P, Frame& F)
           {
               Metrics M(P, F.Argument(2));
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
