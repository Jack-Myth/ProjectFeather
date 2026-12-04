#include "Assets.hpp"
#include <cstring>

namespace Feather::Render {
namespace {
using TF = bgfx::TextureFormat;
struct FormatInfo {
    TF::Enum Type;
    unsigned Size;
    bool Depth{};
};
FormatInfo Format(const std::string& Name) {
    return Choice<FormatInfo>(Name, {{"RGBA8", {TF::RGBA8, 4}},
                                     {"RGB8", {TF::RGB8, 3}},
                                     {"BGRA8", {TF::BGRA8, 4}},
                                     {"R8", {TF::R8, 1}},
                                     {"RG8", {TF::RG8, 2}},
                                     {"RGBA16F", {TF::RGBA16F, 8}},
                                     {"D24S8", {TF::D24S8, 4, true}},
                                     {"D32F", {TF::D32F, 4, true}}});
}
void Update(Texture& P, uint16_t X, uint16_t Y, uint16_t W, uint16_t H, const std::string& Pixels) {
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
    // Point-sample from level zero. This works for packed depth and half-float texels too.
    uint16_t MW = P.Width, MH = P.Height;
    for (uint8_t Level = 1; MW > 1 || MH > 1; ++Level) {
        MW = uint16_t(std::max(1, MW / 2));
        MH = uint16_t(std::max(1, MH / 2));
        auto* Mem = bgfx::alloc(uint32_t(MW) * MH * P.PixelSize);
        for (unsigned J = 0; J < MH; ++J) {
            for (unsigned I = 0; I < MW; ++I) {
                size_t Src = size_t(J * P.Height / MH) * P.Width + I * P.Width / MW;
                std::memcpy(Mem->data + (size_t(J) * MW + I) * P.PixelSize,
                            Storage.MipSource.data() + Src * P.PixelSize, P.PixelSize);
            }
        }
        bgfx::updateTexture2D(Handle, 0, Level, 0, 0, MW, MH, Mem);
    }
}
Ptr<Texture> Make(Device& D, uint16_t W, uint16_t H, const std::string& Name, uint64_t Flags, bool Mips) {
    auto Info = Format(Name);
    auto Limit = bgfx::getCaps()->limits.maxTextureSize;
    Check(W <= Limit && H <= Limit && uint64_t(W) * H * Info.Size <= UINT32_MAX, "texture too large");
    Check(bgfx::isTextureValid(0, false, 1, Info.Type, Flags), "unsupported texture format or flags");
    auto P = std::make_shared<Texture>();
    P->Width = W;
    P->Height = H;
    P->Format = Name;
    P->PixelSize = Info.Size;
    P->Storage = std::make_shared<TextureStorage>();
    if (Mips)
        P->Storage->MipSource.resize(size_t(W) * H * Info.Size);
    P->Storage->Adopt(D, bgfx::createTexture2D(W, H, Mips, 1, Info.Type, Flags));
    return P;
}
uint64_t SamplerFlags(const Value& Config) {
    uint64_t Flags = Choice<uint64_t>(Option(Config, "MinFilter", "linear"),
                                      {{"linear", 0}, {"point", BGFX_SAMPLER_MIN_POINT}});
    Flags |= Choice<uint64_t>(Option(Config, "MagFilter", "linear"),
                              {{"linear", 0}, {"point", BGFX_SAMPLER_MAG_POINT}});
    Flags |=
        Choice<uint64_t>(Option(Config, "WrapU", "repeat"),
                         {{"repeat", 0}, {"clamp", BGFX_SAMPLER_U_CLAMP}, {"mirror", BGFX_SAMPLER_U_MIRROR}});
    Flags |=
        Choice<uint64_t>(Option(Config, "WrapV", "repeat"),
                         {{"repeat", 0}, {"clamp", BGFX_SAMPLER_V_CLAMP}, {"mirror", BGFX_SAMPLER_V_MIRROR}});
    return Flags;
}
Value CreateTexture(Frame& F) {
    auto D = DeviceArg(F);
    auto& Config = F.ArgumentOrDefault(5);
    auto Flags = SamplerFlags(Config);
    auto P = Make(*D, Dimension(F.Argument(1)), Dimension(F.Argument(2)), F.ArgumentOrDefault(3).AsString(),
                  Flags, Flag(Config, "Mipmaps"));
    if (!Null(F.ArgumentOrDefault(4)))
        Update(*P, 0, 0, P->Width, P->Height, Bytes(F.Argument(4)));
    return Wrap(F, P);
}
Value CreateTarget(Frame& F) {
    auto D = DeviceArg(F);
    auto P = std::make_shared<Target>();
    P->Width = Dimension(F.Argument(1));
    P->Height = Dimension(F.Argument(2));
    auto Name = F.ArgumentOrDefault(3).AsString();
    Check(!Format(Name).Depth, "expected color attachment format");
    P->Color = Make(*D, P->Width, P->Height, Name, BGFX_TEXTURE_RT, false);
    bgfx::Attachment Attachments[2];
    Attachments[0].init({P->Color->Handle().Id}, bgfx::Access::Write, 0, 1, 0, BGFX_ATTACHMENT_NONE);
    uint8_t Count = 1;
    if (F.ArgumentOrDefault(4).AsBool()) {
        P->Depth = Make(*D, P->Width, P->Height, "D24S8", BGFX_TEXTURE_RT, false);
        Attachments[Count++].init({P->Depth->Handle().Id}, bgfx::Access::Write, 0, 1, 0,
                                  BGFX_ATTACHMENT_NONE);
    }
    Check(bgfx::isFrameBufferValid(Count, Attachments), "unsupported framebuffer attachments");
    P->Adopt(*D, bgfx::createFrameBuffer(Count, Attachments, false));
    return Wrap(F, P);
}
template <class S> void Dimensions(Class<S>& C) {
    C.Property("Width", T::Number, [](auto& P) { return Value::Number(P->Width); });
    C.Property("Height", T::Number, [](auto& P) { return Value::Number(P->Height); });
}
} // namespace
void ExportTextures(NativeRegistry& R) {
    auto C = R.Class<Ptr<Texture>>(Texture::Name);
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
        {C.Key.Id,
         {{"device", Key<Device>().Id}, {"image", Key<Image>().Id}, {"flags", T::Dynamic, Value{}}}},
        [](Frame& F) {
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
            {{"x", T::Number},
             {"y", T::Number},
             {"width", T::Number},
             {"height", T::Number},
             {"pixels", T::Buffer}}},
           [](Texture& P, Frame& F) {
               Update(P, uint16_t(UInt(F.Argument(0), 0, P.Width)),
                      uint16_t(UInt(F.Argument(1), 0, P.Height)), Dimension(F.Argument(2)),
                      Dimension(F.Argument(3)), Bytes(F.Argument(4)));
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
    Lifetime(RT);
    Dimensions(RT);
    Method(RT, "GetColorTexture", {C.Key.Id, {}}, [](Target& P, Frame& F) {
        P.Require();
        return Wrap(F, std::make_shared<Texture>(*P.Color));
    });
    Method(RT, "GetDepthTexture", {C.Key.Id, {}}, [](Target& P, Frame& F) {
        P.Require();
        return P.Depth ? Wrap(F, std::make_shared<Texture>(*P.Depth)) : Value{};
    });
}
} // namespace Feather::Render
