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

uint32_t WithZeroAlpha(uint32_t Packed)
{
    uint8_t Channels[4];
    std::memcpy(Channels, &Packed, sizeof Channels);
    Channels[3] = 0;
    uint32_t Out = 0;
    std::memcpy(&Out, Channels, sizeof Out);
    return Out;
}

std::vector<std::pair<float, float>> ParsePointList(const Value& Input, size_t MinPoints)
{
    Check(Input.IsScriptObject() && Input.AsScriptObject()->IsArray(), "points must be an array of numbers");
    auto Elements = Input.AsScriptObject()->ExportArrayElements();
    Check(Elements.size() % 2 == 0, "points array length must be even");
    size_t Count = Elements.size() / 2;
    Check(Count >= MinPoints, "not enough points");
    std::vector<std::pair<float, float>> Pts;
    Pts.reserve(Count);
    for (size_t I = 0; I < Count; ++I)
        Pts.push_back({Finite(Elements[I * 2]), Finite(Elements[I * 2 + 1])});
    return Pts;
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

// 批量提交抗锯齿折线（核心实色带 + 两侧 1px 透明羽化带），用于折线和三次贝塞尔曲线绘制。
void SubmitPolylineAA(Canvas2D& C, const std::vector<std::pair<float, float>>& RawPts, uint32_t Color, float Thick,
                      bool Closed)
{
    C.RequirePass();
    if (Thick <= 0.f || RawPts.size() < 2 || C.ClippedOut())
        return;

    // 过滤连续重合点，避免零长度段产生 NaN 法线。
    std::vector<std::pair<float, float>> Pts;
    Pts.reserve(RawPts.size());
    for (const auto& P : RawPts)
    {
        if (Pts.empty() || std::hypot(P.first - Pts.back().first, P.second - Pts.back().second) > 1e-4f)
            Pts.push_back(P);
    }
    if (Closed && Pts.size() > 2 &&
        std::hypot(Pts.front().first - Pts.back().first, Pts.front().second - Pts.back().second) <= 1e-4f)
        Pts.pop_back();
    if (Pts.size() < 2)
        return;

    const size_t N = Pts.size();
    const size_t SegCount = Closed ? N : (N - 1);
    std::vector<std::pair<float, float>> Normals(SegCount);
    for (size_t I = 0; I < SegCount; ++I)
    {
        auto [X0, Y0] = Pts[I];
        auto [X1, Y1] = Pts[(I + 1) % N];
        float Dx = X1 - X0, Dy = Y1 - Y0;
        float Len = std::hypot(Dx, Dy);
        Normals[I] = (Len > 1e-6f) ? std::pair<float, float>{-Dy / Len, Dx / Len} : std::pair<float, float>{0.f, 1.f};
    }

    const float Feather = 1.0f;
    const float CoreHalf = std::max(0.0f, Thick * 0.5f - Feather * 0.5f);
    const float OuterHalf = CoreHalf + Feather;
    const uint32_t Transparent = WithZeroAlpha(Color);

    C.ResetGeometry();
    auto& Verts = C.Vertices;
    auto& Idxs = C.Indices;
    Verts.reserve(N * 4);
    Idxs.reserve(SegCount * 18);

    for (size_t I = 0; I < N; ++I)
    {
        float Nx = 0.f, Ny = 0.f;
        float Scale = 1.f;
        if (!Closed && I == 0)
        {
            Nx = Normals[0].first;
            Ny = Normals[0].second;
        }
        else if (!Closed && I == N - 1)
        {
            Nx = Normals[SegCount - 1].first;
            Ny = Normals[SegCount - 1].second;
        }
        else
        {
            const auto& N0 = Normals[(I + SegCount - 1) % SegCount];
            const auto& N1 = Normals[I % SegCount];
            float Bx = N0.first + N1.first;
            float By = N0.second + N1.second;
            float BLen = std::hypot(Bx, By);
            if (BLen > 1e-4f)
            {
                Nx = Bx / BLen;
                Ny = By / BLen;
                float Dot = Nx * N1.first + Ny * N1.second;
                Scale = (Dot > 0.25f) ? std::min(1.0f / Dot, 2.5f) : 2.5f;
            }
            else
            {
                Nx = N1.first;
                Ny = N1.second;
            }
        }
        float Px = Pts[I].first, Py = Pts[I].second;
        float Cx = Nx * CoreHalf * Scale, Cy = Ny * CoreHalf * Scale;
        float Ox = Nx * OuterHalf * Scale, Oy = Ny * OuterHalf * Scale;
        Verts.push_back({Px + Ox, Py + Oy, 0.f, Transparent, 0.5f, 0.5f});
        Verts.push_back({Px + Cx, Py + Cy, 0.f, Color, 0.5f, 0.5f});
        Verts.push_back({Px - Cx, Py - Cy, 0.f, Color, 0.5f, 0.5f});
        Verts.push_back({Px - Ox, Py - Oy, 0.f, Transparent, 0.5f, 0.5f});
    }

    auto AddQuad = [&](uint16_t A, uint16_t B, uint16_t CIdx, uint16_t D)
    {
        Idxs.push_back(A);
        Idxs.push_back(B);
        Idxs.push_back(CIdx);
        Idxs.push_back(A);
        Idxs.push_back(CIdx);
        Idxs.push_back(D);
    };

    for (size_t I = 0; I < SegCount; ++I)
    {
        uint16_t A = uint16_t(I * 4);
        uint16_t B = uint16_t(((I + 1) % N) * 4);
        AddQuad(A + 0, B + 0, B + 1, A + 1); // 外侧左羽化
        AddQuad(A + 1, B + 1, B + 2, A + 2); // 核心实色带
        AddQuad(A + 2, B + 2, B + 3, A + 3); // 外侧右羽化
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

    Method(C, "FillPolygon",
           {T::Void,
            {{"points", C.Type("Array<number>")},
             {"color", T::Dynamic}}},
           [](Canvas2D& Self, Frame& F)
           {
               Self.RequirePass();
               if (Self.ClippedOut())
                   return;
               auto Pts = ParsePointList(F.Argument(0), 3);
               uint32_t Color = PackColor(F.Argument(1));
               Self.ResetGeometry();
               auto& Verts = Self.Vertices;
               auto& Idxs = Self.Indices;
               Verts.reserve(Pts.size());
               Idxs.reserve((Pts.size() - 2) * 3);
               for (const auto& [Px, Py] : Pts)
                   Verts.push_back({Px, Py, 0.f, Color, 0.5f, 0.5f});
               for (size_t I = 1; I + 1 < Pts.size(); ++I)
               {
                   Idxs.push_back(0);
                   Idxs.push_back(uint16_t(I));
                   Idxs.push_back(uint16_t(I + 1));
               }
               Self.SubmitSolid(Verts, Idxs);
           });

    Method(C, "DrawPolyline",
           {T::Void,
            {{"points", C.Type("Array<number>")},
             {"color", T::Dynamic},
             {"thickness", T::Number, Value::Number(1)},
             {"closed", T::Bool, Value::Bool(false)}}},
           [](Canvas2D& Self, Frame& F)
           {
               Self.RequirePass();
               if (Self.ClippedOut())
                   return;
               auto Pts = ParsePointList(F.Argument(0), 2);
               uint32_t Color = PackColor(F.Argument(1));
               float Thick = Finite(F.ArgumentOrDefault(2));
               bool Closed = F.ArgumentOrDefault(3).AsBool();
               SubmitPolylineAA(Self, Pts, Color, Thick, Closed);
           });

    Method(C, "DrawCubicBezier",
           {T::Void,
            {{"x0", T::Number},
             {"y0", T::Number},
             {"cx0", T::Number},
             {"cy0", T::Number},
             {"cx1", T::Number},
             {"cy1", T::Number},
             {"x1", T::Number},
             {"y1", T::Number},
             {"color", T::Dynamic},
             {"thickness", T::Number, Value::Number(2)},
             {"segments", T::Number, Value::Number(28)}}},
           [](Canvas2D& Self, Frame& F)
           {
               Self.RequirePass();
               if (Self.ClippedOut())
                   return;
               float X0 = Finite(F.Argument(0)), Y0 = Finite(F.Argument(1));
               float Cx0 = Finite(F.Argument(2)), Cy0 = Finite(F.Argument(3));
               float Cx1 = Finite(F.Argument(4)), Cy1 = Finite(F.Argument(5));
               float X1 = Finite(F.Argument(6)), Y1 = Finite(F.Argument(7));
               uint32_t Color = PackColor(F.Argument(8));
               float Thick = Finite(F.ArgumentOrDefault(9));
               int Segs = std::clamp(int(std::round(Finite(F.ArgumentOrDefault(10)))), 2, 128);
               std::vector<std::pair<float, float>> Pts;
               Pts.reserve(size_t(Segs) + 1);
               for (int I = 0; I <= Segs; ++I)
               {
                   float T = float(I) / float(Segs);
                   float U = 1.0f - T;
                   float B0 = U * U * U;
                   float B1 = 3.0f * U * U * T;
                   float B2 = 3.0f * U * T * T;
                   float B3 = T * T * T;
                   Pts.push_back({B0 * X0 + B1 * Cx0 + B2 * Cx1 + B3 * X1,
                                  B0 * Y0 + B1 * Cy0 + B2 * Cy1 + B3 * Y1});
               }
               SubmitPolylineAA(Self, Pts, Color, Thick, false);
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
