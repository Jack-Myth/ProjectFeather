// 实现 CPU 端位图图像（Image）的编解码（stb_image / jxldec / lodepng）、像素操作、
// 区域拷贝、双线性采样缩放及脚本绑定。
#include "Assets.hpp"
#include "jxldec/jxl.h"
#include <cstring>
#include <cstdlib>
#define LODEPNG_NO_COMPILE_DECODER
#define LODEPNG_NO_COMPILE_DISK
#define LODEPNG_NO_COMPILE_CPP
#include <lodepng/lodepng.cpp>
#define STB_IMAGE_STATIC
#define STBI_NO_STDIO
#define STB_IMAGE_IMPLEMENTATION
#include <stb/stb_image.h>

namespace Feather::Render
{
namespace
{
int ChannelCount(const Value& V, bool Keep)
{
    int C = UInt(V, Keep ? 0 : 1, 4);
    Check(C != 3, "expected one, two or four channels, or zero when decoding");
    return C;
}

Value Decode(Frame& F, const std::string& Data)
{
    return Wrap(F, DecodeImage(Data, ChannelCount(F.ArgumentOrDefault(1), true)));
}

// 使用 jxldec 解码 JPEG XL 图像，并在需要灰度输出时按 stb_image 相同的亮度公式转换。
Ptr<Image> DecodeJxl(const std::string& Data, int Desired)
{
    std::unique_ptr<jxl_ctx, decltype(&jxl_ctx_free)> Context(jxl_ctx_new(nullptr, nullptr, nullptr, nullptr),
                                                              jxl_ctx_free);
    Check(bool(Context), "unable to initialize JPEG XL decoder");
    std::unique_ptr<jxl_doc, decltype(&jxl_doc_close)> Doc(
        jxl_doc_open(Context.get(), reinterpret_cast<const uint8_t*>(Data.data()), Data.size()), jxl_doc_close);
    jxl_image_info Info{};
    Check(Doc && jxl_doc_info(Doc.get(), &Info) == 0, "invalid JPEG XL header");
    Check(Info.width > 0 && Info.height > 0, "invalid JPEG XL dimensions");
    const int Channels = Desired ? Desired : Info.num_color_channels + (Info.alpha_bits > 0);
    // jxldec 对 RGB 输入输出灰度时仅取 R 通道，此处改为先解为 RGBA 再按 stb_image 的亮度公式转换。
    const bool ToGray = Channels <= 2 && Info.num_color_channels == 3;
    const int Output = ToGray ? 4 : Channels;
    constexpr jxl_format Formats[] = {JXLDEC_FORMAT_NATIVE, JXLDEC_FORMAT_GRAY8, JXLDEC_FORMAT_GRAYA8,
                                      JXLDEC_FORMAT_RGB24, JXLDEC_FORMAT_RGBA32};
    auto Result = BlankImage(Info.width, Info.height, Output);
    auto* Pixels = reinterpret_cast<uint8_t*>(Result->Pixels.data());
    Check(jxl_frame_render_into(Doc.get(), 0, Formats[Output], Pixels, Info.width * Output) == 0,
          "unable to decode JPEG XL image");
    if (ToGray)
    {
        auto* Dst = Pixels;
        for (auto* Src = Pixels; Src < Pixels + Result->Pixels.size(); Src += 4)
        {
            *Dst++ = stbi__compute_y(Src[0], Src[1], Src[2]);
            if (Channels == 2)
                *Dst++ = Src[3];
        }
        Result->Channels = Channels;
        Result->Pixels.resize(Dst - Pixels);
    }
    return Result;
}
} // namespace

bool IsJxl(const std::string& Data)
{
    auto Signature = jxl_signature_check(reinterpret_cast<const uint8_t*>(Data.data()), Data.size());
    return Signature == JXLDEC_SIG_CODESTREAM || Signature == JXLDEC_SIG_CONTAINER;
}

Ptr<Image> DecodeImage(const std::string& Data, int Desired)
{
    int W, H, C;
    Check(Data.size() <= INT_MAX, "encoded image too large");
    if (IsJxl(Data))
        return DecodeJxl(Data, Desired);
    std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> Pixels(
        stbi_load_from_memory(reinterpret_cast<const stbi_uc*>(Data.data()), int(Data.size()), &W, &H, &C, Desired),
        stbi_image_free);
    Check(bool(Pixels), "unable to decode image");
    C = Desired ? Desired : C;
    return std::make_shared<Image>(
        Image{W, H, C, std::string(reinterpret_cast<const char*>(Pixels.get()), size_t(W) * H * C)});
}

namespace
{
using Color = std::array<unsigned char, 4>;

Color PixelColor(Frame& F, size_t Start)
{
    Color Bytes;
    for (unsigned I = 0; I < 4; ++I)
        Bytes[I] = static_cast<unsigned char>(UInt(F.ArgumentOrDefault(Start + I), 0, 255));
    return Bytes;
}

size_t PixelIndex(const Image& P, Frame& F)
{
    int X = UInt(F.Argument(0), 0, INT_MAX), Y = UInt(F.Argument(1), 0, INT_MAX);
    Check(X < P.Width && Y < P.Height, "pixel outside image");
    return P.PixelOffset(X, Y);
}

int Extent(const Value& V, int Remaining)
{
    return V.AsNumber() == -1 ? Remaining : int(UInt(V, 0, Remaining));
}

// 在两张或同一张图像之间拷贝矩形区域，支持重叠行逆序拷贝与不同通道数转换。
void CopyRect(Image& Dst, int DX, int DY, const Image& Src, int SX, int SY, int W, int H)
{
    if (!W || !H)
        return;
    const bool Reverse = &Dst == &Src && DY > SY;
    for (int I = 0; I < H; ++I)
    {
        int Y = Reverse ? H - 1 - I : I;
        char* D = Dst.Pixels.data() + Dst.PixelOffset(DX, DY + Y);
        const char* S = Src.Pixels.data() + Src.PixelOffset(SX, SY + Y);
        if (Dst.Channels == Src.Channels)
        {
            std::memmove(D, S, size_t(W) * Src.Channels);
        }
        else
        {
            for (int X = 0; X < W; ++X)
            {
                Color Pixel{0, 0, 0, 255};
                std::memcpy(Pixel.data(), S, Src.Channels);
                std::memcpy(D, Pixel.data(), Dst.Channels);
                D += Dst.Channels;
                S += Src.Channels;
            }
        }
    }
}

Color RgbaAt(const Image& P, int X, int Y)
{
    if (X < 0 || Y < 0 || X >= P.Width || Y >= P.Height)
        return {};
    Color Pixel{0, 0, 0, 255};
    std::memcpy(Pixel.data(), P.Pixels.data() + P.PixelOffset(X, Y), P.Channels);
    return Pixel;
}

// 在浮点坐标处执行预乘 Alpha 权重的双线性插值采样，避免透明边缘产生黑边渗透。
Color Sample(const Image& P, double X, double Y)
{
    if (!(X > -1 && Y > -1 && X < P.Width && Y < P.Height))
        return {};
    int Left = static_cast<int>(std::floor(X)), Top = static_cast<int>(std::floor(Y));
    double Fx = X - Left, Fy = Y - Top;
    if (Fx == 0 && Fy == 0)
        return RgbaAt(P, Left, Top);

    double Alpha = 0;
    std::array<double, 3> Rgb{};
    for (int J = 0; J < 2; ++J)
    {
        for (int I = 0; I < 2; ++I)
        {
            auto Pixel = RgbaAt(P, Left + I, Top + J);
            double Weight = (I ? Fx : 1 - Fx) * (J ? Fy : 1 - Fy) * Pixel[3];
            Alpha += Weight;
            for (int C = 0; C < 3; ++C)
                Rgb[C] += Weight * Pixel[C];
        }
    }
    Color Out{};
    Out[3] = static_cast<unsigned char>(std::lround(Alpha));
    if (Out[3])
    {
        for (int C = 0; C < 3; ++C)
            Out[C] = static_cast<unsigned char>(std::lround(Rgb[C] / Alpha));
    }
    return Out;
}

Ptr<Image> SampleRect(const Image& P, double X, double Y, double W, double H, int DW, int DH)
{
    Check(std::isfinite(X) && std::isfinite(Y) && std::isfinite(W) && std::isfinite(H) && W > 0 && H > 0,
          "expected finite source rectangle with positive dimensions");
    auto Out = BlankImage(DW, DH, 4);
    double StepX = W / DW, StepY = H / DH;
    for (int Row = 0; Row < DH; ++Row)
    {
        double SY = Y + (Row + 0.5) * StepY - 0.5;
        for (int Col = 0; Col < DW; ++Col)
        {
            auto Pixel = Sample(P, X + (Col + 0.5) * StepX - 0.5, SY);
            std::memcpy(Out->Pixels.data() + Out->PixelOffset(Col, Row), Pixel.data(), Pixel.size());
        }
    }
    return Out;
}

std::string EncodePng(const Image& P)
{
    Check(P.Width > 0 && P.Height > 0, "cannot encode an empty image");
    const Image* Source = &P;
    Ptr<Image> Expanded;
    if (P.Channels < 3)
    {
        Expanded = BlankImage(P.Width, P.Height, 4);
        CopyRect(*Expanded, 0, 0, P, 0, 0, P.Width, P.Height);
        Source = Expanded.get();
    }
    unsigned char* Data = nullptr;
    size_t Size = 0;
    unsigned Error = lodepng_encode_memory(&Data, &Size, reinterpret_cast<const unsigned char*>(Source->Pixels.data()),
                                           P.Width, P.Height, Source->Channels == 3 ? LCT_RGB : LCT_RGBA, 8);
    std::unique_ptr<unsigned char, decltype(&std::free)> Buffer(Data, std::free);
    Check(!Error, lodepng_error_text(Error));
    return std::string(reinterpret_cast<const char*>(Buffer.get()), Size);
}
} // namespace

// 向 NativeRegistry 导出 Image 类及其加载、PNG 编码保存、裁剪、Blit、缩放采样与逐像素读写方法。
void ExportImage(NativeRegistry& R)
{
    auto C = R.Class<Ptr<Image>>(Image::Name);
    C.StaticMethod("Load", {C.Key.Id, {{"path", T::String}, {"desiredChannels", T::Number, N(4)}}},
                   [](Frame& F) { return Decode(F, ReadAsset(AssetPath(F.Argument(0).AsString()))); });
    C.StaticMethod("Decode", {C.Key.Id, {{"bytes", T::Buffer}, {"desiredChannels", T::Number, N(4)}}},
                   [](Frame& F) { return Decode(F, Bytes(F.Argument(0))); });
    C.StaticMethod(
        "Create",
        {C.Key.Id,
         {{"width", T::Number}, {"height", T::Number}, {"channels", T::Number, N(4)}, {"pixels", T::Buffer, Value{}}}},
        [](Frame& F)
        {
            auto P = BlankImage(UInt(F.Argument(0), 1, INT_MAX), UInt(F.Argument(1), 1, INT_MAX),
                                ChannelCount(F.ArgumentOrDefault(2), false));
            auto& Data = F.ArgumentOrDefault(3);
            if (!Null(Data))
            {
                auto& B = Bytes(Data);
                Check(B.size() == P->Pixels.size(), "incorrect pixel byte length");
                P->Pixels = B;
            }
            return Wrap(F, P);
        });
    C.Property("Width", T::Number, [](auto& P) { return N(P->Width); });
    C.Property("Height", T::Number, [](auto& P) { return N(P->Height); });
    C.Property("Channels", T::Number, [](auto& P) { return N(P->Channels); });
    C.Property("Format", T::String, [](auto& P) { return Value::String(P->Format()); });
    Method(C, "Clone", {C.Key.Id, {}}, [](Image& P, Frame& F) { return Wrap(F, std::make_shared<Image>(P)); });
    Method(C, "EncodePng", {T::Buffer, {}},
           [](Image& P, Frame& F) { return ByteBufferLibrary(F.Machine()).Create(EncodePng(P)); });
    Method(C, "SavePng", {T::Void, {{"path", T::String}}},
           [](Image& P, Frame& F)
           {
               auto Path = AssetPath(F.Argument(0).AsString());
               auto Data = EncodePng(P);
               std::ofstream File(Path, std::ios::binary);
               Check(bool(File.write(Data.data(), Data.size())), "unable to write PNG");
               File.close();
               Check(bool(File), "unable to finish PNG write");
           });
    Method(C, "SampleRect",
           {C.Key.Id,
            {{"srcX", T::Number},
             {"srcY", T::Number},
             {"srcW", T::Number},
             {"srcH", T::Number},
             {"dstW", T::Number},
             {"dstH", T::Number}}},
           [](Image& P, Frame& F)
           {
               return Wrap(F, SampleRect(P, F.Argument(0).AsNumber(), F.Argument(1).AsNumber(),
                                         F.Argument(2).AsNumber(), F.Argument(3).AsNumber(),
                                         UInt(F.Argument(4), 1, INT_MAX), UInt(F.Argument(5), 1, INT_MAX)));
           });
    Method(C, "Crop", {C.Key.Id, {{"x", T::Number}, {"y", T::Number}, {"width", T::Number}, {"height", T::Number}}},
           [](Image& P, Frame& F)
           {
               int X = UInt(F.Argument(0), 0, P.Width), Y = UInt(F.Argument(1), 0, P.Height);
               int W = UInt(F.Argument(2), 1, P.Width - X), H = UInt(F.Argument(3), 1, P.Height - Y);
               auto Out = BlankImage(W, H, P.Channels);
               CopyRect(*Out, 0, 0, P, X, Y, W, H);
               return Wrap(F, Out);
           });
    Method(C, "Blit",
           {T::Void,
            {{"src", C.Key.Id},
             {"dstX", T::Number},
             {"dstY", T::Number},
             {"srcX", T::Number, N(0)},
             {"srcY", T::Number, N(0)},
             {"width", T::Number, N(-1)},
             {"height", T::Number, N(-1)}}},
           [](Image& P, Frame& F)
           {
               auto S = Get<Image>(F, F.Argument(0));
               int DX = UInt(F.Argument(1), 0, P.Width), DY = UInt(F.Argument(2), 0, P.Height);
               int SX = UInt(F.ArgumentOrDefault(3), 0, S->Width), SY = UInt(F.ArgumentOrDefault(4), 0, S->Height);
               int W = Extent(F.ArgumentOrDefault(5), S->Width - SX),
                   H = Extent(F.ArgumentOrDefault(6), S->Height - SY);
               Check(W <= P.Width - DX && H <= P.Height - DY, "blit outside destination");
               CopyRect(P, DX, DY, *S, SX, SY, W, H);
           });
    std::vector<NativeParameter> Channels{
        {"r", T::Number}, {"g", T::Number, N(0)}, {"b", T::Number, N(0)}, {"a", T::Number, N(255)}};
    Method(C, "Clear", {T::Void, Channels},
           [](Image& P, Frame& F)
           {
               auto Color = PixelColor(F, 0);
               if (P.Pixels.empty())
                   return;
               std::memcpy(P.Pixels.data(), Color.data(), P.Channels);
               for (size_t Filled = P.Channels; Filled < P.Pixels.size();)
               {
                   auto Count = std::min(Filled, P.Pixels.size() - Filled);
                   std::memcpy(P.Pixels.data() + Filled, P.Pixels.data(), Count);
                   Filled += Count;
               }
           });
    Method(C, "FlipY", {T::Void, {}},
           [](Image& P, Frame&)
           {
               for (int Y = 0; Y < P.Height / 2; ++Y)
               {
                   char* Top = P.Pixels.data() + P.PixelOffset(0, Y);
                   std::swap_ranges(Top, Top + size_t(P.Width) * P.Channels,
                                    P.Pixels.data() + P.PixelOffset(0, P.Height - 1 - Y));
               }
           });
    std::vector<NativeParameter> XY{{"x", T::Number}, {"y", T::Number}};
    Method(C, "GetPixel", {C.Type("Array<number>"), XY},
           [](Image& P, Frame& F)
           {
               auto Start = PixelIndex(P, F);
               auto A = F.Machine().CreateArray(F.Machine().PrimitiveDescriptor(ValueType::Number));
               for (int I = 0; I < P.Channels; ++I)
                   A->AppendArray(N(static_cast<unsigned char>(P.Pixels[Start + I])));
               return Value::FromScript(A);
           });
    XY.insert(XY.end(), Channels.begin(), Channels.end());
    Method(C, "SetPixel", {T::Void, XY},
           [](Image& P, Frame& F)
           {
               auto Start = PixelIndex(P, F);
               auto Color = PixelColor(F, 2);
               std::memcpy(P.Pixels.data() + Start, Color.data(), P.Channels);
           });
    Method(C, "GetPixels", {T::Buffer, {}},
           [](Image& P, Frame& F) { return ByteBufferLibrary(F.Machine()).Create(P.Pixels); });
}
} // namespace Feather::Render
