// 实现着色器（Shader）、渲染管线（Pipeline）与 Uniform 资源的解析校验、创建及脚本绑定。
#include "Render.hpp"
#include <cstring>

namespace Feather::Render
{
namespace
{
using U = bgfx::UniformType;

U::Enum UniformType(const std::string& Name)
{
    return Choice<U::Enum>(Name, {{"Sampler", U::Sampler}, {"Vec4", U::Vec4}, {"Mat3", U::Mat3}, {"Mat4", U::Mat4}});
}

// 校验同一设备内同名 Uniform 在所有已创建 Uniform 与 Shader 之间类型一致，避免 bgfx 内部冲突。
void Compatible(Device& D, const std::string& Name, U::Enum Type)
{
    for (auto* R : D.Resources)
    {
        if (auto* UniformPtr = dynamic_cast<Uniform*>(R); UniformPtr && UniformPtr->Label == Name)
            Check(UniformType(UniformPtr->Type) == Type, "uniform name has conflicting types");
        if (auto* Program = dynamic_cast<Shader*>(R))
        {
            auto It = Program->UniformTypes.find(Name);
            Check(It == Program->UniformTypes.end() || It->second == Type, "uniform conflicts with shader");
        }
    }
}

bool Identifier(const std::string& Name)
{
    constexpr std::string_view Letters = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_";
    return !Name.empty() && Name.size() < 255 && Letters.find(Name.front()) != Letters.npos &&
           Name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789") == Name.npos;
}

// 解析 shaderc v12 二进制着色器头与 Uniform 反射表，校验格式完整性和跨阶段类型一致性。
void ReadShader(Device& D, Shader& Program, const std::string& B, const char* Stage)
{
    // shaderc v12 布局：阶段标识、接口哈希、原始绑定掩码、Uniform 反射表、着色器字节码载荷。
    Check(B.size() >= 22 && B.compare(0, 3, Stage) == 0 && uint8_t(B[3]) == 12, "invalid shader stage or version");
    size_t At = 22;
    unsigned Count = uint8_t(B[20]) | (unsigned(uint8_t(B[21])) << 8);
    for (unsigned I = 0; I < Count; ++I)
    {
        Check(At < B.size(), "truncated shader uniform");
        size_t Length = uint8_t(B[At++]);
        Check(B.size() - At >= Length + 10, "truncated shader uniform record");
        auto Name = B.substr(At, Length);
        Check(Identifier(Name), "invalid shader uniform name");
        At += Length;
        auto Type = U::Enum(uint8_t(B[At]) & 0x0f);
        At += 10;
        if (Type == U::End)
            continue; // 仅用于反射的记录，不对应应用层 Uniform。
        Check(Type == U::Sampler || Type == U::Vec4 || Type == U::Mat3 || Type == U::Mat4,
              "invalid shader uniform type");
        Compatible(D, Name, Type);
        Check(Program.UniformTypes.emplace(Name, Type).first->second == Type, "shader stages disagree on uniform type");
    }
    Check(B.size() - At >= 4, "missing shader payload");
    uint32_t Length;
    std::memcpy(&Length, B.data() + At, 4);
    Check(Length && Length < B.size() - At - 4, "truncated shader payload");
}

Value CreateProgram(Frame& F, const Ptr<Device>& D, const std::string& Vertex, const std::string& Fragment)
{
    auto S = std::make_shared<Shader>();
    ReadShader(*D, *S, Vertex, "VSH");
    ReadShader(*D, *S, Fragment, "FSH");
    Check(Vertex.compare(8, 4, Fragment, 4, 4) == 0, "shader interfaces do not match");
    Resource VS, FS;
    VS.Adopt(*D, bgfx::createShader(Copy(Vertex)));
    FS.Adopt(*D, bgfx::createShader(Copy(Fragment)));
    S->Adopt(*D, bgfx::createProgram(bgfx::ShaderHandle{VS.Id}, bgfx::ShaderHandle{FS.Id}, false));
    return Wrap(F, S);
}

Value CreateShader(Frame& F)
{
    return CreateProgram(F, DeviceArg(F), Bytes(F.Argument(1)), Bytes(F.Argument(2)));
}

struct CompiledShader
{
    static constexpr auto Name = "CompiledShader";
    std::string Vertex;
    std::string Fragment;
};

Value CompileHlslProgram(Frame& F)
{
#if defined(_WIN32) || defined(FEATHER_HLSL_COMPILER)
    auto [VS, PS] = CompileHlsl(F.Argument(0).AsString(), F.Argument(1).AsString());
    return Wrap(F, std::make_shared<CompiledShader>(CompiledShader{std::move(VS), std::move(PS)}));
#else
    throw std::invalid_argument("HLSL requires Windows and Direct3D");
#endif
}

Value CreateHlsl(Frame& F)
{
#if defined(_WIN32) || defined(FEATHER_HLSL_COMPILER)
    auto D = DeviceArg(F);
    auto [VS, PS] = CompileHlsl(F.Argument(1).AsString(), F.Argument(2).AsString());
    return CreateProgram(F, D, VS, PS);
#else
    throw std::invalid_argument("HLSL requires Windows and Direct3D");
#endif
}

// 根据配置对象组装混合、深度测试、面剔除、图元拓扑与写掩码等 bgfx 管线状态位。
Value CreatePipeline(Frame& F)
{
    auto D = DeviceArg(F);
    auto& V = F.Argument(1);
    auto P = std::make_shared<Pipeline>();
    P->Program = Get<Shader>(F, Required(V, "Shader"));
    D->Own(*P->Program);
    auto& State = P->State;
    State = Choice<uint64_t>(Option(V, "Blend", "none"), {{"none", 0},
                                                          {"alpha", BGFX_STATE_BLEND_ALPHA},
                                                          {"additive", BGFX_STATE_BLEND_ADD},
                                                          {"premultiplied", BGFX_STATE_BLEND_NORMAL}});
    State |= Choice<uint64_t>(Option(V, "DepthTest", "less"), {{"none", 0},
                                                               {"less", BGFX_STATE_DEPTH_TEST_LESS},
                                                               {"lequal", BGFX_STATE_DEPTH_TEST_LEQUAL},
                                                               {"greater", BGFX_STATE_DEPTH_TEST_GREATER},
                                                               {"gequal", BGFX_STATE_DEPTH_TEST_GEQUAL},
                                                               {"equal", BGFX_STATE_DEPTH_TEST_EQUAL},
                                                               {"notequal", BGFX_STATE_DEPTH_TEST_NOTEQUAL},
                                                               {"always", BGFX_STATE_DEPTH_TEST_ALWAYS}});
    State |= Choice<uint64_t>(Option(V, "Cull", "ccw"),
                              {{"none", 0}, {"cw", BGFX_STATE_CULL_CW}, {"ccw", BGFX_STATE_CULL_CCW}});
    State |= Choice<uint64_t>(Option(V, "Topology", "triangles"), {{"triangles", 0},
                                                                   {"triangle_strip", BGFX_STATE_PT_TRISTRIP},
                                                                   {"lines", BGFX_STATE_PT_LINES},
                                                                   {"line_strip", BGFX_STATE_PT_LINESTRIP},
                                                                   {"points", BGFX_STATE_PT_POINTS}});
    if (Flag(V, "DepthWrite", true))
        State |= BGFX_STATE_WRITE_Z;
    if (Flag(V, "AlphaWrite", true))
        State |= BGFX_STATE_WRITE_A;
    if (Flag(V, "ColorWrite", true))
        State |= BGFX_STATE_WRITE_RGB;
    return Wrap(F, P);
}

// 创建用户自定义 Uniform，禁止覆盖 bgfx 内置保留名（如 u_view、u_modelViewProj 等）。
Value CreateUniform(Frame& F)
{
    auto D = DeviceArg(F);
    auto P = std::make_shared<Uniform>();
    P->Label = F.Argument(1).AsString();
    Check(Identifier(P->Label), "invalid uniform name");
    constexpr std::string_view Reserved[] = {
        "u_viewRect",    "u_viewTexel", "u_view",      "u_invView",      "u_proj",          "u_invProj",  "u_viewProj",
        "u_invViewProj", "u_model",     "u_modelView", "u_invModelView", "u_modelViewProj", "u_alphaRef4"};
    Check(!P->Label.starts_with("bgfx_") &&
              std::find(std::begin(Reserved), std::end(Reserved), P->Label) == std::end(Reserved),
          "reserved uniform name");
    P->Type = F.Argument(2).AsString();
    auto Type = UniformType(P->Type);
    Compatible(*D, P->Label, Type);
    P->Components = Type == U::Vec4 ? 4 : Type == U::Mat3 ? 9 : Type == U::Mat4 ? 16 : 0;
    P->Count = uint16_t(UInt(F.ArgumentOrDefault(3), 1, 1023));
    P->Adopt(*D, bgfx::createUniform(P->Label.c_str(), Type, P->Count));
    return Wrap(F, P);
}
} // namespace

// 向 NativeRegistry 导出 Shader、CompiledShader、Pipeline 与 Uniform 类。
void ExportPipeline(NativeRegistry& R)
{
    auto CS = R.Class<Ptr<CompiledShader>>(CompiledShader::Name);
    Method(CS, "GetVertex", {T::Buffer, {}},
           [](CompiledShader& P, Frame& F) { return ByteBufferLibrary(F.Machine()).Create(P.Vertex); });
    Method(CS, "GetFragment", {T::Buffer, {}},
           [](CompiledShader& P, Frame& F) { return ByteBufferLibrary(F.Machine()).Create(P.Fragment); });
    auto S = R.Class<Ptr<Shader>>(Shader::Name);
    S.StaticMethod("Create",
                   {S.Key.Id, {{"device", Key<Device>().Id}, {"vertexBytes", T::Buffer}, {"fragmentBytes", T::Buffer}}},
                   CreateShader);
    S.StaticMethod("CreateHlsl",
                   {S.Key.Id, {{"device", Key<Device>().Id}, {"vertex", T::String}, {"fragment", T::String}}},
                   CreateHlsl);
    S.StaticMethod("CompileHlsl", {CS.Key.Id, {{"vertex", T::String}, {"fragment", T::String}}}, CompileHlslProgram);
    Lifetime(S);
    auto P = R.Class<Ptr<Pipeline>>(Pipeline::Name);
    P.StaticMethod("Create", {P.Key.Id, {{"device", Key<Device>().Id}, {"config", T::Dynamic}}}, CreatePipeline);
    auto U = R.Class<Ptr<Uniform>>(Uniform::Name);
    U.StaticMethod("Create",
                   {U.Key.Id,
                    {{"device", Key<Device>().Id},
                     {"name", T::String},
                     {"type", T::String},
                     {"count", T::Number, Value::Number(1)}}},
                   CreateUniform);
    U.Property("Name", T::String, [](auto& P) { return Value::String(P->Label); });
    U.Property("Type", T::String, [](auto& P) { return Value::String(P->Type); });
    U.Property("Count", T::Number, [](auto& P) { return Value::Number(P->Count); });
    Lifetime(U);
}
} // namespace Feather::Render
