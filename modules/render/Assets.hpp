// 渲染模块共享的资产辅助头文件，提供资产文件读取、CPU 端 Image 结构体及字体度量/字形栅格化声明。
#pragma once
#include "Render.hpp"
#include "../SystemStrings.hpp"
#include <fstream>

namespace Feather::Render
{
inline std::filesystem::path AssetPath(const std::string& Name)
{
    return FileModulePath::FromUtf8(SystemStrings::Checked(Name));
}

inline std::string ReadAsset(const std::filesystem::path& Path)
{
    std::ifstream File(Path, std::ios::binary | std::ios::ate);
    const auto Size = File.tellg();
    Check(Size >= 0 && Size <= INT_MAX, "unable to read asset or asset too large");
    std::string Data(static_cast<size_t>(Size), '\0');
    File.seekg(0);
    Check(bool(File.read(Data.data(), Size)), "incomplete asset read");
    return Data;
}

inline Value Record(Frame& F, std::initializer_list<std::pair<const char*, Value>> Fields)
{
    auto Obj = F.Machine().CreateScriptObject();
    for (auto& [Name, V] : Fields)
        Obj->SetRaw(Value::String(Name), V);
    return Value::FromScript(Obj);
}

template <class TNumber> inline Value N(TNumber Number)
{
    return Value::Number(static_cast<double>(Number));
}

// CPU 端位图图像容器（交错排列的 8 位通道像素数据）。
struct Image
{
    static constexpr auto Name = "Image";
    int Width, Height, Channels;
    std::string Pixels;
    Vm* TrackedVm = nullptr;
    std::size_t TrackedBytes = 0;

    Image(int W, int H, int C, std::string Data) : Width(W), Height(H), Channels(C), Pixels(std::move(Data)) {}
    Image(const Image& Other) : Width(Other.Width), Height(Other.Height), Channels(Other.Channels), Pixels(Other.Pixels)
    {
    }
    Image(Image&& Other) noexcept
        : Width(Other.Width), Height(Other.Height), Channels(Other.Channels), Pixels(std::move(Other.Pixels)),
          TrackedVm(std::exchange(Other.TrackedVm, nullptr)), TrackedBytes(std::exchange(Other.TrackedBytes, 0))
    {
    }
    ~Image()
    {
        if (TrackedVm && TrackedBytes)
            TrackedVm->AdjustExternalMemory(-static_cast<std::int64_t>(TrackedBytes));
    }

    void TrackExternalMemory(Vm& Machine) noexcept
    {
        if (TrackedVm || Pixels.empty())
            return;
        TrackedVm = &Machine;
        TrackedBytes = Pixels.size();
        Machine.AdjustExternalMemory(static_cast<std::int64_t>(TrackedBytes));
    }

    size_t PixelOffset(int X, int Y) const
    {
        return (size_t(Y) * Width + X) * Channels;
    }

    const char* Format() const
    {
        constexpr const char* Names[] = {"", "R8", "RG8", "RGB8", "RGBA8"};
        return Names[Channels];
    }
};

bool IsJxl(const std::string& Data);
Ptr<Image> DecodeImage(const std::string& Data, int Desired);

inline Ptr<Image> BlankImage(int W, int H, int Channels)
{
    Check(uint64_t(W) * H * Channels <= INT_MAX, "image too large");
    return std::make_shared<Image>(Image{W, H, Channels, std::string(size_t(W) * H * Channels, '\0')});
}

// 将单通道字形覆盖率（alpha）写入白色预乘/直通 RGBA 像素缓冲区。
inline void WriteWhiteCoverage(uint8_t* Rgba, const std::string& Coverage)
{
    for (unsigned char Alpha : Coverage)
    {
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

// 按指定字号计算出的字体垂直度量信息（缩放比、上伸/下沉部、行间距与总行高）。
struct Metrics
{
    float Scale, Ascent, Descent, Gap, Line;
    Metrics(Font& P, const Value& Size);
};

// 单个字符在指定缩放下的字形边界框、水平步进与位图绘制接口。
struct Glyph
{
    int Id, X, Y, W, H;
    double Advance;
    Glyph(Font& P, int C, float Scale);
    void Paint(Font& P, float Scale, Image& Out, int Left, int Top) const;
};
} // namespace Feather::Render
