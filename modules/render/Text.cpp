// 实现基于 bgfx 瞬态缓冲与动态分页字形图集的 GPU 文本渲染（Device.DrawText），
// 并为 Canvas2D 提供共用的 2D 四边形网格提交辅助函数（SubmitQuadMesh）。
#include "Assets.hpp"
#include <bx/math.h>
#include <cstring>
#include "generated/vs_quad_dx11.h"
#include "generated/fs_quad_dx11.h"
#include "generated/vs_quad_spirv.h"
#include "generated/fs_quad_spirv.h"
#include "generated/vs_quad_glsl.h"
#include "generated/fs_quad_glsl.h"
#include "generated/vs_quad_essl.h"
#include "generated/fs_quad_essl.h"
#include "generated/vs_quad_metal.h"
#include "generated/fs_quad_metal.h"
#include "generated/vs_quad_wgsl.h"
#include "generated/fs_quad_wgsl.h"

namespace Feather::Render
{
namespace
{
template <std::size_t N> bgfx::ShaderHandle QuadShader(const std::uint8_t (&Bytes)[N])
{
    return bgfx::createShader(bgfx::makeRef(Bytes, static_cast<std::uint32_t>(N)));
}

// 根据当前活跃的 bgfx 图形后端选择对应的预编译内置四边形着色器（DX11/SPIR-V/GLSL/ESSL/Metal/WGSL）。
bgfx::ProgramHandle CreateProgram(bgfx::RendererType::Enum Renderer)
{
    bgfx::ShaderHandle Vertex = BGFX_INVALID_HANDLE;
    bgfx::ShaderHandle Fragment = BGFX_INVALID_HANDLE;
    switch (Renderer)
    {
    case bgfx::RendererType::Direct3D11:
    case bgfx::RendererType::Direct3D12:
        Vertex = QuadShader(vs_quad_dx11);
        Fragment = QuadShader(fs_quad_dx11);
        break;
    case bgfx::RendererType::Vulkan:
        Vertex = QuadShader(vs_quad_spirv);
        Fragment = QuadShader(fs_quad_spirv);
        break;
    case bgfx::RendererType::OpenGL:
        Vertex = QuadShader(vs_quad_glsl);
        Fragment = QuadShader(fs_quad_glsl);
        break;
    case bgfx::RendererType::OpenGLES:
        Vertex = QuadShader(vs_quad_essl);
        Fragment = QuadShader(fs_quad_essl);
        break;
    case bgfx::RendererType::Metal:
        Vertex = QuadShader(vs_quad_metal);
        Fragment = QuadShader(fs_quad_metal);
        break;
    case bgfx::RendererType::WebGPU:
        Vertex = QuadShader(vs_quad_wgsl);
        Fragment = QuadShader(fs_quad_wgsl);
        break;
    default:
        throw std::runtime_error("selected bgfx renderer has no text shader");
    }
    if (!bgfx::isValid(Vertex) || !bgfx::isValid(Fragment))
    {
        if (bgfx::isValid(Vertex))
            bgfx::destroy(Vertex);
        if (bgfx::isValid(Fragment))
            bgfx::destroy(Fragment);
        throw std::runtime_error("cannot create text shaders");
    }
    auto Program = bgfx::createProgram(Vertex, Fragment, true);
    if (!bgfx::isValid(Program))
        throw std::runtime_error("cannot link text shader program");
    return Program;
}

struct Vertex
{
    float X, Y, Z;
    uint32_t Color;
    float U, V;
};

// 动态字形图集的单页 GPU 纹理，采用按行排列（shelf packing）增量上传字形。
struct Page
{
    Resource Texture;
    int Size, X{}, Y{}, Row{};

