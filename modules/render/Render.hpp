// Feather 渲染子系统的核心内部头文件，定义基于 bgfx 的 GPU 资源基类、Device 状态、
// 各类渲染资源包装结构体（缓冲、着色器、管线、纹理、渲染目标）及参数校验工具。
#pragma once
#include <Feather/NativeModule.h>
#include <Feather/ByteBuffer.h>
#include "../WindowSurface.hpp"
#include <bgfx/bgfx.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <list>
#include <map>

namespace Feather::Render
{
using T = NativeValueType;
using Frame = NativeCallFrame;
template <class S> using Ptr = std::shared_ptr<S>;
inline constexpr NativeModuleGuid Guid{
    {0x82, 0xfb, 0x32, 0xda, 0x6c, 0x8f, 0x48, 0x04, 0xbd, 0x41, 0x10, 0xe0, 0x9f, 0x54, 0x69, 0x2b}};

inline void Check(bool Ok, const char* Message)
{
    if (!Ok)
        throw std::invalid_argument(Message);
}

inline bool Null(const Value& V)
{
    return V.GetType() == ValueType::Null;
}

inline uint32_t UInt(const Value& V, uint32_t Min = 0, uint32_t Max = UINT32_MAX)
{
    double N = V.AsNumber();
    Check(N >= Min && N <= Max && N == std::trunc(N), "integer out of range");
    return static_cast<uint32_t>(N);
}

inline uint16_t Dimension(const Value& V)
{
    return static_cast<uint16_t>(UInt(V, 1, UINT16_MAX));
}

inline const std::string& Bytes(const Value& V)
{
    auto* B = ByteBufferData(V);
    Check(B && B->size() <= UINT32_MAX, "expected ByteBuffer of at most 4 GiB");
    return *B;
}

inline const bgfx::Memory* Copy(const std::string& B)
{
    Check(!B.empty(), "empty ByteBuffer");
    return bgfx::copy(B.data(), static_cast<uint32_t>(B.size()));
}

inline ScriptObject& Array(const Value& V)
{
    Check(V.IsScriptObject() && V.AsScriptObject()->IsArray(), "expected array");
    return *V.AsScriptObject();
}

inline std::optional<Value> Field(const Value& Obj, const char* Name)
{
    if (Null(Obj))
        return {};
    Check(Obj.IsScriptObject() && !Obj.AsScriptObject()->IsArray(), "expected config object");
    return Obj.AsScriptObject()->GetRaw(Value::String(Name));
}

inline Value Required(const Value& Obj, const char* Name)
{
    auto V = Field(Obj, Name);
    if (!V)
        throw std::invalid_argument(std::string("missing ") + Name);
    return *V;
}

inline bool Flag(const Value& Obj, const char* Name, bool Default = false)
{
    auto V = Field(Obj, Name);
    return V ? V->AsBool() : Default;
}

template <class E> E Choice(const std::string& Name, std::initializer_list<std::pair<const char*, E>> Options)
{
    for (auto [Key, Result] : Options)
        if (Name == Key)
            return Result;
    throw std::invalid_argument("unknown render option: " + Name);
}

inline std::string Option(const Value& Obj, const char* Name, const char* Default)
{
    auto V = Field(Obj, Name);
    return V ? V->AsString() : Default;
}

template <class S> NativeRegistry::ClassKey<Ptr<S>> Key()
{
    return {{Guid, S::Name}};
}

template <class S> Ptr<S> Get(Frame& F, const Value& V)
{
    return Key<S>().In(F.Machine()).Get(V);
}

template <class S> Value Wrap(Frame& F, Ptr<S> P)
{
    if constexpr (requires(S& Obj, Vm& M) { Obj.TrackExternalMemory(M); })
        if (P)
            P->TrackExternalMemory(F.Machine());
    return Key<S>().In(F.Machine()).New(std::move(P));
}
template <class S> using Class = NativeRegistry::ClassRegistration<Ptr<S>>;

template <class S> inline const Ptr<S>* FastPtr(VmValue V) noexcept
{
    return NativeClass<Ptr<S>>::FastGet(V);
}

template <class S> bool RawIsDisposed(Vm&, const VmValue* Args, size_t Count, VmValue& Out) noexcept
{
    if (Count != 1)
        return false;
    auto* P = FastPtr<S>(Args[0]);
    if (!P || !*P)
        return false;
    Out = VmValue::FromBool(!(*P)->Owner);
    return true;
}

template <class S, class Fn>
void Method(Class<S>& C, const char* Name, NativeSignature Sig, Fn Body,
            NativeCallMode Mode = NativeCallMode::Framed, RawNativeEntry Raw = nullptr)
{
    C.Method(
        Name, Sig,
        [Body](Frame& F) -> Value
        {
            auto Self = Get<S>(F, F.Receiver());
            if constexpr (std::is_void_v<decltype(Body(*Self, F))>)
            {
                Body(*Self, F);
                return {};
            }
            else
                return Body(*Self, F);
        },
        Mode, Raw);
}

// 渲染设备核心状态：管理 bgfx 上下文、活跃窗口 swapchain、当前帧/Pass 状态及全部托管 GPU 资源。
struct Device;

// 所有受 Device 生命周期托管的 bgfx GPU 资源基类；
// 通过双向链表挂接在 Device::Resources 上，确保设备关闭时统一释放底层句柄。
struct Resource
{
    Device* Owner{};
    uint16_t Id = bgfx::kInvalidHandle;
    void (*Destroy)(uint16_t){};
    std::list<Resource*>::iterator Position;
    Resource() = default;
    Resource(const Resource&) = delete;

