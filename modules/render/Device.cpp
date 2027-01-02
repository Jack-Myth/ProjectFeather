// 实现渲染设备（Device）的初始化、窗口表面桥接、swapchain 尺寸调整、帧/Pass 生命周期管理
// 以及渲染能力与统计信息的脚本绑定（基于 bgfx）。
#include "Render.hpp"
#include <atomic>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace Feather::Render
{
namespace
{
// bgfx 仅支持进程内单一活跃上下文，用原子标志阻止重复创建 Device。
std::atomic_flag InUse{};
using Backend = bgfx::RendererType;
constexpr std::pair<const char*, Backend::Enum> Backends[] = {
    {"auto", Backend::Count},       {"noop", Backend::Noop},         {"d3d11", Backend::Direct3D11},
    {"d3d12", Backend::Direct3D12}, {"vulkan", Backend::Vulkan},     {"opengl", Backend::OpenGL},
    {"opengles", Backend::OpenGLES},{"webgl2", Backend::OpenGLES},   {"metal", Backend::Metal}};

#if defined(__EMSCRIPTEN__) || defined(FEATHER_STATIC)
extern "C" std::uint32_t FeatherGetWindowSurfaceV1(const Value*, WindowSurfaceV1*, std::uint32_t) noexcept;
#endif

// 通过原生对象 type_info 所在模块地址反查窗口模块导出的 FeatherGetWindowSurfaceV1 函数指针。
GetWindowSurfaceV1 ResolveWindow(const Value& W)
{
    Check(W.GetType() == ValueType::Object && !W.IsScriptObject(), "expected window.Window");
#if defined(__EMSCRIPTEN__) || defined(FEATHER_STATIC)
    return &FeatherGetWindowSurfaceV1;
#elif defined(_WIN32)
    // 定位该原生实例所属动态库（兼容 RTLD_LOCAL 加载的模块）。
    const void* Address = &typeid(*W.AsNativeObject());
    HMODULE Module{};
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(Address), &Module))
        return reinterpret_cast<GetWindowSurfaceV1>(GetProcAddress(Module, WindowSurfaceEntry));
    return nullptr;
#else
    const void* Address = &typeid(*W.AsNativeObject());
    Dl_info Info{};
    if (dladdr(Address, &Info))
    {
        if (auto Module = dlopen(Info.dli_fname, RTLD_NOW | RTLD_NOLOAD))
        {
            auto Fn = reinterpret_cast<GetWindowSurfaceV1>(dlsym(Module, WindowSurfaceEntry));
            dlclose(Module);
            return Fn;
        }
    }
    return nullptr;
#endif
}

WindowSurfaceV1 Surface(Device& D)
{
    return QueryWindowSurface(D.Query, D.Window);
}
} // namespace

GetWindowSurfaceV1 ResolveWindowSurface(const Value& W)
{
    return ResolveWindow(W);
}

WindowSurfaceV1 QueryWindowSurface(GetWindowSurfaceV1 Query, const Value& W)
{
    WindowSurfaceV1 S{};
    Check(Query && Query(&W, &S, sizeof S) && S.Open, "expected open window.Window");
    return S;
}

