#pragma once
#include "Render.hpp"
#include "../SystemStrings.hpp"
#include <fstream>

namespace Feather::Render {
inline std::filesystem::path AssetPath(const std::string& Name) {
    return FileModulePath::FromUtf8(SystemStrings::Checked(Name));
}
inline std::string ReadAsset(const std::filesystem::path& Path) {
    std::ifstream File(Path, std::ios::binary | std::ios::ate);
    const auto Size = File.tellg();
    Check(Size >= 0 && Size <= INT_MAX, "unable to read asset or asset too large");
    std::string Data(static_cast<size_t>(Size), '\0');
    File.seekg(0);
    Check(bool(File.read(Data.data(), Size)), "incomplete asset read");
    return Data;
}
inline Value Record(Frame& F, std::initializer_list<std::pair<const char*, Value>> Fields) {
    auto Obj = F.Machine().CreateScriptObject();
    for (auto& [Name, V] : Fields)
        Obj->SetRaw(Value::String(Name), V);
    return Value::FromScript(Obj);
}
template <class TNumber> inline Value N(TNumber Number) {
    return Value::Number(static_cast<double>(Number));
}
struct Image {
    static constexpr auto Name = "Image";
    int Width, Height, Channels;
    std::string Pixels;
    size_t PixelOffset(int X, int Y) const {
        return (size_t(Y) * Width + X) * Channels;
    }
    const char* Format() const {
        constexpr const char* Names[] = {"", "R8", "RG8", "RGB8", "RGBA8"};
        return Names[Channels];
    }
};
bool IsJxl(const std::string& Data);
Ptr<Image> DecodeImage(const std::string& Data, int Desired);
inline Ptr<Image> BlankImage(int W, int H, int Channels) {
    Check(uint64_t(W) * H * Channels <= INT_MAX, "image too large");
    return std::make_shared<Image>(Image{W, H, Channels, std::string(size_t(W) * H * Channels, '\0')});
}
inline void WriteWhiteCoverage(uint8_t* Rgba, const std::string& Coverage) {
    for (unsigned char Alpha : Coverage) {
        *Rgba++ = 255;
        *Rgba++ = 255;
        *Rgba++ = 255;
        *Rgba++ = Alpha;
    }
}
struct Font;
Ptr<Font> FontArg(Frame&);
std::vector<int> Codepoints(const std::string&);
float Kern(Font&, int LeftGlyph, int RightGlyph, float Scale);
struct Metrics {
    float Scale, Ascent, Descent, Gap, Line;
    Metrics(Font& P, const Value& Size);
};
struct Glyph {
    int Id, X, Y, W, H;
    double Advance;
    Glyph(Font& P, int C, float Scale);
    void Paint(Font& P, float Scale, Image& Out, int Left, int Top) const;
};
} // namespace Feather::Render
