// 实现渲染 Pass 内的状态绑定与绘制提交（变换矩阵、视口/裁剪、管线、缓冲、Uniform、纹理、普通与实例化绘制）。
#include "Render.hpp"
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
    for (auto& [Id, Value] : B.Uniforms)
        D.Own(*Value.Parameter);
    for (auto& [Stage, Pair] : B.Textures)
    {
        D.Own(*Pair.first);
        D.Own(Pair.second->Handle());
        Check(!D.ActiveTarget || ((!D.ActiveTarget->Color || Pair.second->Storage != D.ActiveTarget->Color->Storage) &&
                                  (!D.ActiveTarget->Depth || Pair.second->Storage != D.ActiveTarget->Depth->Storage)),
              "cannot sample an active framebuffer attachment");
    }
}

// 将 Device::Bound 中暂存的全部绘制状态写入 bgfx 并向当前 View 提交 Draw Call。
void Submit(Device& D)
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
    for (auto& [Id, Value] : B.Uniforms)
        bgfx::setUniform({Id}, Value.Data.data(), Value.Parameter->Count);
    for (auto& [Stage, Pair] : B.Textures)
        bgfx::setTexture(Stage, {Pair.first->Id}, bgfx::TextureHandle{Pair.second->Storage->Id});
    if (B.Scissor)
    {
        auto [X, Y, W, H] = *B.Scissor;
        bgfx::setScissor(X, Y, W, H);
    }
    bgfx::submit(D.View, {B.Pipe->Program->Id});
}

using Matrix = std::array<float, 16>;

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
} // namespace

// 向 Device 类注册渲染 Pass 内的变换、视口、裁剪、资源绑定及 Draw / DrawInstanced 方法。
void ExportDraw(Class<Device>& C)
{
    Method(C, "SetTransform", {T::Void, {{"model", T::Dynamic, Value{}}}},
           [](Device& D, Frame& F)
           {
               D.Pass();
               auto Model = ReadMatrix(F, F.ArgumentOrDefault(0));
               D.Pass(); // 脚本侧 ToArray() 回调可能已关闭当前 Pass 或设备。
               D.Bound.Model = Model;
           });
    Method(C, "SetViewTransform", {T::Void, {{"view", T::Dynamic, Value{}}, {"projection", T::Dynamic, Value{}}}},
           [](Device& D, Frame& F)
           {
               D.Pass();
               auto View = ReadMatrix(F, F.ArgumentOrDefault(0));
               auto Projection = ReadMatrix(F, F.ArgumentOrDefault(1));
               D.Pass(); // 脚本侧 ToArray() 回调可能已关闭当前 Pass 或设备。
               bgfx::setViewTransform(D.View, View ? View->data() : nullptr, Projection ? Projection->data() : nullptr);
               D.HasViewTransform = true;
           });
    Method(C, "SetViewport",
           {T::Void, {{"x", T::Number}, {"y", T::Number}, {"width", T::Number}, {"height", T::Number}}},
           [](Device& D, Frame& F)
           {
               D.Pass();
               auto X = ViewOffset(F.Argument(0)), Y = ViewOffset(F.Argument(1));
               auto W = Dimension(F.Argument(2)), H = Dimension(F.Argument(3));
               bgfx::setViewRect(D.View, X, Y, W, H);
               D.ViewWidth = W;
               D.ViewHeight = H;
           });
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
        });
    Method(C, "SetPipeline", {T::Void, {{"pipeline", Key<Pipeline>().Id}}},
           [](Device& D, Frame& F)
           {
               D.Pass();
               auto P = Get<Pipeline>(F, F.Argument(0));
               D.Own(*P->Program);
               D.Bound.Pipe = P;
           });
    Method(C, "SetVertexBuffer",
           {T::Void,
            {{"vb", Key<VertexBuffer>().Id},
             {"startVertex", T::Number, Value::Number(0)},
             {"vertexCount", T::Number, Value::Number(-1)}}},
           [](Device& D, Frame& F) { BindBuffer(D, F, D.Bound.Vertices, D.Bound.StartVertex, D.Bound.VertexCount); });
    Method(C, "SetIndexBuffer",
           {T::Void,
            {{"ib", Key<IndexBuffer>().Id},
             {"firstIndex", T::Number, Value::Number(0)},
             {"indexCount", T::Number, Value::Number(-1)}}},
           [](Device& D, Frame& F) { BindBuffer(D, F, D.Bound.Indices, D.Bound.FirstIndex, D.Bound.IndexCount); });
    Method(C, "SetUniform", {T::Void, {{"uniform", Key<Uniform>().Id}, {"data", T::Dynamic}}},
           [](Device& D, Frame& F)
           {
               D.Pass();
               auto U = Get<Uniform>(F, F.Argument(0));
               D.Own(*U);
               Check(U->Components != 0, "samplers require SetTexture");
               size_t N = U->Components * U->Count;
               std::vector<float> Values(N);
               auto& V = F.Argument(1);
               if (auto* Bytes = ByteBufferData(V))
               {
                   Check(Bytes->size() == N * sizeof(float), "incorrect uniform byte length");
                   std::memcpy(Values.data(), Bytes->data(), Bytes->size());
               }
               else
               {
                   auto& A = Array(V);
                   Check(A.GetArrayLength() == N, "incorrect uniform element count");
                   for (size_t I = 0; I < N; ++I)
                       Values[I] = static_cast<float>(A.GetArrayElement(I).AsNumber());
               }
               D.Bound.Uniforms[U->Id] = {U, std::move(Values)};
           });
    Method(C, "SetTexture",
           {T::Void, {{"stage", T::Number}, {"uniform", Key<Uniform>().Id}, {"texture", Key<Texture>().Id}}},
           [](Device& D, Frame& F)
           {
               D.Pass();
               auto U = Get<Uniform>(F, F.Argument(1));
               auto P = Get<Texture>(F, F.Argument(2));
               D.Own(*U);
               D.Own(P->Handle());
               Check(U->Components == 0, "expected Sampler uniform");
               auto Stage = UInt(F.Argument(0), 0, bgfx::getCaps()->limits.maxTextureSamplers - 1);
               D.Bound.Textures[uint8_t(Stage)] = {U, P};
           });
    Method(C, "Draw", {T::Void, {}},
           [](Device& D, Frame&)
           {
               ValidateDraw(D);
               Submit(D);
           });
    Method(C, "DrawInstanced",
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
           });
}
} // namespace Feather::Render