    virtual ~Resource()
    {
        Dispose();
    }

    void Dispose();

    void Require() const
    {
        Check(Owner != nullptr, "render resource is disposed");
    }
    template <class H> void Adopt(Device& D, H Handle);
};

template <class S> void Lifetime(Class<S>& C)
{
    Method(C, "Dispose", {T::Void, {}}, [](S& R, Frame&) { R.Dispose(); }, NativeCallMode::Replayable);
    Method(C, "IsDisposed", {T::Bool, {}}, [](S& R, Frame&) { return Value::Bool(!R.Owner); },
           NativeCallMode::Replayable, &RawIsDisposed<S>);
}

struct Layout
{
    static constexpr auto Name = "VertexLayout";
    bgfx::VertexLayout Data;
    unsigned Attributes{};
};

// 顶点缓冲与索引缓冲的公共基类，记录元素数量、字节长度、步长与动态标志。
struct Buffer : Resource
{
    uint32_t Count{}, Length{}, Stride{};
    bool Dynamic{};
};

struct VertexBuffer : Buffer
{
    static constexpr auto Name = "VertexBuffer";
};

struct IndexBuffer : Buffer
{
    static constexpr auto Name = "IndexBuffer";
};

// 着色器程序资源，缓存反射得到的 Uniform 名称到 bgfx 类型的映射以供绑定时校验。
struct Shader : Resource
{
    static constexpr auto Name = "Shader";
    std::map<std::string, bgfx::UniformType::Enum> UniformTypes;
};

// 渲染管线对象，组合着色器程序与编码后的 bgfx 渲染状态位（混合、深度、剔除等）。
struct Pipeline
{
    static constexpr auto Name = "Pipeline";
    Ptr<Shader> Program;
    uint64_t State{};
};

struct Uniform : Resource
{
    static constexpr auto Name = "Uniform";
    std::string Label, Type;
    uint16_t Count{};
    unsigned Components{};
};

// 纹理底层 GPU 存储；与 Texture 元数据分离以便多处共享或独立释放。
struct TextureStorage : Resource
{
    std::string MipSource;
};

struct Texture
{
    static constexpr auto Name = "Texture";
    uint16_t Width{}, Height{};
    std::string Format;
    unsigned PixelSize{};
    bool Cube{}, Immutable{};
    unsigned MipCount = 1;
    Ptr<TextureStorage> Storage;

    TextureStorage& Handle() const
    {
        Check(Storage && Storage->Owner, "texture is disposed");
        return *Storage;
    }
};

// 帧缓冲渲染目标（离屏纹理目标或附加窗口 swapchain 目标）。
struct Target : Resource
{
    static constexpr auto Name = "RenderTarget";
    Ptr<Texture> Color, Depth;
    uint16_t Width{}, Height{};
    uint16_t Face{};
    Value Window;
    GetWindowSurfaceV1 Query{};

    void Dispose()
    {
        Resource::Dispose();
        Color.reset();
        Depth.reset();
        Window = {};
        Query = nullptr;
    }
};

// 当前渲染 Pass 内暂存的绘制绑定状态（模型矩阵、管线、顶点/索引缓冲、Uniform、纹理与裁剪矩形）。
struct Bindings
{
    std::optional<std::array<float, 16>> Model;
    Ptr<Pipeline> Pipe;
    Ptr<VertexBuffer> Vertices;
    Ptr<IndexBuffer> Indices;
    uint32_t StartVertex{}, VertexCount{}, FirstIndex{}, IndexCount{};

    struct UniformValue
    {
        uint16_t Id = bgfx::kInvalidHandle;
        Ptr<Uniform> Parameter;
        float Inline[16]{};
        std::vector<float> Heap;
        uint32_t FloatCount{};

        float* Prepare(size_t N)
        {
            FloatCount = static_cast<uint32_t>(N);
            if (N <= 16)
                return Inline;
            if (Heap.size() < N)
                Heap.resize(N);
            return Heap.data();
        }