    Page(Device& D, int Side) : Size(Side)
    {
        Texture.Adopt(D, bgfx::createTexture2D(uint16_t(Side), uint16_t(Side), false, 1, bgfx::TextureFormat::RGBA8,
                                               BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP | BGFX_SAMPLER_MIN_POINT |
                                                   BGFX_SAMPLER_MAG_POINT));
    }
};

struct Entry
{
    Glyph Shape;
    Page* Sheet{};
    int X{}, Y{};
};

// 对应某一字体在特定量化字号下的动态字形图集，按需光栅化并缓存未命中的码点。
struct Atlas
{
    std::list<Page> Pages;
    std::unordered_map<int, Entry> Entries;

    const Entry& Lookup(Device& D, Font& FontData, int Cp, float Scale)
    {
        if (auto It = Entries.find(Cp); It != Entries.end())
            return It->second;
        Entry E{Glyph(FontData, Cp, Scale)};
        auto& G = E.Shape;
        if (G.W && G.H)
        {
            int W = G.W + 2, H = G.H + 2;
            int Limit = std::min<int>(bgfx::getCaps()->limits.maxTextureSize, UINT16_MAX);
            Check(W <= Limit && H <= Limit && uint64_t(W) * H * 4 <= INT_MAX, "glyph exceeds texture limits");
            Page* P = Pages.empty() ? nullptr : &Pages.back();
            if (P && P->X + W > P->Size)
            {
                P->X = 0;
                P->Y += P->Row;
                P->Row = 0;
            }
            if (!P || W > P->Size || P->Y + H > P->Size)
                P = &Pages.emplace_back(D, std::max({std::min(512, Limit), W, H}));
            auto Coverage = BlankImage(W, H, 1);
            G.Paint(FontData, Scale, *Coverage, 1, 1);
            auto* Upload = bgfx::alloc(uint32_t(W * H * 4));
            WriteWhiteCoverage(Upload->data, Coverage->Pixels);
            bgfx::updateTexture2D({P->Texture.Id}, 0, 0, uint16_t(P->X), uint16_t(P->Y), uint16_t(W), uint16_t(H),
                                  Upload);
            E.Sheet = P;
            E.X = P->X + 1;
            E.Y = P->Y + 1;
            P->X += W;
            P->Row = std::max(P->Row, H);
        }
        return Entries.emplace(Cp, E).first->second;
    }
};

struct Quad
{
    const Entry* E;
    float X, Y;
};
} // namespace

// 挂接在 Device 上的文字与 2D 通用渲染器，按 weak_ptr<Font> 和量化字号缓存字形图集。
struct TextRenderer
{
    bgfx::VertexLayout Layout;
    Resource Program, Sampler;
    std::vector<Quad> Quads;
    using FontKey = std::weak_ptr<Font>;
    std::map<FontKey, std::map<int, Atlas>, std::owner_less<FontKey>> Fonts;

