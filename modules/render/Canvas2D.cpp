// 实现 2D Canvas 即时绘图接口（Canvas2D），提供嵌套裁剪栈（Scissor）、矩形/圆角矩形/圆形的填充与描边、
// 线段、纹理绘制以及文本绘制，底层复用 Text.cpp 的瞬态网格提交通道。
#include "Render.hpp"
#include <cstring>
#include <vector>

namespace Feather::Render
{
namespace
{
constexpr float Pi = 3.14159265358979323846f;

struct Vertex2D
{
    float X, Y, Z;
    uint32_t Color;
    float U, V;
};

float Finite(const Value& V, const char* Message = "expected finite number")
{
    double N = V.AsNumber();
    Check(std::isfinite(N), Message);
    return static_cast<float>(N);
}

uint32_t PackColor(const Value& V, bool AllowNull = false)
{
    uint32_t Rgba = (AllowNull && Null(V)) ? UINT32_MAX : ParseColor(V);
    uint8_t Channels[] = {uint8_t(Rgba >> 24), uint8_t(Rgba >> 16), uint8_t(Rgba >> 8), uint8_t(Rgba)};
    uint32_t Packed = 0;
    std::memcpy(&Packed, Channels, sizeof Packed);
    return Packed;
}

struct ClipRect
{
    int X0, Y0, X1, Y1;

    bool Empty() const
    {
        return X1 <= X0 || Y1 <= Y0;
    }
};

// 2D Canvas 资源对象：自身持有一张 1x1 白色纹理用于纯色图元绘制，并维护嵌套裁剪矩形栈与复用几何缓冲。
struct Canvas2D : Resource
{
    static constexpr auto Name = "Canvas2D";
    Ptr<Device> OwnerDevice;
    std::vector<ClipRect> Clips;
    std::vector<Vertex2D> Vertices;
    std::vector<uint16_t> Indices;

    void ResetGeometry()
    {
        Vertices.clear();
        Indices.clear();
    }

    Device& RequirePass() const
    {
        Require();
        OwnerDevice->Pass();
        if (OwnerDevice->ActiveTarget)
            OwnerDevice->Own(*OwnerDevice->ActiveTarget);
        return *OwnerDevice;
    }

    bool ClippedOut() const
    {
        return !Clips.empty() && Clips.back().Empty();
    }

    void ApplyClip()
    {
        auto& D = *OwnerDevice;
        if (Clips.empty())
        {
            D.Bound.Scissor.reset();
            return;
        }
        const auto& R = Clips.back();
        if (R.Empty())
        {
            D.Bound.Scissor = std::array<uint16_t, 4>{0, 0, 0, 0};
            return;
        }
        int X = std::clamp(R.X0, 0, int(UINT16_MAX));
        int Y = std::clamp(R.Y0, 0, int(UINT16_MAX));
        int W = std::clamp(R.X1 - X, 0, int(UINT16_MAX));
        int H = std::clamp(R.Y1 - Y, 0, int(UINT16_MAX));
        D.Bound.Scissor = std::array<uint16_t, 4>{uint16_t(X), uint16_t(Y), uint16_t(W), uint16_t(H)};
    }

