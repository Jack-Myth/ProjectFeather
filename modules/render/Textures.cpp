// 实现 GPU 纹理（2D/Cube、KTX2/Basis、Radiance HDR、CPU Mipmap 生成）
// 与渲染目标（离屏颜色/深度、立方体贴图面、附加窗口 swapchain、GPU 回读）的创建与脚本绑定。
#include "Codec.hpp"
#include <bit>
#include <bx/math.h>
#include <cstring>
#include <sstream>

namespace Feather::Render
{
namespace
{
using TF = bgfx::TextureFormat;

struct FormatInfo
{
    TF::Enum Type;
    unsigned Size;
    bool Depth{};
};

FormatInfo Format(const std::string& Name)
{
    return Choice<FormatInfo>(Name, {{"RGBA8", {TF::RGBA8, 4}},
                                     {"RGB8", {TF::RGB8, 3}},
                                     {"BGRA8", {TF::BGRA8, 4}},
                                     {"R8", {TF::R8, 1}},
                                     {"RG8", {TF::RG8, 2}},
                                     {"RGBA16F", {TF::RGBA16F, 8}},
                                     {"RGBA32F", {TF::RGBA32F, 16}},
                                     {"D24S8", {TF::D24S8, 4, true}},
                                     {"D32F", {TF::D32F, 4, true}}});
}

// 更新 2D 纹理子区域；若启用了 Mipmap，则同步更新 CPU 侧源缓冲并重新生成各级 Mip。
void Update(Texture& P, uint16_t X, uint16_t Y, uint16_t W, uint16_t H, const std::string& Pixels)
{
    Check(!P.Immutable, "cannot update immutable texture");
    Check(!P.Cube, "use a face render target to populate cube textures");
    Check(X + W <= P.Width && Y + H <= P.Height, "texture update out of bounds");
    const size_t Pitch = size_t(W) * P.PixelSize;
    Check(Pixels.size() == Pitch * H, "incorrect pixel byte length");
    auto& Storage = P.Handle();
    bgfx::TextureHandle Handle{Storage.Id};
    bgfx::updateTexture2D(Handle, 0, 0, X, Y, W, H, Copy(Pixels));
    if (Storage.MipSource.empty())
        return;
    for (unsigned Row = 0; Row < H; ++Row)
        std::memcpy(Storage.MipSource.data() + ((Y + Row) * size_t(P.Width) + X) * P.PixelSize,
                    Pixels.data() + Row * Pitch, Pitch);
    // 从 0 级做最近邻点采样生成 Mipmap，以兼容打包深度与半精度浮点等格式。
    uint16_t MW = P.Width, MH = P.Height;
    for (uint8_t Level = 1; MW > 1 || MH > 1; ++Level)
    {
        MW = uint16_t(std::max(1, MW / 2));
        MH = uint16_t(std::max(1, MH / 2));
        auto* Mem = bgfx::alloc(uint32_t(MW) * MH * P.PixelSize);
        for (unsigned J = 0; J < MH; ++J)
        {
            for (unsigned I = 0; I < MW; ++I)
            {
                size_t Src = size_t(J * P.Height / MH) * P.Width + I * P.Width / MW;
                std::memcpy(Mem->data + (size_t(J) * MW + I) * P.PixelSize,
                            Storage.MipSource.data() + Src * P.PixelSize, P.PixelSize);
            }
        }
        bgfx::updateTexture2D(Handle, 0, Level, 0, 0, MW, MH, Mem);
    }
}

Ptr<Texture> Make(Device& D, uint16_t W, uint16_t H, const std::string& Name, uint64_t Flags, bool Mips,
                  bool Cube = false)
{
    auto Info = Format(Name);
    auto Limit = bgfx::getCaps()->limits.maxTextureSize;
    Check(W <= Limit && H <= Limit && uint64_t(W) * H * Info.Size * (Cube ? 6 : 1) <= UINT32_MAX, "texture too large");
    Check(bgfx::isTextureValid(0, Cube, 1, Info.Type, Flags), "unsupported texture format or flags");
    auto P = std::make_shared<Texture>();
    P->Width = W;
    P->Height = H;
    P->Format = Name;
    P->PixelSize = Info.Size;
    P->Storage = std::make_shared<TextureStorage>();
    if (Mips)
        P->Storage->MipSource.resize(size_t(W) * H * Info.Size);
    if (Mips)
        P->MipCount = std::bit_width(std::max(W, H));
    P->Cube = Cube;
    P->Storage->Adopt(D, Cube ? bgfx::createTextureCube(W, false, 1, Info.Type, Flags)
                              : bgfx::createTexture2D(W, H, Mips, 1, Info.Type, Flags));
    return P;
}

uint64_t SamplerFlags(const Value& Config)
{
    uint64_t Flags =
        Choice<uint64_t>(Option(Config, "MinFilter", "linear"), {{"linear", 0}, {"point", BGFX_SAMPLER_MIN_POINT}});
    Flags |=
        Choice<uint64_t>(Option(Config, "MagFilter", "linear"), {{"linear", 0}, {"point", BGFX_SAMPLER_MAG_POINT}});
    Flags |= Choice<uint64_t>(Option(Config, "WrapU", "repeat"),
                              {{"repeat", 0}, {"clamp", BGFX_SAMPLER_U_CLAMP}, {"mirror", BGFX_SAMPLER_U_MIRROR}});
    Flags |= Choice<uint64_t>(Option(Config, "WrapV", "repeat"),
                              {{"repeat", 0}, {"clamp", BGFX_SAMPLER_V_CLAMP}, {"mirror", BGFX_SAMPLER_V_MIRROR}});
    return Flags;
}

// 通过外部 ktx.dll（libktx C API，不透明指针）解码 KTX2 纹理，必要时将 Basis Universal 转码为 BC7 或 RGBA8。
Value DecodeKtx2(Frame& F, const std::string& Data)
{
    auto D = DeviceArg(F);
    auto Flags = SamplerFlags(F.ArgumentOrDefault(2));
    Check(Data.size() >= 104 && Data.compare(0, 12, "\xabKTX 20\xbb\r\n\x1a\n") == 0, "invalid KTX2 header");
    auto Word = [&](size_t Offset)
    {
        uint32_t V;
        std::memcpy(&V, Data.data() + Offset, 4);
        return V;
    };
    auto VK = Word(12), W = Word(20), H = Word(24), Levels = std::max(1u, Word(40));
    auto Limit = bgfx::getCaps()->limits.maxTextureSize;
    Check(W && H && W <= Limit && H <= Limit && W <= UINT16_MAX && H <= UINT16_MAX && !Word(28) && !Word(32) &&
              Word(36) == 1,
          "expected a 2D KTX2 texture");
    Check(VK == 0 || VK == 37 || VK == 43, "expected Basis Universal or RGBA8 KTX2");
    Check(Levels == 1 || Levels == std::bit_width(std::max(W, H)), "incomplete KTX2 mip chain");
    Check(80 + 24 * Levels <= Data.size() && Data.size() <= UINT32_MAX, "invalid KTX2 level index");
    for (unsigned I = 0; I < Levels; ++I)
    {
        auto At = 80 + 24 * I;
        Check(!Word(At + 4) && !Word(At + 12) && Word(At + 8) && uint64_t(Word(At)) + Word(At + 8) <= Data.size(),
              "invalid KTX2 mip range");
    }

    static const Codec Lib("ktx.dll",
                           "KTX2 decoder unavailable: set FEATHER_RENDER_CODECS to an absolute folder with ktx.dll");
    auto Destroy = Lib.Function<void(void*)>("ktxTexture2_Destroy");
    auto Create = Lib.Function<int(const void*, size_t, uint32_t, void**)>("ktxTexture2_CreateFromMemory");
    void* Raw = nullptr;
    Check(Create(Data.data(), Data.size(), 1, &Raw) == 0 && Raw, "invalid KTX2 image");
    std::unique_ptr<void, decltype(Destroy)> TextureData(Raw, Destroy);
    bool Compressed = !VK && (bgfx::getCaps()->formats[TF::BC7] & BGFX_CAPS_FORMAT_TEXTURE_2D) &&
                      bgfx::isTextureValid(0, false, 1, TF::BC7, Flags);
    if (!VK)
    {
        // KTX_TTF_BC7_RGBA / KTX_TTF_RGBA32
        auto Transcode = Lib.Function<int(void*, int, uint32_t)>("ktxTexture2_TranscodeBasis");
        Check(Transcode(Raw, Compressed ? 6 : 13, 0) == 0, "Basis Universal transcode failed");
    }
    auto Format = Compressed ? TF::BC7 : TF::RGBA8;
    Check(bgfx::isTextureValid(0, false, 1, Format, Flags), "invalid KTX2 target format");
    auto Pixels = Lib.Function<const char*(void*)>("ktxTexture_GetData")(Raw);
    auto Size = Lib.Function<size_t(void*)>("ktxTexture_GetDataSize")(Raw);
    auto Offset = Lib.Function<int(void*, uint32_t, uint32_t, uint32_t, size_t*)>("ktxTexture2_GetImageOffset");
    Check(Pixels && Size <= UINT32_MAX, "invalid KTX2 data");
    std::string Packed;
    for (unsigned I = 0; I < Levels; ++I)
    {
        size_t X = std::max(1u, W >> I), Y = std::max(1u, H >> I), Start;
        size_t Bytes = Compressed ? ((X + 3) / 4) * ((Y + 3) / 4) * 16 : X * Y * 4;
        Check(!Offset(Raw, I, 0, 0, &Start) && Start <= Size && Bytes <= Size - Start &&
                  Packed.size() + Bytes <= UINT32_MAX,
              "invalid KTX2 mip dimensions");
        Packed.append(Pixels + Start, Bytes);
    }
    auto P = std::make_shared<Texture>();
    P->Width = uint16_t(W);
    P->Height = uint16_t(H);
    P->Format = Compressed ? "BC7" : "RGBA8";
    P->MipCount = Levels;
    P->Immutable = true;
    P->Storage = std::make_shared<TextureStorage>();
    P->Storage->Adopt(*D, bgfx::createTexture2D(P->Width, P->Height, Levels > 1, 1, Format, Flags, Copy(Packed)));
    return Wrap(F, P);
}

Value CreateTexture(Frame& F)
{
    auto D = DeviceArg(F);
    auto& Config = F.ArgumentOrDefault(5);
    auto Flags = SamplerFlags(Config);
    auto P = Make(*D, Dimension(F.Argument(1)), Dimension(F.Argument(2)), F.ArgumentOrDefault(3).AsString(), Flags,
                  Flag(Config, "Mipmaps"));
    if (!Null(F.ArgumentOrDefault(4)))
        Update(*P, 0, 0, P->Width, P->Height, Bytes(F.Argument(4)));
    return Wrap(F, P);
}

// Radiance RGBE 每像素共享一个指数；直接将扫描线解码为 RGBA16F，避免经过 8 位 Image API 截断高动态范围光照数据。
Value CreateHdr(Frame& F, const std::string& Data)
{
    auto D = DeviceArg(F);
    size_t Pos = 0;
    auto Line = [&]()
    {
        size_t End = Data.find('\n', Pos);
        Check(End != std::string::npos, "truncated HDR header");
        auto S = std::string_view(Data).substr(Pos, End - Pos);
        if (S.ends_with('\r'))
            S.remove_suffix(1);
        Pos = End + 1;
        return S;
    };
    auto Magic = Line();
    Check(Magic == "#?RADIANCE" || Magic == "#?RGBE", "expected Radiance HDR");
    bool Rgbe = false;
    for (auto S = Line(); !S.empty(); S = Line())
        if (S == "FORMAT=32-bit_rle_rgbe")
            Rgbe = true;
    Check(Rgbe, "expected RGBE format");
    std::istringstream Size{std::string(Line())};
    std::string Y, X, Extra;
    int Width, Height;
    Check((Size >> Y >> Height >> X >> Width) && Y == "-Y" && X == "+X" && !(Size >> Extra),
          "expected -Y height +X width in HDR");
    auto Limit = bgfx::getCaps()->limits.maxTextureSize;
    Check(Width > 0 && Height > 0 && uint32_t(Width) <= Limit && uint32_t(Height) <= Limit &&
              uint64_t(Width) * Height * 8 <= INT_MAX,
          "invalid HDR dimensions");

    using Pixel = std::array<uint8_t, 4>;
    std::vector<Pixel> Row(Width);
    std::string Pixels;
    auto Byte = [&]()
    {
        Check(Pos < Data.size(), "truncated HDR pixels");
        return uint8_t(Data[Pos++]);
    };
    for (int J = 0; J < Height; ++J)
    {
        Check(Data.size() - Pos >= 4, "missing HDR scanline");
        if (Width >= 8 && Width < 32768 && Data[Pos] == 2 && Data[Pos + 1] == 2 && uint8_t(Data[Pos + 2]) < 128)
        {
            Pos += 2;
            int Length = int(Byte()) << 8;
            Length += Byte();
            Check(Length == Width, "incorrect HDR scanline width");
            for (int C = 0; C < 4; ++C)
            {
                for (int I = 0; I < Width;)
                {
                    auto Code = Byte();
                    int Count = Code > 128 ? Code - 128 : Code;
                    Check(Count > 0 && Count <= Width - I, "invalid HDR run");
                    uint8_t Value = Code > 128 ? Byte() : 0;
                    for (int K = 0; K < Count; ++K)
                        Row[I++][C] = Code > 128 ? Value : Byte();
                }
            }
        }
        else
        {
            size_t Bytes = size_t(Width) * 4;
            Check(Data.size() - Pos >= Bytes, "truncated HDR scanline");
            std::memcpy(Row.data(), Data.data() + Pos, Bytes);
            Pos += Bytes;
        }
        for (const auto& P : Row)
        {
            float Scale = P[3] ? std::ldexp(1.f, int(P[3]) - 136) : 0.f;
            uint16_t Half[4];
            for (int C = 0; C < 3; ++C)
                Half[C] = bx::halfFromFloat(std::min(65504.f, P[C] * Scale));
            Half[3] = bx::halfFromFloat(1.f);
            Pixels.append(reinterpret_cast<const char*>(Half), sizeof Half);
        }
    }
    auto P = Make(*D, uint16_t(Width), uint16_t(Height), "RGBA16F", BGFX_SAMPLER_V_CLAMP, false);
    Update(*P, 0, 0, P->Width, P->Height, Pixels);
    return Wrap(F, P);
}

Value FinishTarget(Frame& F, Device& D, const Ptr<Target>& P)
{
    bgfx::Attachment Attachments[2];
    uint8_t Count = 0;
    for (auto& T : {P->Color, P->Depth})
    {
        if (T)
            Attachments[Count++].init({T->Handle().Id}, bgfx::Access::Write, T->Cube ? P->Face : 0, 1, 0,
                                      BGFX_ATTACHMENT_NONE);
    }
    Check(bgfx::isFrameBufferValid(Count, Attachments), "unsupported framebuffer attachments");
    P->Adopt(D, bgfx::createFrameBuffer(Count, Attachments, false));
    return Wrap(F, P);
}

uint64_t TargetFlags(bool Compare)
{
    return BGFX_TEXTURE_RT | BGFX_SAMPLER_UVW_CLAMP | (Compare ? BGFX_SAMPLER_COMPARE_LEQUAL : 0);
}

Value CreateDepth(Frame& F)
{
    auto D = DeviceArg(F);
    auto P = std::make_shared<Target>();
    P->Width = Dimension(F.Argument(1));
    P->Height = Dimension(F.Argument(2));
    P->Depth = Make(*D, P->Width, P->Height, "D24S8", TargetFlags(F.ArgumentOrDefault(3).AsBool()), false);
    return FinishTarget(F, *D, P);
}

Value CreateCube(Frame& F)
{
    auto D = DeviceArg(F);
    auto Size = Dimension(F.Argument(1));
    auto Name = F.ArgumentOrDefault(2).AsString();
    auto Compare = F.ArgumentOrDefault(3).AsBool();
    Check(!Compare || Format(Name).Depth, "comparison requires a depth format");
    return Wrap(F, Make(*D, Size, Size, Name, TargetFlags(Compare), false, true));
}

Value CreateCubeFace(Frame& F)
{
    auto D = DeviceArg(F);
    auto Cube = Get<Texture>(F, F.Argument(1));
    D->Own(Cube->Handle());
    Check(Cube->Cube, "expected a cube texture");
    auto P = std::make_shared<Target>();
    P->Face = uint16_t(UInt(F.Argument(2), 0, 5));
    P->Width = P->Height = Cube->Width;
    // 独立持有底层 TextureStorage，避免脚本销毁立方体纹理视图后悬空。
    if (Format(Cube->Format).Depth)
    {
        P->Depth = std::make_shared<Texture>(*Cube);
    }
    else
    {
        P->Color = std::make_shared<Texture>(*Cube);
        if (F.ArgumentOrDefault(3).AsBool())
            P->Depth = Make(*D, P->Width, P->Height, "D24S8", BGFX_TEXTURE_RT, false);
    }
    return FinishTarget(F, *D, P);
}

Value CreateTarget(Frame& F)
{
    auto D = DeviceArg(F);
    auto P = std::make_shared<Target>();
    P->Width = Dimension(F.Argument(1));
    P->Height = Dimension(F.Argument(2));
    auto Name = F.ArgumentOrDefault(3).AsString();
    Check(!Format(Name).Depth, "expected color attachment format");
    P->Color = Make(*D, P->Width, P->Height, Name, BGFX_TEXTURE_RT, false);
    if (F.ArgumentOrDefault(4).AsBool())
        P->Depth = Make(*D, P->Width, P->Height, "D24S8", BGFX_TEXTURE_RT, false);
    return FinishTarget(F, *D, P);
}

// 为附加窗口创建独立的 swapchain 渲染目标，支持多窗口渲染。
Value CreateWindowTarget(Frame& F)
{
    auto D = DeviceArg(F);
    Check(!D->FrameOpen, "create window render target between frames");
    auto Win = F.Argument(1);
    auto Query = ResolveWindowSurface(Win);
    auto S = QueryWindowSurface(Query, Win);
    Check(S.Window || bgfx::getRendererType() == bgfx::RendererType::Noop, "window has no native surface");
    uint32_t W = std::max(1, S.PixelWidth);
    uint32_t H = std::max(1, S.PixelHeight);
    Check(W <= UINT16_MAX && H <= UINT16_MAX, "surface too large");
    bgfx::SwapChain Desc{};
    Desc.ndt = reinterpret_cast<void*>(S.Display);
    Desc.nwh = reinterpret_cast<void*>(S.Window);
    Desc.width = W;
    Desc.height = H;
    auto P = std::make_shared<Target>();
    P->Width = static_cast<uint16_t>(W);
    P->Height = static_cast<uint16_t>(H);
    P->Window = Win;
    P->Query = Query;
    P->Adopt(*D, bgfx::createFrameBuffer(Desc));
    return Wrap(F, P);
}

template <class S> void Dimensions(Class<S>& C)
{
    C.Property("Width", T::Number, [](auto& P) { return Value::Number(P->Width); });
    C.Property("Height", T::Number, [](auto& P) { return Value::Number(P->Height); });
}
} // namespace

// 向 NativeRegistry 导出 Texture 与 RenderTarget 类及其加载、更新、Resize 与 GPU 回读方法。
void ExportTextures(NativeRegistry& R)
{
    auto C = R.Class<Ptr<Texture>>(Texture::Name);
    C.Property("IsCube", T::Bool, [](auto& P) { return Value::Bool(P->Cube); });
    C.StaticMethod("CreateCube",
                   {C.Key.Id,
                    {{"device", Key<Device>().Id},
                     {"size", T::Number},
                     {"format", T::String, Value::String("RGBA8")},
                     {"compare", T::Bool, Value::Bool(false)}}},
                   CreateCube);
    C.Property("MipCount", T::Number, [](auto& P) { return N(P->MipCount); });
    C.StaticMethod("DecodeKtx2",
                   {C.Key.Id, {{"device", Key<Device>().Id}, {"bytes", T::Buffer}, {"flags", T::Dynamic, Value{}}}},
                   [](Frame& F) { return DecodeKtx2(F, Bytes(F.Argument(1))); });
    C.StaticMethod("LoadKtx2",
                   {C.Key.Id, {{"device", Key<Device>().Id}, {"path", T::String}, {"flags", T::Dynamic, Value{}}}},
                   [](Frame& F) { return DecodeKtx2(F, ReadAsset(AssetPath(F.Argument(1).AsString()))); });
    C.StaticMethod("LoadHdr", {C.Key.Id, {{"device", Key<Device>().Id}, {"path", T::String}}},
                   [](Frame& F) { return CreateHdr(F, ReadAsset(AssetPath(F.Argument(1).AsString()))); });
    C.StaticMethod("DecodeHdr", {C.Key.Id, {{"device", Key<Device>().Id}, {"bytes", T::Buffer}}},
                   [](Frame& F) { return CreateHdr(F, Bytes(F.Argument(1))); });
    C.StaticMethod("Create",
                   {C.Key.Id,
                    {{"device", Key<Device>().Id},
                     {"width", T::Number},
                     {"height", T::Number},
                     {"format", T::String, Value::String("RGBA8")},
                     {"pixels", T::Buffer, Value{}},
                     {"flags", T::Dynamic, Value{}}}},
                   CreateTexture);
    C.StaticMethod(
        "CreateFromImage",
        {C.Key.Id, {{"device", Key<Device>().Id}, {"image", Key<Image>().Id}, {"flags", T::Dynamic, Value{}}}},
        [](Frame& F)
        {
            auto D = DeviceArg(F);
            auto I = Get<Image>(F, F.Argument(1));
            Check(I->Width > 0 && I->Height > 0 && I->Width <= UINT16_MAX && I->Height <= UINT16_MAX,
                  "invalid texture dimensions");
            auto& Config = F.ArgumentOrDefault(2);
            auto P = Make(*D, uint16_t(I->Width), uint16_t(I->Height), I->Format(), SamplerFlags(Config),
                          Flag(Config, "Mipmaps"));
            Update(*P, 0, 0, P->Width, P->Height, I->Pixels);
            return Wrap(F, P);
        });
    Method(C, "Dispose", {T::Void, {}}, [](Texture& P, Frame&) { P.Storage.reset(); });
    Method(C, "IsDisposed", {T::Bool, {}},
           [](Texture& P, Frame&) { return Value::Bool(!P.Storage || !P.Storage->Owner); });
    Dimensions(C);
    C.Property("Format", T::String, [](auto& P) { return Value::String(P->Format); });
    Method(C, "Update",
           {T::Void,
            {{"x", T::Number}, {"y", T::Number}, {"width", T::Number}, {"height", T::Number}, {"pixels", T::Buffer}}},
           [](Texture& P, Frame& F)
           {
               Update(P, uint16_t(UInt(F.Argument(0), 0, P.Width)), uint16_t(UInt(F.Argument(1), 0, P.Height)),
                      Dimension(F.Argument(2)), Dimension(F.Argument(3)), Bytes(F.Argument(4)));
           });
    auto RT = R.Class<Ptr<Target>>(Target::Name);
    RT.StaticMethod("Create",
                    {RT.Key.Id,
                     {{"device", Key<Device>().Id},
                      {"width", T::Number},
                      {"height", T::Number},
                      {"colorFormat", T::String, Value::String("RGBA8")},
                      {"hasDepth", T::Bool, Value::Bool(true)}}},
                    CreateTarget);
    RT.StaticMethod("CreateDepth",
                    {RT.Key.Id,
                     {{"device", Key<Device>().Id},
                      {"width", T::Number},
                      {"height", T::Number},
                      {"compare", T::Bool, Value::Bool(false)}}},
                    CreateDepth);
    RT.StaticMethod("CreateCubeFace",
                    {RT.Key.Id,
                     {{"device", Key<Device>().Id},
                      {"cube", C.Key.Id},
                      {"face", T::Number},
                      {"hasDepth", T::Bool, Value::Bool(true)}}},
                    CreateCubeFace);
    RT.StaticMethod("CreateForWindow", {RT.Key.Id, {{"device", Key<Device>().Id}, {"win", T::Dynamic}}},
                    CreateWindowTarget);
    Lifetime(RT);
    Dimensions(RT);
    Method(RT, "Resize", {T::Void, {{"width", T::Number}, {"height", T::Number}}},
           [](Target& P, Frame& F)
           {
               P.Require();
               Check(P.Query != nullptr, "only window render targets can be resized");
               auto& D = *P.Owner;
               Check(!D.FrameOpen, "resize between frames");
               auto S = QueryWindowSurface(P.Query, P.Window);
               Check(S.Window || bgfx::getRendererType() == bgfx::RendererType::Noop, "window has no native surface");
               auto W = Dimension(F.Argument(0)), H = Dimension(F.Argument(1));
               bgfx::SwapChain Desc{};
               Desc.ndt = reinterpret_cast<void*>(S.Display);
               Desc.nwh = reinterpret_cast<void*>(S.Window);
               Desc.width = W;
               Desc.height = H;
               P.Width = W;
               P.Height = H;
               if (bgfx::getRendererType() != bgfx::RendererType::Noop)
                   bgfx::updateSwapChain({P.Id}, Desc);
           });
    Method(RT, "ReadImage", {Key<Image>().Id, {}},
           [](Target& P, Frame& F)
           {
               P.Require();
               Check(!P.Owner->FrameOpen, "read images between frames");
               Check(P.Color && P.Color->Format == "RGBA8", "expected offscreen RGBA8 target");
               Check(bgfx::getRendererType() != bgfx::RendererType::Noop, "readback requires a GPU backend");
               auto Out = BlankImage(P.Width, P.Height, 4);
               auto Staging =
                   Make(*P.Owner, P.Width, P.Height, "RGBA8", BGFX_TEXTURE_BLIT_DST | BGFX_TEXTURE_READ_BACK, false);
               bgfx::TextureRegion Dst{.handle = {Staging->Handle().Id}};
               bgfx::TextureRegion Src{.handle = {P.Color->Handle().Id}, .z = P.Face, .depth = 1};
               bgfx::resetView(0);
               bgfx::blit(0, Dst, Src);
               // 保持 Staging 存储存活，持续 flush 帧直到 bgfx 完成异步回读。
               auto Ready = bgfx::read(Dst, Out->Pixels.data());
               while (int32_t(bgfx::frame(BGFX_FRAME_FLUSH) - Ready) < 0)
               {
               }
               if (bgfx::getCaps()->originBottomLeft)
               {
                   size_t Row = size_t(P.Width) * 4;
                   for (int Y = 0; Y < P.Height / 2; ++Y)
                   {
                       auto* A = Out->Pixels.data() + Row * Y;
                       std::swap_ranges(A, A + Row, Out->Pixels.data() + Row * (P.Height - 1 - Y));
                   }
               }
               return Wrap(F, Out);
           });
    Method(RT, "GetColorTexture", {C.Key.Id, {}},
           [](Target& P, Frame& F)
           {
               P.Require();
               return P.Color ? Wrap(F, std::make_shared<Texture>(*P.Color)) : Value{};
           });
    Method(RT, "GetDepthTexture", {C.Key.Id, {}},
           [](Target& P, Frame& F)
           {
               P.Require();
               return P.Depth ? Wrap(F, std::make_shared<Texture>(*P.Depth)) : Value{};
           });
}
} // namespace Feather::Render