    explicit TextRenderer(Device& D)
    {
        Layout.begin()
            .add(bgfx::Attrib::Position, 3, bgfx::AttribType::Float)
            .add(bgfx::Attrib::Color0, 4, bgfx::AttribType::Uint8, true)
            .add(bgfx::Attrib::TexCoord0, 2, bgfx::AttribType::Float)
            .end();
        if (bgfx::getRendererType() != bgfx::RendererType::Noop)
        {
            Program.Adopt(D, CreateProgram(bgfx::getRendererType()));
            Sampler.Adopt(D, bgfx::createUniform("s_texture", bgfx::UniformType::Sampler));
        }
    }
};

// 每帧开始时清理已销毁字体对应的图集缓存，避免显存泄漏。
void PruneText(Device& D)
{
    if (D.Text)
        std::erase_if(D.Text->Fonts, [](const auto& Pair) { return Pair.first.expired(); });
}

namespace
{
// 将排版好的字形四边形按所属图集页分批（每批最多 16384 个四边形）写入瞬态缓冲并提交绘制。
void SubmitText(Device& D, const std::vector<Quad>& Quads, float Ratio, uint32_t Color)
{
    auto& R = *D.Text;
    if (bgfx::getRendererType() == bgfx::RendererType::Noop)
    {
        bgfx::touch(D.View);
        return;
    }
    auto Count = Quads.size();
    bgfx::TransientVertexBuffer Vertices;
    bgfx::TransientIndexBuffer Indices;
    Check(Count <= UINT32_MAX / (4 * sizeof(Vertex)) &&
              bgfx::allocTransientBuffers(&Vertices, R.Layout, uint32_t(Count * 4), &Indices, uint32_t(Count * 6)),
          "insufficient transient text buffers");
    // 默认 Pass 使用单位视图/投影矩阵；此处通过逐次绘制的模型矩阵映射到像素坐标系，
    // 以免覆盖同一 View 中自定义绘制的视图变换。
    float Ortho[16];
    if (!D.HasViewTransform)
        bx::mtxOrtho(Ortho, 0.f, float(D.ViewWidth), float(D.ViewHeight), 0.f, 0.f, 1.f, 0.f,
                     bgfx::getCaps()->homogeneousDepth);
    for (size_t First = 0; First < Count;)
    {
        auto* P = Quads[First].E->Sheet;
        size_t End = First + 1;
        while (End < Count && Quads[End].E->Sheet == P && End - First < 16384)
            ++End;
        auto N = uint32_t(End - First);
        auto* V = reinterpret_cast<Vertex*>(Vertices.data) + First * 4;
        auto* I = reinterpret_cast<uint16_t*>(Indices.data) + First * 6;
        for (uint32_t J = 0; J < N; ++J)
        {
            auto [E, X, Y] = Quads[First + J];
            float Right = X + E->Shape.W * Ratio, Bottom = Y + E->Shape.H * Ratio;
            float U = float(E->X) / P->Size, V0 = float(E->Y) / P->Size;
            float U1 = float(E->X + E->Shape.W) / P->Size, V1 = float(E->Y + E->Shape.H) / P->Size;
            *V++ = {X, Y, 0, Color, U, V0};
            *V++ = {Right, Y, 0, Color, U1, V0};
            *V++ = {Right, Bottom, 0, Color, U1, V1};
            *V++ = {X, Bottom, 0, Color, U, V1};
            for (unsigned Corner : {0, 1, 2, 0, 2, 3})
                *I++ = uint16_t(J * 4 + Corner);
        }
        if (!D.HasViewTransform)
            bgfx::setTransform(Ortho);
        if (D.Bound.Scissor)
        {
            auto [X, Y, W, H] = *D.Bound.Scissor;
            bgfx::setScissor(X, Y, W, H);
        }
        bgfx::setVertexBuffer(0, &Vertices, uint32_t(First * 4), N * 4);
        bgfx::setIndexBuffer(&Indices, uint32_t(First * 6), N * 6);
        bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | BGFX_STATE_BLEND_ALPHA);
        bgfx::setTexture(0, {R.Sampler.Id}, bgfx::TextureHandle{P->Texture.Id});
        bgfx::submit(D.View, {R.Program.Id});
        First = End;
    }
}

void DrawText(Device& D, Frame& F)
{
    D.Pass();
    if (D.ActiveTarget)
        D.Own(*D.ActiveTarget);
    auto Face = FontArg(F);
    auto Points = Codepoints(F.Argument(1).AsString());
    float X = float(F.Argument(2).AsNumber()), Y = float(F.Argument(3).AsNumber());
    Check(std::isfinite(X) && std::isfinite(Y), "invalid text origin");
    Metrics M(*Face, F.Argument(4));
    int SizeKey = std::max(1, int(std::lround(F.Argument(4).AsNumber() * 64)));
    Metrics Baked(*Face, N(SizeKey / 64.0));
    float Ratio = M.Scale / Baked.Scale;
    auto& Tint = F.ArgumentOrDefault(5);
    uint32_t Color = Null(Tint) ? UINT32_MAX : ParseColor(Tint);
    // 顶点属性 Color0 在内存中按归一化 RGBA 字节序存储。
    uint8_t Channels[] = {uint8_t(Color >> 24), uint8_t(Color >> 16), uint8_t(Color >> 8), uint8_t(Color)};
    std::memcpy(&Color, Channels, sizeof Color);
    if (!D.Text)
        D.Text = std::make_shared<TextRenderer>(D);
    auto& A = D.Text->Fonts[Face][SizeKey];
    float Pen = X, Baseline = Y + M.Ascent;
    int Prev = -1;
    auto& Quads = D.Text->Quads;
    Quads.clear();
    for (int Cp : Points)
    {
        if (Cp == '\n')
        {
            Pen = X;
            Baseline += M.Line;
            Prev = -1;
            continue;
        }
        auto& E = A.Lookup(D, *Face, Cp, Baked.Scale);
        if (Prev >= 0)
            Pen += Kern(*Face, Prev, E.Shape.Id, M.Scale);
        if (E.Sheet)
            Quads.push_back(
                {&E, std::round(Pen + E.Shape.X * Ratio), std::round(std::round(Baseline) + E.Shape.Y * Ratio)});
        Pen += float(E.Shape.Advance * Ratio);
        Prev = E.Shape.Id;
    }
    if (!Quads.empty())
        SubmitText(D, Quads, Ratio, Color);
}
} // namespace