    void SubmitSolid(const std::vector<Vertex2D>& Vertices, const std::vector<uint16_t>& Indices)
    {
        auto& D = RequirePass();
        if (ClippedOut() || Vertices.empty() || Indices.empty())
            return;
        SubmitQuadMesh(D, bgfx::TextureHandle{Id}, Vertices.data(), uint32_t(Vertices.size()), Indices.data(),
                       uint32_t(Indices.size()));
    }
};

void AppendQuad(std::vector<Vertex2D>& Verts, std::vector<uint16_t>& Idxs, float X0, float Y0, float X1, float Y1,
                uint32_t Color, float U0 = 0.f, float V0 = 0.f, float U1 = 1.f, float V1 = 1.f)
{
    auto Base = uint16_t(Verts.size());
    Verts.push_back({X0, Y0, 0.f, Color, U0, V0});
    Verts.push_back({X1, Y0, 0.f, Color, U1, V0});
    Verts.push_back({X1, Y1, 0.f, Color, U1, V1});
    Verts.push_back({X0, Y1, 0.f, Color, U0, V1});
    for (uint16_t Off : {0, 1, 2, 0, 2, 3})
        Idxs.push_back(uint16_t(Base + Off));
}

// 生成圆角矩形外轮廓的顺时针采样点序列（四个圆角各按 Segments 段离散）。
void BuildRoundedPerimeter(std::vector<std::pair<float, float>>& Pts, float X, float Y, float W, float H, float R,
                           int Segments)
{
    R = std::clamp(R, 0.f, std::min(W, H) * 0.5f);
    if (R <= 0.f)
    {
        Pts.push_back({X, Y});
        Pts.push_back({X + W, Y});
        Pts.push_back({X + W, Y + H});
        Pts.push_back({X, Y + H});
        return;
    }

    struct Corner
    {
        float Cx, Cy, Start;
    };

    const Corner Corners[4] = {
        {X + W - R, Y + R, -Pi * 0.5f},
        {X + W - R, Y + H - R, 0.f},
        {X + R, Y + H - R, Pi * 0.5f},
        {X + R, Y + R, Pi},
    };
    for (const auto& C : Corners)
    {
        for (int I = 0; I <= Segments; ++I)
        {
            float A = C.Start + (Pi * 0.5f) * (float(I) / float(Segments));
            Pts.push_back({C.Cx + std::cos(A) * R, C.Cy + std::sin(A) * R});
        }
    }
}

void FillRectImpl(Canvas2D& C, float X, float Y, float W, float H, uint32_t Color)
{
    C.RequirePass();
    if (W <= 0.f || H <= 0.f || C.ClippedOut())
        return;
    C.ResetGeometry();
    auto& Verts = C.Vertices;
    auto& Idxs = C.Indices;
    AppendQuad(Verts, Idxs, X, Y, X + W, Y + H, Color);
    C.SubmitSolid(Verts, Idxs);
}

void FillRoundedRectImpl(Canvas2D& C, float X, float Y, float W, float H, float Radius, uint32_t Color)
{
    C.RequirePass();
    if (W <= 0.f || H <= 0.f || C.ClippedOut())
        return;
    float R = std::clamp(Radius, 0.f, std::min(W, H) * 0.5f);
    if (R <= 0.f)
    {
        FillRectImpl(C, X, Y, W, H, Color);
        return;
    }
    int Segs = std::clamp(int(std::ceil(R * 0.5f)), 4, 16);
    std::vector<std::pair<float, float>> Ring;
    Ring.reserve(size_t(Segs + 1) * 4);
    BuildRoundedPerimeter(Ring, X, Y, W, H, R, Segs);
    C.ResetGeometry();
    auto& Verts = C.Vertices;
    auto& Idxs = C.Indices;
    Verts.reserve(Ring.size() + 1);
    Idxs.reserve(Ring.size() * 3);
    Verts.push_back({X + W * 0.5f, Y + H * 0.5f, 0.f, Color, 0.5f, 0.5f});
    for (auto [Px, Py] : Ring)
        Verts.push_back({Px, Py, 0.f, Color, 0.5f, 0.5f});
    auto N = uint16_t(Ring.size());
    for (uint16_t I = 0; I < N; ++I)
    {
        Idxs.push_back(0);
        Idxs.push_back(uint16_t(1 + I));
        Idxs.push_back(uint16_t(1 + ((I + 1) % N)));
    }
    C.SubmitSolid(Verts, Idxs);
}

// 将等点数的内外轮廓环缝合为闭合三角带并提交绘制，用于圆角矩形和圆形描边。
void SubmitRingStrip(Canvas2D& C, const std::vector<std::pair<float, float>>& Outer,
                     const std::vector<std::pair<float, float>>& Inner, uint32_t Color)
{
    auto N = uint16_t(Outer.size());
    C.ResetGeometry();
    auto& Verts = C.Vertices;
    auto& Idxs = C.Indices;
    Verts.reserve(size_t(N) * 2);
    Idxs.reserve(size_t(N) * 6);
    for (uint16_t I = 0; I < N; ++I)
    {
        Verts.push_back({Outer[I].first, Outer[I].second, 0.f, Color, 0.5f, 0.5f});
        Verts.push_back({Inner[I].first, Inner[I].second, 0.f, Color, 0.5f, 0.5f});
    }
    for (uint16_t I = 0; I < N; ++I)
    {
        uint16_t Next = uint16_t((I + 1) % N);
        uint16_t O0 = uint16_t(I * 2), I0 = uint16_t(I * 2 + 1);
        uint16_t O1 = uint16_t(Next * 2), I1 = uint16_t(Next * 2 + 1);
        Idxs.push_back(O0);
        Idxs.push_back(O1);
        Idxs.push_back(I1);
        Idxs.push_back(O0);
        Idxs.push_back(I1);
        Idxs.push_back(I0);
    }
    C.SubmitSolid(Verts, Idxs);
}

Value CreateCanvas(Frame& F)
{
    auto D = DeviceArg(F);
    auto C = std::make_shared<Canvas2D>();
    C->OwnerDevice = D;
    const uint32_t WhitePixel = 0xffffffffu;
    C->Adopt(*D, bgfx::createTexture2D(1, 1, false, 1, bgfx::TextureFormat::RGBA8,
                                       BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP,
                                       bgfx::copy(&WhitePixel, sizeof WhitePixel)));
    return Wrap(F, C);
}
} // namespace

// 向 NativeRegistry 导出 Canvas2D 类及其裁剪栈、2D 基础图元、纹理和文本绘制方法。
void ExportCanvas2D(NativeRegistry& R)
{
    auto C = R.Class<Ptr<Canvas2D>>(Canvas2D::Name);
    C.StaticMethod("Create", {C.Key.Id, {{"device", Key<Device>().Id}}}, CreateCanvas);
    Lifetime(C);

    Method(C, "PushClip", {T::Void, {{"x", T::Number}, {"y", T::Number}, {"width", T::Number}, {"height", T::Number}}},
           [](Canvas2D& Self, Frame& F)
           {
               Self.RequirePass();
               float X = Finite(F.Argument(0)), Y = Finite(F.Argument(1));
               float W = Finite(F.Argument(2)), H = Finite(F.Argument(3));
               int X0 = int(std::floor(X));
               int Y0 = int(std::floor(Y));
               int X1 = int(std::ceil(X + std::max(0.f, W)));
               int Y1 = int(std::ceil(Y + std::max(0.f, H)));
               ClipRect Next{X0, Y0, X1, Y1};
               if (!Self.Clips.empty())
               {
                   const auto& Prev = Self.Clips.back();
                   Next.X0 = std::max(Next.X0, Prev.X0);
                   Next.Y0 = std::max(Next.Y0, Prev.Y0);
                   Next.X1 = std::min(Next.X1, Prev.X1);
                   Next.Y1 = std::min(Next.Y1, Prev.Y1);
               }
               Self.Clips.push_back(Next);
               Self.ApplyClip();
           });

    Method(C, "PopClip", {T::Void, {}},
           [](Canvas2D& Self, Frame&)
           {
               Self.RequirePass();
               Check(!Self.Clips.empty(), "clip stack is empty");
               Self.Clips.pop_back();
               Self.ApplyClip();
           });

    Method(C, "ClearClip", {T::Void, {}},
           [](Canvas2D& Self, Frame&)
           {
               Self.RequirePass();
               Self.Clips.clear();
               Self.ApplyClip();
           });

    Method(C, "FillRect",
           {T::Void,
            {{"x", T::Number}, {"y", T::Number}, {"width", T::Number}, {"height", T::Number}, {"color", T::Dynamic}}},
           [](Canvas2D& Self, Frame& F)
           {
               FillRectImpl(Self, Finite(F.Argument(0)), Finite(F.Argument(1)), Finite(F.Argument(2)),
                            Finite(F.Argument(3)), PackColor(F.Argument(4)));
           });

    Method(C, "StrokeRect",
           {T::Void,
            {{"x", T::Number},
             {"y", T::Number},
             {"width", T::Number},
             {"height", T::Number},
             {"color", T::Dynamic},
             {"thickness", T::Number, Value::Number(1)}}},
           [](Canvas2D& Self, Frame& F)
           {
               Self.RequirePass();
               float X = Finite(F.Argument(0)), Y = Finite(F.Argument(1));
               float W = Finite(F.Argument(2)), H = Finite(F.Argument(3));
               uint32_t Color = PackColor(F.Argument(4));
               float Thick = Finite(F.ArgumentOrDefault(5));
               if (W <= 0.f || H <= 0.f || Thick <= 0.f || Self.ClippedOut())
                   return;
               if (Thick * 2.f >= std::min(W, H))
               {
                   FillRectImpl(Self, X, Y, W, H, Color);
                   return;
               }
               Self.ResetGeometry();
               auto& Verts = Self.Vertices;
               auto& Idxs = Self.Indices;
               Verts.reserve(16);
               Idxs.reserve(24);
               AppendQuad(Verts, Idxs, X, Y, X + W, Y + Thick, Color);
               AppendQuad(Verts, Idxs, X, Y + H - Thick, X + W, Y + H, Color);
               AppendQuad(Verts, Idxs, X, Y + Thick, X + Thick, Y + H - Thick, Color);
               AppendQuad(Verts, Idxs, X + W - Thick, Y + Thick, X + W, Y + H - Thick, Color);
               Self.SubmitSolid(Verts, Idxs);
           });

    Method(C, "FillRoundedRect",
           {T::Void,
            {{"x", T::Number},
             {"y", T::Number},
             {"width", T::Number},
             {"height", T::Number},
             {"radius", T::Number},
             {"color", T::Dynamic}}},
           [](Canvas2D& Self, Frame& F)
           {
               FillRoundedRectImpl(Self, Finite(F.Argument(0)), Finite(F.Argument(1)), Finite(F.Argument(2)),
                                   Finite(F.Argument(3)), Finite(F.Argument(4)), PackColor(F.Argument(5)));
           });

    Method(C, "StrokeRoundedRect",
           {T::Void,
            {{"x", T::Number},
             {"y", T::Number},
             {"width", T::Number},
             {"height", T::Number},
             {"radius", T::Number},
             {"color", T::Dynamic},
             {"thickness", T::Number, Value::Number(1)}}},
           [](Canvas2D& Self, Frame& F)
           {
               Self.RequirePass();
               float X = Finite(F.Argument(0)), Y = Finite(F.Argument(1));
               float W = Finite(F.Argument(2)), H = Finite(F.Argument(3));
               float Radius = Finite(F.Argument(4));
               uint32_t Color = PackColor(F.Argument(5));
               float Thick = Finite(F.ArgumentOrDefault(6));
               if (W <= 0.f || H <= 0.f || Thick <= 0.f || Self.ClippedOut())
                   return;
               float R = std::clamp(Radius, 0.f, std::min(W, H) * 0.5f);
               if (Thick * 2.f >= std::min(W, H))
               {
                   FillRoundedRectImpl(Self, X, Y, W, H, R, Color);
                   return;
               }
               if (R <= 0.f)
               {
                   Self.ResetGeometry();
                   auto& Verts = Self.Vertices;
                   auto& Idxs = Self.Indices;
                   AppendQuad(Verts, Idxs, X, Y, X + W, Y + Thick, Color);
                   AppendQuad(Verts, Idxs, X, Y + H - Thick, X + W, Y + H, Color);
                   AppendQuad(Verts, Idxs, X, Y + Thick, X + Thick, Y + H - Thick, Color);
                   AppendQuad(Verts, Idxs, X + W - Thick, Y + Thick, X + W, Y + H - Thick, Color);
                   Self.SubmitSolid(Verts, Idxs);
                   return;
               }
               int Segs = std::clamp(int(std::ceil(R * 0.5f)), 4, 16);
               std::vector<std::pair<float, float>> Outer, Inner;
               Outer.reserve(size_t(Segs + 1) * 4);
               Inner.reserve(size_t(Segs + 1) * 4);
               BuildRoundedPerimeter(Outer, X, Y, W, H, R, Segs);
               float InnerR = std::max(0.f, R - Thick);
               if (InnerR > 0.f)
               {
                   BuildRoundedPerimeter(Inner, X + Thick, Y + Thick, W - Thick * 2.f, H - Thick * 2.f, InnerR, Segs);
               }
               else
               {
                   const std::pair<float, float> Corners[4] = {
                       {X + W - Thick, Y + Thick},
                       {X + W - Thick, Y + H - Thick},
                       {X + Thick, Y + H - Thick},
                       {X + Thick, Y + Thick},
                   };
                   for (int K = 0; K < 4; ++K)
                       for (int I = 0; I <= Segs; ++I)
                           Inner.push_back(Corners[K]);
               }
               SubmitRingStrip(Self, Outer, Inner, Color);
           });

    Method(C, "FillCircle",
           {T::Void, {{"cx", T::Number}, {"cy", T::Number}, {"radius", T::Number}, {"color", T::Dynamic}}},
           [](Canvas2D& Self, Frame& F)
           {
               Self.RequirePass();
               float Cx = Finite(F.Argument(0)), Cy = Finite(F.Argument(1)), R = Finite(F.Argument(2));
               uint32_t Color = PackColor(F.Argument(3));
               if (R <= 0.f || Self.ClippedOut())
                   return;
               int Segs = std::clamp(int(std::ceil(R * 0.75f)), 16, 64);
               Self.ResetGeometry();
               auto& Verts = Self.Vertices;
               auto& Idxs = Self.Indices;
               Verts.reserve(size_t(Segs) + 1);
               Idxs.reserve(size_t(Segs) * 3);
               Verts.push_back({Cx, Cy, 0.f, Color, 0.5f, 0.5f});
               for (int I = 0; I < Segs; ++I)
               {
                   float A = (2.f * Pi * float(I)) / float(Segs);
                   Verts.push_back({Cx + std::cos(A) * R, Cy + std::sin(A) * R, 0.f, Color, 0.5f, 0.5f});
               }
               for (uint16_t I = 0; I < uint16_t(Segs); ++I)
               {
                   Idxs.push_back(0);
                   Idxs.push_back(uint16_t(1 + I));
                   Idxs.push_back(uint16_t(1 + ((I + 1) % uint16_t(Segs))));
               }
               Self.SubmitSolid(Verts, Idxs);
           });

    Method(C, "StrokeCircle",
           {T::Void,
            {{"cx", T::Number},
             {"cy", T::Number},
             {"radius", T::Number},
             {"color", T::Dynamic},
             {"thickness", T::Number, Value::Number(1)}}},
           [](Canvas2D& Self, Frame& F)
           {
               Self.RequirePass();
               float Cx = Finite(F.Argument(0)), Cy = Finite(F.Argument(1)), R = Finite(F.Argument(2));
               uint32_t Color = PackColor(F.Argument(3));
               float Thick = Finite(F.ArgumentOrDefault(4));
               if (R <= 0.f || Thick <= 0.f || Self.ClippedOut())
                   return;
               int Segs = std::clamp(int(std::ceil(R * 0.75f)), 16, 64);
               float InnerR = std::max(0.f, R - Thick);
               std::vector<std::pair<float, float>> Outer, Inner;
               Outer.reserve(size_t(Segs));
               Inner.reserve(size_t(Segs));
               for (int I = 0; I < Segs; ++I)
               {
                   float A = (2.f * Pi * float(I)) / float(Segs);
                   float Ca = std::cos(A), Sa = std::sin(A);
                   Outer.push_back({Cx + Ca * R, Cy + Sa * R});
                   Inner.push_back({Cx + Ca * InnerR, Cy + Sa * InnerR});
               }
               SubmitRingStrip(Self, Outer, Inner, Color);
           });

    Method(C, "DrawLine",
           {T::Void,
            {{"x1", T::Number},
             {"y1", T::Number},
             {"x2", T::Number},
             {"y2", T::Number},
             {"color", T::Dynamic},
             {"thickness", T::Number, Value::Number(1)}}},
           [](Canvas2D& Self, Frame& F)
           {
               Self.RequirePass();
               float X1 = Finite(F.Argument(0)), Y1 = Finite(F.Argument(1));
               float X2 = Finite(F.Argument(2)), Y2 = Finite(F.Argument(3));
               uint32_t Color = PackColor(F.Argument(4));
               float Thick = Finite(F.ArgumentOrDefault(5));
               if (Thick <= 0.f || Self.ClippedOut())
                   return;
               float Dx = X2 - X1, Dy = Y2 - Y1;
               float Len = std::hypot(Dx, Dy);
               if (Len <= 1e-6f)
                   return;
               float Half = Thick * 0.5f;
               float Nx = (-Dy / Len) * Half;
               float Ny = (Dx / Len) * Half;
               std::vector<Vertex2D> Verts = {
                   {X1 + Nx, Y1 + Ny, 0.f, Color, 0.5f, 0.5f},
                   {X2 + Nx, Y2 + Ny, 0.f, Color, 0.5f, 0.5f},
                   {X2 - Nx, Y2 - Ny, 0.f, Color, 0.5f, 0.5f},
                   {X1 - Nx, Y1 - Ny, 0.f, Color, 0.5f, 0.5f},
               };
               std::vector<uint16_t> Idxs = {0, 1, 2, 0, 2, 3};
               Self.SubmitSolid(Verts, Idxs);
           });

    Method(C, "DrawTexture",
           {T::Void,
            {{"texture", Key<Texture>().Id},
             {"x", T::Number},
             {"y", T::Number},
             {"width", T::Number},
             {"height", T::Number},
             {"color", T::Dynamic, Value{}},
             {"srcX", T::Number, Value::Number(0)},
             {"srcY", T::Number, Value::Number(0)},
             {"srcWidth", T::Number, Value::Number(-1)},
             {"srcHeight", T::Number, Value::Number(-1)}}},
           [](Canvas2D& Self, Frame& F)
           {
               auto& D = Self.RequirePass();
               auto Tex = Get<Texture>(F, F.Argument(0));
               D.Own(Tex->Handle());
               Check(!D.ActiveTarget || ((!D.ActiveTarget->Color || Tex->Storage != D.ActiveTarget->Color->Storage) &&
                                         (!D.ActiveTarget->Depth || Tex->Storage != D.ActiveTarget->Depth->Storage)),
                     "cannot sample an active framebuffer attachment");
               float X = Finite(F.Argument(1)), Y = Finite(F.Argument(2));
               float W = Finite(F.Argument(3)), H = Finite(F.Argument(4));
               uint32_t Color = PackColor(F.ArgumentOrDefault(5), true);
               float Sx = Finite(F.ArgumentOrDefault(6)), Sy = Finite(F.ArgumentOrDefault(7));
               float Sw = Finite(F.ArgumentOrDefault(8)), Sh = Finite(F.ArgumentOrDefault(9));
               if (W <= 0.f || H <= 0.f || Self.ClippedOut())
                   return;
               float Tw = float(Tex->Width), Th = float(Tex->Height);
               if (Sw < 0.f)
                   Sw = Tw - Sx;
               if (Sh < 0.f)
                   Sh = Th - Sy;
               Check(Sx >= 0.f && Sy >= 0.f && Sw >= 0.f && Sh >= 0.f && Sx + Sw <= Tw && Sy + Sh <= Th,
                     "source texture rectangle out of bounds");
               if (Sw == 0.f || Sh == 0.f)
                   return;
               Self.ResetGeometry();
               auto& Verts = Self.Vertices;
               auto& Idxs = Self.Indices;
               AppendQuad(Verts, Idxs, X, Y, X + W, Y + H, Color, Sx / Tw, Sy / Th, (Sx + Sw) / Tw, (Sy + Sh) / Th);
               SubmitQuadMesh(D, bgfx::TextureHandle{Tex->Handle().Id}, Verts.data(), uint32_t(Verts.size()),
                              Idxs.data(), uint32_t(Idxs.size()));
           });

    Method(C, "DrawText",
           {T::Void,
            {{"font", NativeTypeId{Guid, "Font"}},
             {"text", T::String},
             {"x", T::Number},
             {"y", T::Number},
             {"size", T::Number},
             {"color", T::Dynamic, Value{}}}},
           [](Canvas2D& Self, Frame& F)
           {
               auto& D = Self.RequirePass();
               if (Self.ClippedOut())
                   return;
               DrawTextWithArgs(D, F);
           });
}
} // namespace Feather::Render
