// 实现渲染 Pass 内的状态绑定与绘制提交（变换矩阵、视口/裁剪、管线、缓冲、Uniform、纹理、普通与实例化绘制）。
#include "Render.hpp"
#include <bit>
#include <cstring>

namespace Feather::Render
{
namespace
{
template <class S> void BindBuffer(Device& D, Frame& F, Ptr<S>& Slot, uint32_t& Start, uint32_t& Count)
{
    D.Pass();
    auto P = Get<S>(F, F.Argument(0));
    D.Own(*P);
    auto Offset = UInt(F.ArgumentOrDefault(1), 0, P->Count);
    auto& Length = F.ArgumentOrDefault(2);
    auto N = Length.AsNumber() == -1 ? P->Count - Offset : UInt(Length, 0, P->Count - Offset);
    Slot = P;
    Start = Offset;
    Count = N;
}

// 绘制前校验 Pass 状态、资源归属，并禁止采样当前渲染目标正在写入的颜色/深度附件（读写冲突）。
void ValidateDraw(Device& D)
{
    D.Pass();
    if (D.ActiveTarget)
        D.Own(*D.ActiveTarget);
    auto& B = D.Bound;
    Check(B.Pipe && B.Vertices, "draw requires pipeline and vertex buffer");
    D.Own(*B.Pipe->Program);
    D.Own(*B.Vertices);
    if (B.Indices)
        D.Own(*B.Indices);
    for (auto& Entry : B.Uniforms)
        D.Own(*Entry.Parameter);
    uint16_t Mask = B.TextureMask;
    while (Mask)
    {
        unsigned Stage = static_cast<unsigned>(std::countr_zero(Mask));
        auto& Slot = B.Textures[Stage];
        D.Own(*Slot.Parameter);
        D.Own(Slot.Tex->Handle());
        Check(!D.ActiveTarget || ((!D.ActiveTarget->Color || Slot.Tex->Storage != D.ActiveTarget->Color->Storage) &&
                                  (!D.ActiveTarget->Depth || Slot.Tex->Storage != D.ActiveTarget->Depth->Storage)),
              "cannot sample an active framebuffer attachment");
        Mask &= static_cast<uint16_t>(Mask - 1);
    }
}

bool ValidateDrawNoexcept(const Device& D) noexcept
{
    if (!D.Open || !D.PassOpen)
        return false;
    if (D.ActiveTarget && D.ActiveTarget->Owner != &D)
        return false;
    const auto& B = D.Bound;
    if (!B.Pipe || !B.Vertices)
        return false;
    if (!B.Pipe->Program || B.Pipe->Program->Owner != &D || B.Vertices->Owner != &D)
        return false;
    if (B.Indices && B.Indices->Owner != &D)
        return false;
    for (const auto& Entry : B.Uniforms)
        if (!Entry.Parameter || Entry.Parameter->Owner != &D)
            return false;
    uint16_t Mask = B.TextureMask;
    while (Mask)
    {
        unsigned Stage = static_cast<unsigned>(std::countr_zero(Mask));
        const auto& Slot = B.Textures[Stage];
        if (!Slot.Parameter || Slot.Parameter->Owner != &D || !Slot.Tex || !Slot.Tex->Storage ||
            Slot.Tex->Storage->Owner != &D)
            return false;
        if (D.ActiveTarget &&
            ((D.ActiveTarget->Color && Slot.Tex->Storage == D.ActiveTarget->Color->Storage) ||
             (D.ActiveTarget->Depth && Slot.Tex->Storage == D.ActiveTarget->Depth->Storage)))
            return false;
        Mask &= static_cast<uint16_t>(Mask - 1);
    }
    return true;
}

// 将 Device::Bound 中暂存的全部绘制状态写入 bgfx 并向当前 View 提交 Draw Call。
void Submit(Device& D) noexcept
{
    auto& B = D.Bound;
    if (B.Model)
        bgfx::setTransform(B.Model->data());
    bgfx::setState(B.Pipe->State);
    if (B.Vertices->Dynamic)
        bgfx::setVertexBuffer(0, bgfx::DynamicVertexBufferHandle{B.Vertices->Id}, B.StartVertex, B.VertexCount);
    else
        bgfx::setVertexBuffer(0, bgfx::VertexBufferHandle{B.Vertices->Id}, B.StartVertex, B.VertexCount);
    if (B.Indices)
    {
        if (B.Indices->Dynamic)
            bgfx::setIndexBuffer(bgfx::DynamicIndexBufferHandle{B.Indices->Id}, B.FirstIndex, B.IndexCount);
        else
            bgfx::setIndexBuffer(bgfx::IndexBufferHandle{B.Indices->Id}, B.FirstIndex, B.IndexCount);
    }
    for (const auto& Entry : B.Uniforms)
        bgfx::setUniform({Entry.Id}, Entry.Data(), Entry.Parameter->Count);
    uint16_t Mask = B.TextureMask;
    while (Mask)
    {
        unsigned Stage = static_cast<unsigned>(std::countr_zero(Mask));
        const auto& Slot = B.Textures[Stage];
        bgfx::setTexture(uint8_t(Stage), {Slot.Parameter->Id}, bgfx::TextureHandle{Slot.Tex->Storage->Id});
        Mask &= static_cast<uint16_t>(Mask - 1);
    }
    if (B.Scissor)
    {
        auto [X, Y, W, H] = *B.Scissor;
        bgfx::setScissor(X, Y, W, H);
    }
    bgfx::submit(D.View, {B.Pipe->Program->Id});
}

using Matrix = std::array<float, 16>;

bool FastReadMatrix(VmValue V, std::optional<Matrix>& Out) noexcept
{
    if (V.IsNull())
    {
        Out.reset();
        return true;
    }
    Matrix M;
    if (V.IsNativeObject())
    {
        auto* Buf = V.NativeBox()->Buffer;
        if (!Buf || Buf->Size != sizeof(M))
            return false;
        std::memcpy(M.data(), Buf->Data, sizeof(M));
    }
    else if (V.IsScriptObject() && V.AsScriptObject()->IsArray())
    {
        auto* A = V.AsScriptObject();
        if (A->GetArrayLength() != 16)
            return false;
        for (size_t I = 0; I < 16; ++I)
        {
            VmValue Elem = A->GetArrayVmValue(I);
            if (!Elem.IsNumeric())
                return false;
            M[I] = static_cast<float>(Elem.NumericValue());
        }
    }
    else
        return false;
    for (float E : M)
        if (!std::isfinite(E))
            return false;
    Out = M;
    return true;
}

// 读取 4x4 浮点矩阵：支持 null、64 字节 ByteBuffer、16 元素数组，或实现 ToArray() 的脚本/原生对象。
std::optional<Matrix> ReadMatrix(Frame& F, Value V)
{
    if (Null(V))
        return {};
    if (V.IsScriptObject() && !V.AsScriptObject()->IsArray())
    {
        auto* Obj = V.AsScriptObject();
        auto Name = Value::String("ToArray");
        if (auto Fn = Obj->GetRaw(Name))
        {
            V = F.Machine().Call(*Fn);
        }
        else
        {
            auto* Owner = Obj->GetClassModule();
            Check(Owner != nullptr, "expected ToArray method");
            const auto& Methods = Owner->Classes.at(Obj->GetClassIndex()).Methods;
            auto It = Methods.find("ToArray");
            Check(It != Methods.end(), "expected ToArray method");
            V = F.Machine().Call(F.Machine().GetFunctionConstant(*Owner, It->second), {V});
        }
    }
    else if (V.GetType() == ValueType::Object && !V.IsScriptObject() && !ByteBufferData(V))
    {
        auto* Type = V.AsNativeObject()->GetInstanceClass();
        Check(Type && Type->GetMethods().contains("ToArray"), "expected matrix or ToArray()");
        V = Type->GetMethods().at("ToArray").Call(F.Machine(), V, {});
    }
    Matrix M;
    if (auto* Data = ByteBufferData(V))
    {
        Check(Data->size() == sizeof M, "expected 64 matrix bytes");
        std::memcpy(M.data(), Data->data(), sizeof M);
    }
    else
    {
        auto& A = Array(V);
        Check(A.GetArrayLength() == M.size(), "expected 16 matrix elements");
        for (size_t I = 0; I < M.size(); ++I)
            M[I] = static_cast<float>(A.GetArrayElement(I).AsNumber());
    }
    for (auto Element : M)
        Check(std::isfinite(Element), "expected finite float32 matrix elements");
    return M;
}

int16_t ViewOffset(const Value& V)
{
    auto N = V.AsNumber();
    Check(N >= INT16_MIN && N <= INT16_MAX && std::trunc(N) == N, "invalid viewport origin");
    return static_cast<int16_t>(N);
}

// --- RawNativeEntry 快速通道（免帧、免退优化、零额外堆分配）---

bool RawSetTransform(Vm&, const VmValue* Args, size_t Count, VmValue& Out) noexcept
{
    if (Count < 1 || Count > 2)
        return false;
    auto* DP = FastPtr<Device>(Args[0]);
    if (!DP || !*DP || !(*DP)->Open || !(*DP)->PassOpen)
        return false;
    std::optional<Matrix> Model;
    if (Count == 2 && !FastReadMatrix(Args[1], Model))
        return false;
    (*DP)->Bound.Model = Model;
    Out = VmValue::Null();
    return true;
}

bool RawSetViewTransform(Vm&, const VmValue* Args, size_t Count, VmValue& Out) noexcept
{
    if (Count < 1 || Count > 3)
        return false;
    auto* DP = FastPtr<Device>(Args[0]);
    if (!DP || !*DP || !(*DP)->Open || !(*DP)->PassOpen)
        return false;
    std::optional<Matrix> View, Projection;
    if (Count >= 2 && !FastReadMatrix(Args[1], View))
        return false;
    if (Count >= 3 && !FastReadMatrix(Args[2], Projection))
        return false;
    bgfx::setViewTransform((*DP)->View, View ? View->data() : nullptr, Projection ? Projection->data() : nullptr);
    (*DP)->HasViewTransform = true;
    Out = VmValue::Null();
    return true;
}

bool RawSetPipeline(Vm&, const VmValue* Args, size_t Count, VmValue& Out) noexcept
{
    if (Count != 2)
        return false;
    auto* DP = FastPtr<Device>(Args[0]);
    auto* PP = FastPtr<Pipeline>(Args[1]);
    if (!DP || !*DP || !(*DP)->Open || !(*DP)->PassOpen || !PP || !*PP || !(*PP)->Program ||
        (*PP)->Program->Owner != DP->get())
        return false;
    (*DP)->Bound.Pipe = *PP;
    Out = VmValue::Null();
    return true;
}

template <class S>
bool RawBindBuffer(const VmValue* Args, size_t Count, Ptr<S> Bindings::*Slot, uint32_t Bindings::*Start,
                   uint32_t Bindings::*Len, VmValue& Out) noexcept
{
    if (Count < 2 || Count > 4)
        return false;
    auto* DP = FastPtr<Device>(Args[0]);
    auto* BP = FastPtr<S>(Args[1]);
    if (!DP || !*DP || !(*DP)->Open || !(*DP)->PassOpen || !BP || !*BP || (*BP)->Owner != DP->get())
        return false;
    uint32_t Offset = 0;
    if (Count >= 3)
    {
        if (!Args[2].IsNumeric())
            return false;
        double D = Args[2].NumericValue();
        if (!(D >= 0 && D <= (*BP)->Count && D == std::trunc(D)))
            return false;
        Offset = static_cast<uint32_t>(D);
    }
    uint32_t N = (*BP)->Count - Offset;
    if (Count >= 4)
    {
        if (!Args[3].IsNumeric())
            return false;
        double D = Args[3].NumericValue();
        if (D != -1.0)
        {
            if (!(D >= 0 && D <= (*BP)->Count - Offset && D == std::trunc(D)))
                return false;
            N = static_cast<uint32_t>(D);
        }
    }
    auto& B = (*DP)->Bound;
    B.*Slot = *BP;
    B.*Start = Offset;
    B.*Len = N;
    Out = VmValue::Null();
    return true;
}

bool RawSetVertexBuffer(Vm&, const VmValue* Args, size_t Count, VmValue& Out) noexcept
{
    return RawBindBuffer<VertexBuffer>(Args, Count, &Bindings::Vertices, &Bindings::StartVertex, &Bindings::VertexCount,
                                       Out);
}

bool RawSetIndexBuffer(Vm&, const VmValue* Args, size_t Count, VmValue& Out) noexcept
{
    return RawBindBuffer<IndexBuffer>(Args, Count, &Bindings::Indices, &Bindings::FirstIndex, &Bindings::IndexCount,
                                      Out);
}

bool RawSetUniform(Vm&, const VmValue* Args, size_t Count, VmValue& Out) noexcept
{
    if (Count != 3)
        return false;
    auto* DP = FastPtr<Device>(Args[0]);
    auto* UP = FastPtr<Uniform>(Args[1]);
    if (!DP || !*DP || !(*DP)->Open || !(*DP)->PassOpen || !UP || !*UP || (*UP)->Owner != DP->get() ||
        (*UP)->Components == 0)
        return false;
    const size_t N = size_t((*UP)->Components) * (*UP)->Count;
    const VmValue V = Args[2];
    if (V.IsNativeObject())
    {
        auto* Buf = V.NativeBox()->Buffer;
        if (!Buf || Buf->Size != N * sizeof(float))
            return false;
        auto& Slot = (*DP)->Bound.UniformSlot(*UP);
        float* Dst = Slot.Prepare(N);
        std::memcpy(Dst, Buf->Data, Buf->Size);
        Out = VmValue::Null();
        return true;
    }
    if (V.IsScriptObject() && V.AsScriptObject()->IsArray())
    {
        auto* A = V.AsScriptObject();
        if (A->GetArrayLength() != N)
            return false;
        auto& Slot = (*DP)->Bound.UniformSlot(*UP);
        float* Dst = Slot.Prepare(N);
        for (size_t I = 0; I < N; ++I)
        {
            VmValue Elem = A->GetArrayVmValue(I);
            if (!Elem.IsNumeric())
                return false;
            Dst[I] = static_cast<float>(Elem.NumericValue());
        }
        Out = VmValue::Null();
        return true;
    }
    return false;
}

bool RawSetUniform4(Vm&, const VmValue* Args, size_t Count, VmValue& Out) noexcept
{
    if (Count != 6)
        return false;
    auto* DP = FastPtr<Device>(Args[0]);
    auto* UP = FastPtr<Uniform>(Args[1]);
    if (!DP || !*DP || !(*DP)->Open || !(*DP)->PassOpen || !UP || !*UP || (*UP)->Owner != DP->get() ||
        (*UP)->Components != 4 || (*UP)->Count != 1)
        return false;
    if (!Args[2].IsNumeric() || !Args[3].IsNumeric() || !Args[4].IsNumeric() || !Args[5].IsNumeric())
        return false;
    auto& Slot = (*DP)->Bound.UniformSlot(*UP);
    float* Dst = Slot.Prepare(4);
    Dst[0] = static_cast<float>(Args[2].NumericValue());
    Dst[1] = static_cast<float>(Args[3].NumericValue());
    Dst[2] = static_cast<float>(Args[4].NumericValue());
    Dst[3] = static_cast<float>(Args[5].NumericValue());
    Out = VmValue::Null();
    return true;
}

bool RawSetTexture(Vm&, const VmValue* Args, size_t Count, VmValue& Out) noexcept
{
    if (Count != 4 || !Args[1].IsNumeric())
        return false;
    auto* DP = FastPtr<Device>(Args[0]);
    auto* UP = FastPtr<Uniform>(Args[2]);
    auto* TP = FastPtr<Texture>(Args[3]);
    if (!DP || !*DP || !(*DP)->Open || !(*DP)->PassOpen || !UP || !*UP || (*UP)->Owner != DP->get() ||
        (*UP)->Components != 0 || !TP || !*TP || !(*TP)->Storage || (*TP)->Storage->Owner != DP->get())
        return false;
    double StageNum = Args[1].NumericValue();
    uint32_t MaxStage = std::min<uint32_t>(15u, bgfx::getCaps()->limits.maxTextureSamplers - 1);
    if (!(StageNum >= 0 && StageNum <= MaxStage && StageNum == std::trunc(StageNum)))
        return false;
    uint8_t Stage = static_cast<uint8_t>(StageNum);
    auto& B = (*DP)->Bound;
    B.Textures[Stage] = {*UP, *TP};
    B.TextureMask |= static_cast<uint16_t>(1u << Stage);
    Out = VmValue::Null();
    return true;
}

bool RawDraw(Vm&, const VmValue* Args, size_t Count, VmValue& Out) noexcept
{
    if (Count != 1)
        return false;
    auto* DP = FastPtr<Device>(Args[0]);
    if (!DP || !*DP || !ValidateDrawNoexcept(**DP))
        return false;
    Submit(**DP);
    Out = VmValue::Null();
    return true;
}
} // namespace

// 向 Device 类注册渲染 Pass 内的变换、视口、裁剪、资源绑定及 Draw / DrawInstanced 方法。
void ExportDraw(Class<Device>& C)
{
    Method(
        C, "SetTransform", {T::Void, {{"model", T::Dynamic, Value{}}}},
        [](Device& D, Frame& F)
        {
            D.Pass();
            auto Model = ReadMatrix(F, F.ArgumentOrDefault(0));
            D.Pass(); // 脚本侧 ToArray() 回调可能已关闭当前 Pass 或设备。
            D.Bound.Model = Model;
        },
        NativeCallMode::Framed, &RawSetTransform);
    Method(
        C, "SetViewTransform", {T::Void, {{"view", T::Dynamic, Value{}}, {"projection", T::Dynamic, Value{}}}},
        [](Device& D, Frame& F)
        {
            D.Pass();
            auto View = ReadMatrix(F, F.ArgumentOrDefault(0));
            auto Projection = ReadMatrix(F, F.ArgumentOrDefault(1));
            D.Pass(); // 脚本侧 ToArray() 回调可能已关闭当前 Pass 或设备。
            bgfx::setViewTransform(D.View, View ? View->data() : nullptr, Projection ? Projection->data() : nullptr);
            D.HasViewTransform = true;
        },
        NativeCallMode::Framed, &RawSetViewTransform);
    Method(
        C, "SetViewport",
        {T::Void, {{"x", T::Number}, {"y", T::Number}, {"width", T::Number}, {"height", T::Number}}},
        [](Device& D, Frame& F)
        {
            D.Pass();
            auto X = ViewOffset(F.Argument(0)), Y = ViewOffset(F.Argument(1));
            auto W = Dimension(F.Argument(2)), H = Dimension(F.Argument(3));
            bgfx::setViewRect(D.View, X, Y, W, H);
            D.ViewWidth = W;
            D.ViewHeight = H;
        },
        NativeCallMode::Replayable);
    Method(
        C, "SetScissor",
        {T::Void,
         {{"x", T::Dynamic}, {"y", T::Number, Value{}}, {"width", T::Number, Value{}}, {"height", T::Number, Value{}}}},
        [](Device& D, Frame& F)
        {
            D.Pass();
            if (Null(F.Argument(0)))
            {
                Check(F.Arguments().size() == 1, "expected null or a rectangle");
                D.Bound.Scissor.reset();
            }
            else
            {
                std::array<uint16_t, 4> Rect;
                for (unsigned I = 0; I < 4; ++I)
                    Rect[I] = uint16_t(UInt(F.Argument(I), 0, UINT16_MAX));
                D.Bound.Scissor = Rect;
            }
        },
        NativeCallMode::Replayable);
    Method(
        C, "SetPipeline", {T::Void, {{"pipeline", Key<Pipeline>().Id}}},
        [](Device& D, Frame& F)
        {
            D.Pass();
            auto P = Get<Pipeline>(F, F.Argument(0));
            D.Own(*P->Program);
            D.Bound.Pipe = P;
        },
        NativeCallMode::Replayable, &RawSetPipeline);
    Method(
        C, "SetVertexBuffer",
        {T::Void,
         {{"vb", Key<VertexBuffer>().Id},
          {"startVertex", T::Number, Value::Number(0)},
          {"vertexCount", T::Number, Value::Number(-1)}}},
        [](Device& D, Frame& F) { BindBuffer(D, F, D.Bound.Vertices, D.Bound.StartVertex, D.Bound.VertexCount); },
        NativeCallMode::Replayable, &RawSetVertexBuffer);
    Method(
        C, "SetIndexBuffer",
        {T::Void,
         {{"ib", Key<IndexBuffer>().Id},
          {"firstIndex", T::Number, Value::Number(0)},
          {"indexCount", T::Number, Value::Number(-1)}}},
        [](Device& D, Frame& F) { BindBuffer(D, F, D.Bound.Indices, D.Bound.FirstIndex, D.Bound.IndexCount); },
        NativeCallMode::Replayable, &RawSetIndexBuffer);
    Method(
        C, "SetUniform", {T::Void, {{"uniform", Key<Uniform>().Id}, {"data", T::Dynamic}}},
        [](Device& D, Frame& F)
        {
            D.Pass();
            auto U = Get<Uniform>(F, F.Argument(0));
            D.Own(*U);
            Check(U->Components != 0, "samplers require SetTexture");
            size_t N = size_t(U->Components) * U->Count;
            auto& Slot = D.Bound.UniformSlot(U);
            float* Dst = Slot.Prepare(N);
            auto& V = F.Argument(1);
            if (auto* Bytes = ByteBufferData(V))
            {
                Check(Bytes->size() == N * sizeof(float), "incorrect uniform byte length");
                std::memcpy(Dst, Bytes->data(), Bytes->size());
            }
            else
            {
                auto& A = Array(V);
                Check(A.GetArrayLength() == N, "incorrect uniform element count");
                for (size_t I = 0; I < N; ++I)
                    Dst[I] = static_cast<float>(A.GetArrayElement(I).AsNumber());
            }
        },
        NativeCallMode::Replayable, &RawSetUniform);
    Method(
        C, "SetUniform4",
        {T::Void,
         {{"uniform", Key<Uniform>().Id}, {"x", T::Number}, {"y", T::Number}, {"z", T::Number}, {"w", T::Number}}},
        [](Device& D, Frame& F)
        {
            D.Pass();
            auto U = Get<Uniform>(F, F.Argument(0));
            D.Own(*U);
            Check(U->Components == 4 && U->Count == 1, "expected single Vec4 uniform");
            auto& Slot = D.Bound.UniformSlot(U);
            float* Dst = Slot.Prepare(4);
            Dst[0] = static_cast<float>(F.Argument(1).AsNumber());
            Dst[1] = static_cast<float>(F.Argument(2).AsNumber());
            Dst[2] = static_cast<float>(F.Argument(3).AsNumber());
            Dst[3] = static_cast<float>(F.Argument(4).AsNumber());
        },
        NativeCallMode::Replayable, &RawSetUniform4);
    Method(
        C, "SetTexture",
        {T::Void, {{"stage", T::Number}, {"uniform", Key<Uniform>().Id}, {"texture", Key<Texture>().Id}}},
        [](Device& D, Frame& F)
        {
            D.Pass();
            auto U = Get<Uniform>(F, F.Argument(1));
            auto P = Get<Texture>(F, F.Argument(2));
            D.Own(*U);
            D.Own(P->Handle());
            Check(U->Components == 0, "expected Sampler uniform");
            auto Stage = UInt(F.Argument(0), 0, std::min<uint32_t>(15u, bgfx::getCaps()->limits.maxTextureSamplers - 1));
            D.Bound.Textures[Stage] = {U, P};
            D.Bound.TextureMask |= static_cast<uint16_t>(1u << Stage);
        },
        NativeCallMode::Replayable, &RawSetTexture);
    Method(
        C, "Draw", {T::Void, {}},
        [](Device& D, Frame&)
        {
            ValidateDraw(D);
            Submit(D);
        },
        NativeCallMode::Replayable, &RawDraw);
    Method(
        C, "DrawInstanced",
        {T::Void, {{"instanceCount", T::Number}, {"stride", T::Number}, {"instanceBytes", T::Buffer}}},
        [](Device& D, Frame& F)
        {
            ValidateDraw(D);
            auto Count = UInt(F.Argument(0), 1);
            auto Stride = Dimension(F.Argument(1));
            Check(Stride % 16 == 0 && Stride / 16u <= bgfx::getCaps()->limits.maxInstanceData,
                  "invalid instance stride");
            auto& Data = Bytes(F.Argument(2));
            Check(Data.size() == uint64_t(Count) * Stride, "incorrect instance byte length");
            Check(bgfx::getAvailInstanceDataBuffer(Count, Stride) == Count,
                  "insufficient transient instance buffer");
            bgfx::InstanceDataBuffer Instances;
            bgfx::allocInstanceDataBuffer(&Instances, Count, Stride);
            std::memcpy(Instances.data, Data.data(), Data.size());
            bgfx::setInstanceDataBuffer(&Instances);
            Submit(D);
        },
        NativeCallMode::Replayable);
}
} // namespace Feather::Render
