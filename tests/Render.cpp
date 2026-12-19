#include "../src/Cli/NativeModules.h"
#include <Feather/ByteBuffer.h>
#include <Feather/Compiler.h>
#include <iostream>
#include <fstream>
#include <cstring>
#include <array>
#include "../modules/render/generated/vs_quad_glsl.h"
#include "../modules/render/generated/fs_quad_glsl.h"

using namespace Feather;

namespace
{
Value Checked(Value V)
{
    if (V.IsError())
        throw std::runtime_error(static_cast<ErrorObject*>(V.AsObject())->GetMessage());
    return V;
}

Value StaticCall(const Value& Module, const char* Class, const char* Name, const std::vector<Value>& Args)
{
    auto Type = Module.AsNativeObject()->GetMember(Value::String(Class));
    auto Fn = Type.AsNativeObject()->GetMember(Value::String(Name));
    return Fn.AsNativeObject()->Call(Args);
}

Value Factory(const Value& Module, const char* Class, const std::vector<Value>& Args = {})
{
    return StaticCall(Module, Class, "Create", Args);
}

Value Method(Vm& M, const Value& V, const char* Name, const std::vector<Value>& Args = {})
{
    return Checked(V.AsNativeObject()->GetInstanceClass()->GetMethods().at(Name).Call(M, V, Args));
}

void Check(bool Ok, const char* Message)
{
    if (!Ok)
        throw std::runtime_error(Message);
}

void CheckFontCollection(const Value& R, Vm& M, ByteBufferLibrary& Buffers, const char* Fixture)
{
    std::ifstream Input(Fixture, std::ios::binary);
    std::string Face{std::istreambuf_iterator<char>(Input), {}};
    Check(Face.size() > 12, "font fixture");
    // TTC faces can share tables. Relocate the TTF directory's absolute table offsets.
    constexpr unsigned Header = 20;
    std::string Collection("ttcf\0\1\0\0\0\0\0\2\0\0\0\24\0\0\0\24", Header);
    int Tables = uint8_t(Face[4]) * 256 + uint8_t(Face[5]);
    for (int I = 0; I < Tables; ++I)
    {
        auto* Offset = reinterpret_cast<unsigned char*>(Face.data()) + 12 + I * 16 + 8;
        uint32_t Relocated = Header;
        for (int J = 0; J < 4; ++J)
            Relocated += uint32_t(Offset[J]) << (24 - 8 * J);
        for (int J = 0; J < 4; ++J)
            Offset[J] = uint8_t(Relocated >> (24 - 8 * J));
    }
    Collection += Face;
    auto Bytes = Buffers.Create(Collection);
    auto Font = Checked(StaticCall(R, "Font", "Decode", {Bytes, Value::Number(1)}));
    auto Metrics = Method(M, Font, "MeasureText", {Value::String("AV"), Value::Number(18)});
    Check(Metrics.AsNativeObject()->GetInstanceClass()->GetId().Name == "TextMetrics", "font measurement type");
    Check(Metrics.AsNativeObject()->SetMember(Value::String("Width"), Value::Number(0)).IsError(),
          "text metrics must be read-only");
    Check(StaticCall(R, "Font", "Decode", {Bytes, Value::Number(2)}).IsError(), "invalid TTC index");
    Collection[19] = char(255);
    Check(StaticCall(R, "Font", "Decode", {Buffers.Create(Collection), Value::Number(1)}).IsError(),
          "corrupt selected TTC face");
}

void CheckMeshes(const Value& R, Vm& M)
{
    // CPU parsing and layout creation must also work before the first Device.
    auto Obj = Checked(StaticCall(R, "Mesh", "ParseObj",
                                  {Value::String("o quad\nv 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\nf -4 -3 -2 -1\n")}));
    auto* Attributes = M.CreateArray();
    auto Add = [&](const char* Name, int Count)
    {
        auto* Attr = M.CreateScriptObject();
        Attr->SetRawString("Semantic", Value::String(Name));
        Attr->SetRawString("Type", Value::String("Float"));
        Attr->SetRawString("Count", Value::Number(Count));
        Attributes->AppendArray(Value::FromScript(Attr));
    };
    Add("Position", 3);
    Add("Normal", 3);
    Add("Color0", 4);
    auto Layout = Checked(Factory(R, "VertexLayout", {Value::FromScript(Attributes)}));
    auto Packed = Method(M, Obj, "PackVertices", {Layout});
    const auto& Data = *ByteBufferData(Packed);
    std::array<float, 10> First{};
    Check(Data.size() == 4 * sizeof(First), "OBJ interleaved quad");
    std::memcpy(First.data(), Data.data(), sizeof(First));
    Check(First[5] == 1 && First[6] == 1 && First[7] == 1 && First[9] == 1, "OBJ face normal and defaults");
    auto Indices = Method(M, Obj, "GetIndices");
    Check(ByteBufferData(Indices)->size() == 12, "OBJ quad triangulation");
    auto Concave = Checked(StaticCall(R, "Mesh", "ParseObj",
                                      {Value::String("v 0 0 0\nv 2 0 0\nv 2 2 0\nv 1 0.5 0\nv 0 2 0\nf 1 2 3 4 5")}));
    auto PolygonIndices = Method(M, Concave, "GetIndices");
    const auto& Triangles = *ByteBufferData(PolygonIndices);
    Check(Triangles.size() == 18, "concave OBJ triangle count");
    auto PolygonVertices = Method(M, Concave, "PackVertices", {Layout});
    for (size_t Offset = 0; Offset < Triangles.size(); Offset += 6)
    {
        uint16_t Corners[3];
        std::memcpy(Corners, Triangles.data() + Offset, 6);
        float XY[3][2];
        for (unsigned I = 0; I < 3; ++I)
        {
            Check(Corners[I] < 5, "concave OBJ index");
            std::memcpy(XY[I], ByteBufferData(PolygonVertices)->data() + Corners[I] * sizeof(First), 8);
        }
        Check((XY[1][0] - XY[0][0]) * (XY[2][1] - XY[0][1]) > (XY[1][1] - XY[0][1]) * (XY[2][0] - XY[0][0]),
              "concave OBJ winding");
    }
    Check(StaticCall(R, "Mesh", "ParseObj", {Value::String("v 0 0 0\nf 1 2 3")}).IsError(), "bad OBJ index");
    const std::string Embedded =
        R"({"asset":{"version":"2.0"},"buffers":[{"byteLength":36,"uri":"data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA"}],"bufferViews":[{"buffer":0,"byteLength":36}],"accessors":[{"bufferView":0,"count":3,"type":"VEC3","componentType":5126,"min":[0,0,0],"max":[1,1,0]}],"meshes":[{"primitives":[{"attributes":{"POSITION":0}}]}]})";
    auto Gltf = Checked(StaticCall(R, "Mesh", "ParseGltf", {Value::String(Embedded)}));
    auto GltfVertices = Method(M, Gltf, "PackVertices", {Layout});
    Check(ByteBufferData(GltfVertices)->size() == 3 * sizeof(First), "embedded glTF");
    std::memcpy(First.data(), ByteBufferData(GltfVertices)->data() + sizeof(First), sizeof(First));
    Check(First[0] == 1 && First[5] == 1, "embedded glTF generated normal");
    for (int Mode : {5, 6})
    {
        auto Surface = Embedded;
        Surface.insert(Surface.find("\"attributes\""), "\"mode\":" + std::to_string(Mode) + ",");
        auto Mesh = Checked(StaticCall(R, "Mesh", "ParseGltf", {Value::String(Surface)}));
        auto Elements = Method(M, Mesh, "GetIndices");
        Check(ByteBufferData(Elements)->size() == 6, "triangle strip or fan");
    }
    auto InvalidView = Embedded;
    InvalidView.replace(InvalidView.rfind("\"byteLength\":36"), std::string_view("\"byteLength\":36").size(),
                        "\"byteLength\":4");
    Check(StaticCall(R, "Mesh", "ParseGltf", {Value::String(InvalidView)}).IsError(), "truncated view");
}

void CheckImage(const Value& R, Vm& M, const Value& D)
{
    auto Image = Checked(Factory(R, "Image", {Value::Number(2), Value::Number(3)}));
    auto Pixels = Method(M, Image, "GetPixels");
    Check(*ByteBufferData(Pixels) == std::string(24, 0), "zeroed RGBA");
    dynamic_cast<ByteBufferView*>(Pixels.AsNativeObject().get())->WritableBytes()[0] = 42;
    auto Copy = Method(M, Image, "GetPixels");
    Check((*ByteBufferData(Copy))[0] == 0, "independent image pixels");
    auto N = Value::Number;
    Method(M, Image, "Clear", {N(1), N(2), N(3)});
    Method(M, Image, "SetPixel", {N(0), N(1), N(4)});
    auto Clone = Method(M, Image, "Clone");
    Method(M, Image, "Blit", {Image, N(0), N(0), N(0), N(1)});
    auto Crop = Method(M, Clone, "Crop", {N(0), N(0), N(1), N(2)});
    Method(M, Crop, "FlipY");
    Check(*ByteBufferData(Method(M, Crop, "GetPixels")) == std::string("\x04\0\0\xff\x01\x02\x03\xff", 8),
          "independent flipped crop");
    auto Pixel = Method(M, Image, "GetPixel", {N(0), N(0)});
    Check(Pixel.AsScriptObject()->GetArrayElement(0).AsNumber() == 4, "upward self blit");
    auto Invalid = [&](const char* Name, std::vector<Value> Args)
    {
        return Image.AsNativeObject()->GetInstanceClass()->GetMethods().at(Name).Call(M, Image, Args).IsError();
    };
    Check(Invalid("SetPixel", {N(0), N(0), N(1), N(2), N(3), N(256)}), "invalid alpha");
    Check(Invalid("GetPixel", {N(2), N(0)}), "pixel outside image");
    Check(Invalid("Crop", {N(1), N(0), N(2), N(1)}), "crop outside image");
    Check(Invalid("Blit", {Clone, N(1), N(0)}), "destination outside image");
    Check(Invalid("Blit", {Clone, N(0), N(0), N(1), N(0), N(2)}), "source outside image");
    Checked(StaticCall(R, "Texture", "CreateFromImage", {D, Crop}));
    Check(StaticCall(R, "Font", "Decode", {Pixels}).IsError(), "invalid font");
    Check(StaticCall(R, "Image", "Decode", {Pixels}).IsError(), "invalid image");
}
} // namespace