namespace
{
// 创建并初始化 bgfx 渲染设备：可选绑定窗口 swapchain，支持 auto/d3d11/d3d12/vulkan/opengl/metal/noop 后端。
Value Create(Frame& F)
{
    auto D = std::make_shared<Device>();
    D->Window = F.ArgumentOrDefault(0);
    auto& Config = F.ArgumentOrDefault(1);
    auto Requested = Option(Config, "Backend", Null(D->Window) ? "noop" : "auto");
    bgfx::Init Init;
    auto It = std::find_if(std::begin(Backends), std::end(Backends), [&](auto B) { return Requested == B.first; });
    Check(It != std::end(Backends), "unknown render backend");
    Init.type = It->second;
    uint32_t W = 1, H = 1;
    if (!Null(D->Window))
    {
        D->Query = ResolveWindow(D->Window);
        auto S = Surface(*D);
        Check(S.Window || Init.type == Backend::Noop, "window has no native surface");
        Init.swapChain.ndt = reinterpret_cast<void*>(S.Display);
        Init.swapChain.nwh = reinterpret_cast<void*>(S.Window);
        if (S.Platform == WindowPlatform::Wayland)
            Init.platformData.type = bgfx::NativeWindowHandleType::Wayland;
        W = std::max(1, S.PixelWidth);
        H = std::max(1, S.PixelHeight);
    }
    if (auto V = Field(Config, "Width"))
        W = Dimension(*V);
    if (auto V = Field(Config, "Height"))
        H = Dimension(*V);
    Check(W <= UINT16_MAX && H <= UINT16_MAX, "surface too large");
    Init.swapChain.width = W;
    Init.swapChain.height = H;
    D->Swap = Init.swapChain;
    Init.reset = D->ResetFlags = Flag(Config, "VSync", true) ? BGFX_RESET_VSYNC : BGFX_RESET_NONE;
    Check(!InUse.test_and_set(), "a render device is already open");
    if (!bgfx::init(Init))
    {
        InUse.clear();
        throw std::runtime_error("bgfx initialization failed");
    }
    D->Open = true;
    Check(Init.type == Backend::Count || bgfx::getRendererType() == Init.type, "requested backend unavailable");
    return Wrap(F, D);
}

struct Clear
{
    uint16_t Flags{};
    uint32_t Color{};
    float Depth{1};
    uint8_t Stencil{};
};

float Unit(const Value& V)
{
    auto N = V.AsNumber();
    Check(N >= 0 && N <= 1, "expected component in [0,1]");
    return static_cast<float>(N);
}

Clear ParseClear(const Value& Config)
{
    Clear C;
    if (auto V = Field(Config, "Color"))
    {
        C.Color = ParseColor(*V);
        C.Flags |= BGFX_CLEAR_COLOR;
    }
    if (auto V = Field(Config, "Depth"))
    {
        C.Flags |= BGFX_CLEAR_DEPTH;
        C.Depth = Unit(*V);
    }
    if (auto V = Field(Config, "Stencil"))
    {
        C.Flags |= BGFX_CLEAR_STENCIL;
        C.Stencil = uint8_t(UInt(*V, 0, 255));
    }
    return C;
}
} // namespace

// 解析 RGBA 颜色（支持 4 元素数组或 {R, G, B, A} 对象，分量范围 [0, 1]），打包为 32 位 0xRRGGBBAA。
uint32_t ParseColor(const Value& V)
{
    uint32_t Color = 0;
    bool IsArray = V.IsScriptObject() && V.AsScriptObject()->IsArray();
    if (IsArray)
        Check(Array(V).GetArrayLength() == 4, "expected four color components");
    const char* Names[] = {"R", "G", "B", "A"};
    for (int I = 0; I < 4; ++I)
    {
        auto Component = IsArray ? Array(V).GetArrayElement(I) : Required(V, Names[I]);
        Color = (Color << 8) | uint32_t(std::lround(Unit(Component) * 255));
    }
    return Color;
}

// 按依赖顺序释放文字渲染器、当前绑定、托管 GPU 资源，并关闭 bgfx 上下文。
void Device::Close()
{
    if (!Open)
        return;
    Text.reset();
    Bound.Reset();
    ActiveTarget.reset();
    while (!Resources.empty())
        Resources.front()->Dispose();
    bgfx::shutdown();
    Open = FrameOpen = PassOpen = false;
    Window = {};
    InUse.clear();
}

namespace
{
bool RawIsOpen(Vm&, const VmValue* Args, size_t Count, VmValue& Out) noexcept
{
    if (Count != 1)
        return false;
    auto* DP = FastPtr<Device>(Args[0]);
    if (!DP || !*DP)
        return false;
    Out = VmValue::FromBool((*DP)->Open);
    return true;
}

bool RawBeginFrame(Vm&, const VmValue* Args, size_t Count, VmValue& Out) noexcept
{
    if (Count != 1)
        return false;
    auto* DP = FastPtr<Device>(Args[0]);
    if (!DP || !*DP || !(*DP)->Open || (*DP)->FrameOpen || (*DP)->Query || (*DP)->Text)
        return false;
    (*DP)->NextView = 0;
    (*DP)->FrameOpen = true;
    Out = VmValue::Null();
    return true;
}

bool RawEndFrame(Vm&, const VmValue* Args, size_t Count, VmValue& Out) noexcept
{
    if (Count != 1)
        return false;
    auto* DP = FastPtr<Device>(Args[0]);
    if (!DP || !*DP || !(*DP)->FrameOpen || (*DP)->PassOpen)
        return false;
    bgfx::frame();
    (*DP)->FrameOpen = false;
    Out = VmValue::Null();
    return true;
}

bool RawBeginPass(Vm&, const VmValue* Args, size_t Count, VmValue& Out) noexcept
{
    if (Count < 1 || Count > 3)
        return false;
    auto* DP = FastPtr<Device>(Args[0]);
    if (!DP || !*DP || !(*DP)->FrameOpen || (*DP)->PassOpen ||
        (*DP)->NextView >= bgfx::getCaps()->limits.maxViews)
        return false;
    if (Count == 3 && !Args[2].IsNull())
        return false; // clear config handled by Replayable fallback
    Ptr<Target> TargetPtr;
    if (Count >= 2 && !Args[1].IsNull())
    {
        auto* TP = FastPtr<Target>(Args[1]);
        if (!TP || !*TP || (*TP)->Owner != DP->get())
            return false;
        TargetPtr = *TP;
    }
    auto& D = **DP;
    D.ActiveTarget = TargetPtr;
    D.View = static_cast<bgfx::ViewId>(D.NextView++);
    bgfx::resetView(D.View);
    bgfx::setViewMode(D.View, bgfx::ViewMode::Sequential);
    bgfx::setViewFrameBuffer(D.View, {TargetPtr ? TargetPtr->Id : bgfx::kInvalidHandle});
    D.HasViewTransform = false;
    D.ViewWidth = uint16_t(TargetPtr ? TargetPtr->Width : D.Swap.width);
    D.ViewHeight = uint16_t(TargetPtr ? TargetPtr->Height : D.Swap.height);
    bgfx::setViewRect(D.View, 0, 0, D.ViewWidth, D.ViewHeight);
    bgfx::setViewClear(D.View, 0, 0, 1.0f, 0);
    bgfx::touch(D.View);
    D.PassOpen = true;
    Out = VmValue::Null();
    return true;
}

bool RawEndPass(Vm&, const VmValue* Args, size_t Count, VmValue& Out) noexcept
{
    if (Count != 1)
        return false;
    auto* DP = FastPtr<Device>(Args[0]);
    if (!DP || !*DP || !(*DP)->Open || !(*DP)->PassOpen)
        return false;
    auto& D = **DP;
    D.Bound.Reset();
    D.ActiveTarget.reset();
    D.PassOpen = false;
    Out = VmValue::Null();
    return true;
}
} // namespace

