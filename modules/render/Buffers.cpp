// 实现顶点布局（VertexLayout）、顶点缓冲（VertexBuffer）与索引缓冲（IndexBuffer）的创建、动态更新与脚本绑定。
#include "Render.hpp"

namespace Feather::Render
{
// 将脚本侧顶点属性语义名映射为 bgfx::Attrib::Enum。
bgfx::Attrib::Enum VertexSemantic(const std::string& Name)
{
    using A = bgfx::Attrib;
    return Choice<A::Enum>(Name, {{"Position", A::Position},
                                  {"Normal", A::Normal},
                                  {"Tangent", A::Tangent},
                                  {"Bitangent", A::Bitangent},
                                  {"Color0", A::Color0},
                                  {"Color1", A::Color1},
                                  {"Color2", A::Color2},
                                  {"Color3", A::Color3},
                                  {"Indices", A::Indices},
                                  {"Weight", A::Weight},
                                  {"TexCoord0", A::TexCoord0},
                                  {"TexCoord1", A::TexCoord1},
                                  {"TexCoord2", A::TexCoord2},
                                  {"TexCoord3", A::TexCoord3},
                                  {"TexCoord4", A::TexCoord4},
                                  {"TexCoord5", A::TexCoord5},
                                  {"TexCoord6", A::TexCoord6},
                                  {"TexCoord7", A::TexCoord7}});
}

// 从属性描述数组构建 bgfx::VertexLayout，校验语义唯一性与元素数量。
Value MakeLayout(Frame& F, const Value& Attributes)
{
    auto& Items = Array(Attributes);
    auto L = std::make_shared<Layout>();
    using A = bgfx::Attrib;
    using B = bgfx::AttribType;
    Check(Items.GetArrayLength() && Items.GetArrayLength() <= A::Count, "invalid vertex attribute count");
    L->Data.begin();
    for (size_t I = 0; I < Items.GetArrayLength(); ++I)
    {
        auto Item = Items.GetArrayElement(I);
        auto Semantic = VertexSemantic(Required(Item, "Semantic").AsString());
        auto Type = Choice<B::Enum>(Required(Item, "Type").AsString(),
                                    {{"Float", B::Float}, {"Uint8", B::Uint8}, {"Int16", B::Int16}, {"Half", B::Half}});
        Check(!L->Data.has(Semantic), "duplicate vertex semantic");
        L->Data.add(Semantic, uint8_t(UInt(Required(Item, "Count"), 1, 4)), Type, Flag(Item, "Normalized"),
                    Flag(Item, "AsInt"));
        ++L->Attributes;
    }
    L->Data.end();
    return Wrap(F, L);
}

namespace
{
void Size(Buffer& B, uint32_t Length, uint32_t Stride)
{
    Check(Length && Length % Stride == 0, "byte length must be a positive multiple of stride");
    B.Length = Length;
    B.Stride = Stride;
    B.Count = Length / Stride;
}

// 创建静态或动态顶点缓冲；传入数字大小时仅允许创建动态空缓冲。
Value CreateVertex(Frame& F)
{
    auto D = DeviceArg(F);
    auto L = Get<Layout>(F, F.Argument(1));
    auto B = std::make_shared<VertexBuffer>();
    B->Dynamic = F.ArgumentOrDefault(3).AsBool();
    auto& Data = F.Argument(2);
    if (Data.IsNumeric())
    {
        Check(B->Dynamic, "empty allocation requires a dynamic vertex buffer");
        Size(*B, UInt(Data, 1), L->Data.getStride());
        B->Adopt(*D, bgfx::createDynamicVertexBuffer(B->Count, L->Data));
    }
    else
    {
        auto& Contents = Bytes(Data);
        Size(*B, uint32_t(Contents.size()), L->Data.getStride());
        if (B->Dynamic)
            B->Adopt(*D, bgfx::createDynamicVertexBuffer(Copy(Contents), L->Data));
        else
            B->Adopt(*D, bgfx::createVertexBuffer(Copy(Contents), L->Data));
    }
    return Wrap(F, B);
}

// 创建 16 位或 32 位静态/动态索引缓冲。
Value CreateIndex(Frame& F)
{
    auto D = DeviceArg(F);
    bool Wide = F.ArgumentOrDefault(2).AsBool();
    Check(!Wide || (bgfx::getCaps()->supported & BGFX_CAPS_INDEX32), "32-bit indices unsupported");
    uint16_t Flags = Wide ? BGFX_BUFFER_INDEX32 : BGFX_BUFFER_NONE;
    auto B = std::make_shared<IndexBuffer>();
    B->Dynamic = F.ArgumentOrDefault(3).AsBool();
    auto& Contents = Bytes(F.Argument(1));
    Size(*B, uint32_t(Contents.size()), Wide ? 4 : 2);
    if (B->Dynamic)
        B->Adopt(*D, bgfx::createDynamicIndexBuffer(Copy(Contents), Flags));
    else
        B->Adopt(*D, bgfx::createIndexBuffer(Copy(Contents), Flags));
    return Wrap(F, B);
}

// 为顶点/索引缓冲注册公共生命周期方法、只读属性及带步长对齐校验的 Update 方法。
template <class S, class H> void BufferMethods(Class<S>& C, const char* StartName)
{
    Lifetime(C);
    C.Property("Count", T::Number, [](auto& P) { return Value::Number(P->Count); });
    C.Property("ByteLength", T::Number, [](auto& P) { return Value::Number(P->Length); });
    C.Property("IsDynamic", T::Bool, [](auto& P) { return Value::Bool(P->Dynamic); });
    Method(C, "Update",
           {T::Void,
            {{StartName, T::Number},
             {"data", T::Buffer},
             {"srcOffset", T::Number, Value::Number(0)},
             {"byteLength", T::Number, Value::Number(-1)}}},
           [](S& B, Frame& F)
           {
               B.Require();
               Check(B.Dynamic, "expected dynamic buffer");
               auto Start = UInt(F.Argument(0), 0, B.Count);
               auto& Data = Bytes(F.Argument(1));
               auto Offset = UInt(F.ArgumentOrDefault(2), 0, static_cast<uint32_t>(Data.size()));
               auto Available = static_cast<uint32_t>(Data.size()) - Offset;
               auto& Length = F.ArgumentOrDefault(3);
               auto Count = Length.AsNumber() == -1 ? Available : UInt(Length, 0, Available);
               Check(Offset % B.Stride == 0 && Count % B.Stride == 0 && Count / B.Stride <= B.Count - Start,
                     "invalid update range or alignment");
               if (Count)
                   bgfx::update(H{B.Id}, Start, bgfx::copy(Data.data() + Offset, Count));
           });
}
} // namespace

// 向 NativeRegistry 导出 VertexLayout、VertexBuffer 与 IndexBuffer 类。
void ExportBuffers(NativeRegistry& R)
{
    auto L = R.Class<Ptr<Layout>>(Layout::Name);
    L.StaticMethod("Create", {L.Key.Id, {{"attributes", T::Array}}},
                   [](Frame& F) { return MakeLayout(F, F.Argument(0)); });
    L.Property("Stride", T::Number, [](auto& P) { return Value::Number(P->Data.getStride()); });
    L.Property("AttributeCount", T::Number, [](auto& P) { return Value::Number(P->Attributes); });
    auto V = R.Class<Ptr<VertexBuffer>>(VertexBuffer::Name);
    V.StaticMethod("Create",
                   {V.Key.Id,
                    {{"device", Key<Device>().Id},
                     {"layout", L.Key.Id},
                     {"data", T::Dynamic},
                     {"isDynamic", T::Bool, Value::Bool(false)}}},
                   CreateVertex);
    BufferMethods<VertexBuffer, bgfx::DynamicVertexBufferHandle>(V, "startVertex");
    auto I = R.Class<Ptr<IndexBuffer>>(IndexBuffer::Name);
    I.StaticMethod("Create",
                   {I.Key.Id,
                    {{"device", Key<Device>().Id},
                     {"data", T::Buffer},
                     {"is32Bit", T::Bool, Value::Bool(false)},
                     {"isDynamic", T::Bool, Value::Bool(false)}}},
                   CreateIndex);
    BufferMethods<IndexBuffer, bgfx::DynamicIndexBufferHandle>(I, "startIndex");
}
} // namespace Feather::Render