        const float* Data() const noexcept
        {
            return FloatCount <= 16 ? Inline : Heap.data();
        }
    };

    struct TextureSlot
    {
        Ptr<Uniform> Parameter;
        Ptr<Texture> Tex;
    };

    std::vector<UniformValue> Uniforms;
    std::array<TextureSlot, 16> Textures{};
    uint16_t TextureMask{};
    std::optional<std::array<uint16_t, 4>> Scissor;

    UniformValue& UniformSlot(const Ptr<Uniform>& U)
    {
        for (auto& Entry : Uniforms)
            if (Entry.Id == U->Id)
            {
                Entry.Parameter = U;
                return Entry;
            }
        auto& Entry = Uniforms.emplace_back();
        Entry.Id = U->Id;
        Entry.Parameter = U;
        return Entry;
    }

    void Reset() noexcept
    {
        Model.reset();
        Pipe.reset();
        Vertices.reset();
        Indices.reset();
        StartVertex = VertexCount = FirstIndex = IndexCount = 0;
        Uniforms.clear();
        uint16_t Mask = TextureMask;
        while (Mask)
        {
            unsigned Stage = static_cast<unsigned>(std::countr_zero(Mask));
            Textures[Stage].Parameter.reset();
            Textures[Stage].Tex.reset();
            Mask &= static_cast<uint16_t>(Mask - 1);
        }
        TextureMask = 0;
        Scissor.reset();
    }
};
struct TextRenderer;

// 渲染设备核心状态：管理 bgfx 上下文、活跃窗口 swapchain、当前帧/Pass 状态及全部托管 GPU 资源。
struct Device
{
    Ptr<TextRenderer> Text;
    bool HasViewTransform{};
    uint16_t ViewWidth{}, ViewHeight{};
    static constexpr auto Name = "Device";
    std::list<Resource*> Resources;
    bool Open{}, FrameOpen{}, PassOpen{};
    uint32_t NextView{}, ResetFlags{};
    bgfx::ViewId View{};
    bgfx::SwapChain Swap;
    Value Window;
    GetWindowSurfaceV1 Query{};
    Ptr<Target> ActiveTarget;
    Bindings Bound;

    ~Device()
    {
        Close();
    }

    void Close();

    void Require() const
    {
        Check(Open, "render device is closed");
    }

    void Pass() const
    {
        Require();
        Check(PassOpen, "expected active render pass");
    }

    void Own(const Resource& R) const
    {
        Require();
        Check(R.Owner == this, "disposed or foreign render resource");
    }
};

// 接管新建的 bgfx 句柄并登记到 Device 资源链表，同时绑定类型安全的销毁回调。
template <class H> void Resource::Adopt(Device& D, H Handle)
{
    Check(bgfx::isValid(Handle), "bgfx resource creation failed");
    try
    {
        Position = D.Resources.insert(D.Resources.begin(), this);
    }
    catch (...)
    {
        bgfx::destroy(Handle);
        throw;
    }
    Owner = &D;
    Id = Handle.idx;
    Destroy = [](uint16_t I)
    {
        bgfx::destroy(H{I});
    };
}

inline void Resource::Dispose()
{
    if (!Owner)
        return;
    Destroy(Id);
    Owner->Resources.erase(Position);
    Owner = nullptr;
    Id = bgfx::kInvalidHandle;
}

inline Ptr<Device> DeviceArg(Frame& F)
{
    auto D = Get<Device>(F, F.Argument(0));
    D->Require();
    return D;
}

void ExportDevice(NativeRegistry&);
GetWindowSurfaceV1 ResolveWindowSurface(const Value&);
WindowSurfaceV1 QueryWindowSurface(GetWindowSurfaceV1, const Value&);
uint32_t ParseColor(const Value&);
void ExportText(Class<Device>&);
void DrawTextWithArgs(Device&, Frame&);
void SubmitQuadMesh(Device&, bgfx::TextureHandle, const void* Vertices, uint32_t VertexCount, const uint16_t* Indices,
                    uint32_t IndexCount);
void PruneText(Device&);
void ExportCanvas2D(NativeRegistry&);
void ExportDraw(Class<Device>&);
void ExportBuffers(NativeRegistry&);
#if defined(_WIN32) || defined(FEATHER_HLSL_COMPILER)
std::pair<std::string, std::string> CompileHlsl(const std::string& Vertex, const std::string& Fragment);
#endif
void ExportPipeline(NativeRegistry&);
void ExportImage(NativeRegistry&);
void ExportFont(NativeRegistry&);
void ExportMesh(NativeRegistry&);
bgfx::Attrib::Enum VertexSemantic(const std::string&);
Value MakeLayout(Frame&, const Value&);
void ExportTextures(NativeRegistry&);
} // namespace Feather::Render