int main(int Count, char** Args)
{
    try
    {
        Check(Count == 3, "expected module directory");
        Cli::NativeModules Modules(std::cin, std::cout), OtherModules(std::cin, std::cout);
        auto Declarations =
            CompileNativeDeclarations(*Modules.Export("render", Modules.LibraryPath(Args[1], "render")));
        auto Resolve = [&](std::string_view) -> std::optional<CompiledProgram>
        {
            return Declarations;
        };
        bool Rejected = false;
        try
        {
            Compile("import render; def f(m: render.Mesh): string { return m.GetSubMeshes()[0].IndexCount; }", Resolve);
        }
        catch (const std::exception& E)
        {
            Rejected = std::string_view(E.what()).find("expected string") != std::string_view::npos;
        }
        Check(Rejected, "submesh index count lost its static type");
        auto Program = Compile("");
        Vm M(Program.Program), Other(Program.Program);
        auto R = Modules.Resolve(M, "render", {Args[1]}).value();
        auto OtherR = OtherModules.Resolve(Other, "render", {Args[1]}).value();
        auto Math = Modules.Resolve(M, "math", {Args[1]}).value();
        auto Axis = Checked(StaticCall(Math, "Vec3", "UnitZ", {}));
        auto Q = Checked(StaticCall(Math, "Quat", "FromAxisAngle", {Axis, Value::Number(0)}));
        auto Matrix = Method(M, Q, "ToMat4");
        auto Elements = Method(M, Matrix, "ToArray");
        Check(Elements.AsScriptObject()->GetArrayLength() == 16, "Mat4 array length");
        Check(Method(M, Matrix, "Get", {Value::Number(3), Value::Number(3)}).AsNumber() == 1, "identity w");
        CheckMeshes(R, M);
        auto D = Checked(Factory(R, "Device"));
        Check(Factory(OtherR, "Device").IsError(), "concurrent bgfx initialization");
        ByteBufferLibrary Buffers(M);
        CheckFontCollection(R, M, Buffers, Args[2]);
        CheckImage(R, M, D);
        auto VS = Buffers.Create({reinterpret_cast<const char*>(vs_quad_glsl), sizeof vs_quad_glsl});
        auto FS = Buffers.Create({reinterpret_cast<const char*>(fs_quad_glsl), sizeof fs_quad_glsl});
        auto Shader = Checked(Factory(R, "Shader", {D, VS, FS}));
        Check(Factory(R, "Shader", {D, FS, VS}).IsError(), "wrong shader stages");
        auto Target = Checked(Factory(R, "RenderTarget", {D, Value::Number(32), Value::Number(16)}));
        auto Color = Method(M, Target, "GetColorTexture");
        auto AnotherView = Method(M, Target, "GetColorTexture");
        Method(M, AnotherView, "Dispose");
        Check(!Method(M, Color, "IsDisposed").AsBool(), "attachment views dispose independently");
        for (const char* Name : {"RGBA8", "BGRA8", "R8", "RG8", "RGBA16F", "RGBA32F", "D24S8", "D32F"})
        {
            auto Tex = Checked(Factory(R, "Texture", {D, Value::Number(3), Value::Number(5), Value::String(Name)}));
            Method(M, Tex, "Dispose");
            Check(Method(M, Tex, "IsDisposed").AsBool(), "texture disposal");
        }
        auto Attr = M.CreateScriptObject();
        Attr->SetRaw(Value::String("Semantic"), Value::String("Position"));
        Attr->SetRaw(Value::String("Type"), Value::String("Float"));
        Attr->SetRaw(Value::String("Count"), Value::Number(3));
        auto Attributes = M.CreateArray();
        Attributes->AppendArray(Value::FromScript(Attr));
        auto Layout = Checked(Factory(R, "VertexLayout", {Value::FromScript(Attributes)}));
        Attributes->AppendArray(Value::FromScript(Attr));
        Check(Factory(R, "VertexLayout", {Value::FromScript(Attributes)}).IsError(), "duplicate vertex semantic");
        auto VB =
            Checked(Factory(R, "VertexBuffer", {D, Layout, Buffers.Create(std::string(36, 0)), Value::Bool(true)}));
        auto Config = M.CreateScriptObject();
        Config->SetRaw(Value::String("Shader"), Shader);
        auto Pipeline = Checked(Factory(R, "Pipeline", {D, Value::FromScript(Config)}));
        auto SetMatrix = [&](const Value& Data)
        {
            std::array Args{Value{}, Data};
            return D.AsNativeObject()->GetInstanceClass()->GetMethods().at("SetViewTransform").Call(M, D, Args);
        };
        Check(SetMatrix(Elements).IsError(), "matrix outside pass");
        Method(M, D, "BeginFrame");
        auto Canvas = Checked(Factory(R, "Canvas2D", {D}));
        auto ColorArr = M.CreateArray();
        for (double C : {0.2, 0.4, 0.8, 1.0})
            ColorArr->AppendArray(Value::Number(C));
        auto ColorVal = Value::FromScript(ColorArr);
        auto SampleTex =
            Checked(Factory(R, "Texture", {D, Value::Number(8), Value::Number(8), Value::String("RGBA8")}));
        for (auto PassTarget : {Target, Value{}})
        {
            Method(M, D, "BeginPass", {PassTarget});
            std::array<float, 16> Invalid{};
            Invalid[5] = std::numeric_limits<float>::infinity();
            Check(SetMatrix(Buffers.Create({reinterpret_cast<const char*>(Invalid.data()), sizeof Invalid})).IsError(),
                  "non-finite matrix");
            Method(M, D, "SetViewTransform", {Value{}, Matrix});
            Method(M, D, "SetPipeline", {Pipeline});
            Method(M, D, "SetVertexBuffer", {VB});
            Method(M, D, "Draw");
            Method(M, D, "DrawInstanced", {Value::Number(2), Value::Number(16), Buffers.Create(std::string(32, 0))});
            Method(M, Canvas, "PushClip", {Value::Number(0), Value::Number(0), Value::Number(32), Value::Number(16)});
            Method(M, Canvas, "PushClip", {Value::Number(4), Value::Number(4), Value::Number(20), Value::Number(10)});
            Method(M, Canvas, "FillRect",
                   {Value::Number(2), Value::Number(2), Value::Number(10), Value::Number(8), ColorVal});
            Method(
                M, Canvas, "StrokeRect",
                {Value::Number(2), Value::Number(2), Value::Number(10), Value::Number(8), ColorVal, Value::Number(2)});
            Method(
                M, Canvas, "FillRoundedRect",
                {Value::Number(2), Value::Number(2), Value::Number(12), Value::Number(10), Value::Number(3), ColorVal});
            Method(M, Canvas, "StrokeRoundedRect",
                   {Value::Number(2), Value::Number(2), Value::Number(12), Value::Number(10), Value::Number(3),
                    ColorVal, Value::Number(1.5)});
            Method(M, Canvas, "FillCircle", {Value::Number(8), Value::Number(8), Value::Number(5), ColorVal});
            Method(M, Canvas, "StrokeCircle",
                   {Value::Number(8), Value::Number(8), Value::Number(5), ColorVal, Value::Number(1)});
            Method(
                M, Canvas, "DrawLine",
                {Value::Number(0), Value::Number(0), Value::Number(16), Value::Number(12), ColorVal, Value::Number(2)});
            Method(M, Canvas, "DrawTexture",
                   {SampleTex, Value::Number(0), Value::Number(0), Value::Number(8), Value::Number(8)});
            Method(M, Canvas, "PopClip");
            Method(M, Canvas, "ClearClip");
            Check(Canvas.AsNativeObject()->GetInstanceClass()->GetMethods().at("PopClip").Call(M, Canvas, {}).IsError(),
                  "pop empty clip stack");
            Method(M, D, "EndPass");
        }
        Method(M, D, "EndFrame");
        Method(M, SampleTex, "Dispose");
        Method(M, Target, "Dispose");
        Check(!Method(M, Color, "IsDisposed").AsBool(), "retained attachment lifetime");
        Method(M, D, "Close");
        Check(Method(M, Color, "IsDisposed").AsBool() && Method(M, Shader, "IsDisposed").AsBool() &&
                  Method(M, Canvas, "IsDisposed").AsBool(),
              "device invalidation");
        auto Second = Checked(Factory(OtherR, "Device"));
        Check(Method(Other, Second, "GetBackend").AsString() == "noop", "second VM device");
        Method(Other, Second, "Close");
        OtherModules.ReleaseRoots();
        Modules.ReleaseRoots();
    }
    catch (const std::exception& E)
    {
        std::cerr << E.what() << '\n';
        return 1;
    }
}