void DrawTextWithArgs(Device& D, Frame& F)
{
    DrawText(D, F);
}

// 通用 2D 三角网格提交通道，供 Canvas2D 复用内置四边形着色器、正交投影与 Scissor 状态。
void SubmitQuadMesh(Device& D, bgfx::TextureHandle Texture, const void* VertexData, uint32_t VertexCount,
                    const uint16_t* IndexData, uint32_t IndexCount)
{
    if (!VertexCount || !IndexCount)
        return;
    if (!D.Text)
        D.Text = std::make_shared<TextRenderer>(D);
    if (bgfx::getRendererType() == bgfx::RendererType::Noop)
    {
        bgfx::touch(D.View);
        return;
    }
    auto& R = *D.Text;
    bgfx::TransientVertexBuffer Vertices;
    bgfx::TransientIndexBuffer Indices;
    Check(bgfx::allocTransientBuffers(&Vertices, R.Layout, VertexCount, &Indices, IndexCount),
          "insufficient transient 2D buffers");
    std::memcpy(Vertices.data, VertexData, size_t(VertexCount) * sizeof(Vertex));
    std::memcpy(Indices.data, IndexData, size_t(IndexCount) * sizeof(uint16_t));
    float Ortho[16];
    if (!D.HasViewTransform)
    {
        bx::mtxOrtho(Ortho, 0.f, float(D.ViewWidth), float(D.ViewHeight), 0.f, 0.f, 1.f, 0.f,
                     bgfx::getCaps()->homogeneousDepth);
        bgfx::setTransform(Ortho);
    }
    if (D.Bound.Scissor)
    {
        auto [X, Y, W, H] = *D.Bound.Scissor;
        bgfx::setScissor(X, Y, W, H);
    }
    bgfx::setVertexBuffer(0, &Vertices, 0, VertexCount);
    bgfx::setIndexBuffer(&Indices, 0, IndexCount);
    bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A | BGFX_STATE_BLEND_ALPHA);
    bgfx::setTexture(0, {R.Sampler.Id}, Texture);
    bgfx::submit(D.View, {R.Program.Id});
}

void ExportText(Class<Device>& C)
{
    Method(C, "DrawText",
           {T::Void,
            {{"font", NativeTypeId{Guid, "Font"}},
             {"text", T::String},
             {"x", T::Number},
             {"y", T::Number},
             {"size", T::Number},
             {"color", T::Dynamic, Value{}}}},
           DrawText);
}
} // namespace Feather::Render