// 向 NativeRegistry 导出 Size、Capabilities、RenderStats 与 Device 类及其帧/Pass 控制方法。
void ExportDevice(NativeRegistry& R)
{
    struct Size
    {
        uint32_t Width, Height;
    };

    auto Dimensions = R.Class<Size>("Size");
    Dimensions.Property("Width", T::Number, [](const auto& V) { return Value::Number(V.Width); });
    Dimensions.Property("Height", T::Number, [](const auto& V) { return Value::Number(V.Height); });

    struct Capabilities
    {
        bool HomogeneousDepth, OriginBottomLeft;
    };

    auto Caps = R.Class<Capabilities>("Capabilities");
    Caps.Property("HomogeneousDepth", T::Bool, [](const auto& V) { return Value::Bool(V.HomogeneousDepth); });
    Caps.Property("OriginBottomLeft", T::Bool, [](const auto& V) { return Value::Bool(V.OriginBottomLeft); });

    struct RenderStats
    {
        uint32_t DrawCalls;
        uint16_t VertexBuffers, IndexBuffers, Textures, FrameBuffers;
        int64_t TextureBytes, TargetBytes, GpuBytes, GpuBudget;
    };

    auto Stats = R.Class<RenderStats>("RenderStats");
    Stats.Property("DrawCalls", T::Number, [](const auto& V) { return Value::Number(double(V.DrawCalls)); });
    Stats.Property("VertexBuffers", T::Number, [](const auto& V) { return Value::Number(double(V.VertexBuffers)); });
    Stats.Property("IndexBuffers", T::Number, [](const auto& V) { return Value::Number(double(V.IndexBuffers)); });
    Stats.Property("Textures", T::Number, [](const auto& V) { return Value::Number(double(V.Textures)); });
    Stats.Property("FrameBuffers", T::Number, [](const auto& V) { return Value::Number(double(V.FrameBuffers)); });
    Stats.Property("TextureBytes", T::Number, [](const auto& V) { return Value::Number(double(V.TextureBytes)); });
    Stats.Property("TargetBytes", T::Number, [](const auto& V) { return Value::Number(double(V.TargetBytes)); });
    Stats.Property("GpuBytes", T::Number, [](const auto& V) { return Value::Number(double(V.GpuBytes)); });
    Stats.Property("GpuBudget", T::Number, [](const auto& V) { return Value::Number(double(V.GpuBudget)); });
    auto C = R.Class<Ptr<Device>>(Device::Name);
    Method(C, "GetStats", {Stats.Key.Id, {}},
           [Key = Stats.Key](Device& D, Frame& F)
           {
               D.Require();
               const auto* S = bgfx::getStats();
               return Key.In(F.Machine())
                   .New(RenderStats{S->numDraw, S->numVertexBuffers, S->numIndexBuffers, S->numTextures,
                                    S->numFrameBuffers, S->textureMemoryUsed, S->rtMemoryUsed, S->gpuMemoryUsed,
                                    S->gpuMemoryMax});
           });
    Method(C, "GetCapabilities", {Caps.Key.Id, {}},
           [Key = Caps.Key](Device& D, Frame& F)
           {
               D.Require();
               const auto* Info = bgfx::getCaps();
               return Key.In(F.Machine()).New(Capabilities{Info->homogeneousDepth, Info->originBottomLeft});
           });
    C.StaticMethod("Create", {C.Key.Id, {{"win", T::Dynamic, Value{}}, {"config", T::Dynamic, Value{}}}}, Create);
    Method(C, "IsOpen", {T::Bool, {}}, [](Device& D, Frame&) { return Value::Bool(D.Open); },
           NativeCallMode::Replayable, &RawIsOpen);
    Method(C, "Close", {T::Void, {}}, [](Device& D, Frame&) { D.Close(); });
    Method(C, "GetBackend", {T::String, {}},
           [](Device& D, Frame&)
           {
               D.Require();
               for (auto [Name, Type] : Backends)
                   if (bgfx::getRendererType() == Type)
                       return Value::String(Name);
               return Value::String(bgfx::getRendererName(bgfx::getRendererType()));
           });
    Method(
        C, "GetSize", {Dimensions.Key.Id, {}},
        [Key = Dimensions.Key](Device& D, Frame& F)
        {
            D.Require();
            return Key.In(F.Machine()).New(Size{D.Swap.width, D.Swap.height});
        },
        NativeCallMode::Replayable);
    Method(C, "Resize", {T::Void, {{"width", T::Number}, {"height", T::Number}}},
           [](Device& D, Frame& F)
           {
               D.Require();
               Check(!D.FrameOpen, "resize between frames");
               auto W = Dimension(F.Argument(0)), H = Dimension(F.Argument(1));
               D.Swap.width = W;
               D.Swap.height = H;
               // Noop 后端没有物理 swapchain，也不支持带 BACKBUFFER 能力的纹理格式。
               if (bgfx::getRendererType() != Backend::Noop)
                   bgfx::reset(D.ResetFlags, &D.Swap);
           });
    Method(
        C, "BeginFrame", {T::Void, {}},
        [](Device& D, Frame&)
        {
            D.Require();
            Check(!D.FrameOpen, "frame already open");
            if (D.Query)
                Surface(D);
            PruneText(D);
            D.NextView = 0;
            D.FrameOpen = true;
        },
        NativeCallMode::Replayable, &RawBeginFrame);
    Method(
        C, "EndFrame", {T::Void, {}},
        [](Device& D, Frame&)
        {
            Check(D.FrameOpen && !D.PassOpen, "expected frame with no active pass");
            bgfx::frame();
            D.FrameOpen = false;
        },
        NativeCallMode::Replayable, &RawEndFrame);
    Method(
        C, "BeginPass", {T::Void, {{"target", Key<Target>().Id, Value{}}, {"clear", T::Dynamic, Value{}}}},
        [](Device& D, Frame& F)
        {
            Check(D.FrameOpen && !D.PassOpen, "expected frame with no active pass");
            Check(D.NextView < bgfx::getCaps()->limits.maxViews, "too many passes");
            auto& V = F.ArgumentOrDefault(0);
            auto TargetPtr = Null(V) ? nullptr : Get<Target>(F, V);
            if (TargetPtr)
                D.Own(*TargetPtr);
            auto Clear = ParseClear(F.ArgumentOrDefault(1));
            D.ActiveTarget = TargetPtr;
            D.View = static_cast<bgfx::ViewId>(D.NextView++);
            bgfx::resetView(D.View);
            bgfx::setViewMode(D.View, bgfx::ViewMode::Sequential);
            bgfx::setViewFrameBuffer(D.View, {TargetPtr ? TargetPtr->Id : bgfx::kInvalidHandle});
            D.HasViewTransform = false;
            D.ViewWidth = uint16_t(TargetPtr ? TargetPtr->Width : D.Swap.width);
            D.ViewHeight = uint16_t(TargetPtr ? TargetPtr->Height : D.Swap.height);
            bgfx::setViewRect(D.View, 0, 0, D.ViewWidth, D.ViewHeight);
            bgfx::setViewClear(D.View, Clear.Flags, Clear.Color, Clear.Depth, Clear.Stencil);
            bgfx::touch(D.View);
            D.PassOpen = true;
        },
        NativeCallMode::Replayable, &RawBeginPass);
    Method(
        C, "EndPass", {T::Void, {}},
        [](Device& D, Frame&)
        {
            D.Pass();
            D.Bound.Reset();
            D.ActiveTarget.reset();
            D.PassOpen = false;
        },
        NativeCallMode::Replayable, &RawEndPass);
    ExportDraw(C);
    ExportText(C);
}
} // namespace Feather::Render
