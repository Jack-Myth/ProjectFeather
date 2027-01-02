// Windows 平台下将用户编写的 HLSL 源码（vs_5_0 / ps_5_0）通过 D3DCompile 编译并反射，
// 打包为与 shaderc v12 格式兼容的 bgfx 二进制着色器供 Direct3D 11/12 后端使用。
#include "Render.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3dcompiler.h>
#include <d3d11shader.h>
#include <wrl/client.h>
#include <set>

namespace Feather::Render
{
namespace
{
using Microsoft::WRL::ComPtr;
using U = bgfx::UniformType;
using Param = D3D11_SIGNATURE_PARAMETER_DESC;

// 封装单个 HLSL 阶段（顶点或片元）的编译字节码与 D3D11 反射接口。
struct Stage
{
    ComPtr<ID3DBlob> Code;
    ComPtr<ID3D11ShaderReflection> Reflection;
    D3D11_SHADER_DESC Desc{};

    Stage(const std::string& Source, bool Vertex)
    {
        auto Name = Vertex ? "vertex.hlsl" : "fragment.hlsl";
        ComPtr<ID3DBlob> Errors;
        auto Hr = D3DCompile(Source.data(), Source.size(), Name, nullptr, nullptr, "main", Vertex ? "vs_5_0" : "ps_5_0",
                             D3DCOMPILE_ENABLE_STRICTNESS, 0, &Code, &Errors);
        if (FAILED(Hr))
        {
            auto Why = Errors ? static_cast<const char*>(Errors->GetBufferPointer()) : "compilation failed";
            throw std::invalid_argument(std::string(Name) + ": " + Why);
        }
        Check(SUCCEEDED(D3DReflect(Code->GetBufferPointer(), Code->GetBufferSize(), IID_PPV_ARGS(&Reflection))) &&
                  SUCCEEDED(Reflection->GetDesc(&Desc)),
              "HLSL reflection failed");
    }

    Param Input(UINT I) const
    {
        Param P{};
        Check(SUCCEEDED(Reflection->GetInputParameterDesc(I, &P)), "invalid HLSL input");
        return P;
    }
};

// 校验 VS 必须输出 float4 SV_POSITION，且 PS 读取的每个非系统值输入都与 VS 输出签名匹配。
void CheckLink(const Stage& VS, const Stage& PS)
{
    bool Position = false;
    for (UINT I = 0; I < VS.Desc.OutputParameters; ++I)
    {
        Param Out{};
        Check(SUCCEEDED(VS.Reflection->GetOutputParameterDesc(I, &Out)), "invalid HLSL output");
        if (Out.SystemValueType == D3D_NAME_POSITION && Out.ComponentType == D3D_REGISTER_COMPONENT_FLOAT32 &&
            Out.Mask == 15)
            Position = true;
    }
    Check(Position, "HLSL vertex shader must output float4 SV_POSITION");
    for (UINT I = 0; I < PS.Desc.InputParameters; ++I)
    {
        auto In = PS.Input(I);
        if (!In.ReadWriteMask || In.SystemValueType == D3D_NAME_IS_FRONT_FACE ||
            In.SystemValueType == D3D_NAME_PRIMITIVE_ID || In.SystemValueType == D3D_NAME_SAMPLE_INDEX)
            continue;
        bool Found = false;
        for (UINT J = 0; J < VS.Desc.OutputParameters; ++J)
        {
            Param Out{};
            Check(SUCCEEDED(VS.Reflection->GetOutputParameterDesc(J, &Out)), "invalid HLSL output");
            if (!_stricmp(In.SemanticName, Out.SemanticName) && In.SemanticIndex == Out.SemanticIndex &&
                In.ComponentType == Out.ComponentType && In.Register == Out.Register &&
                (In.ReadWriteMask & Out.Mask) == In.ReadWriteMask)
            {
                Found = true;
                break;
            }
        }
        if (!Found)
            throw std::invalid_argument(std::string("HLSL interface mismatch at ") + In.SemanticName +
                                        std::to_string(In.SemanticIndex) + " (use a shared VS/PS struct)");
    }
}

// 将 HLSL 顶点输入语义映射到 bgfx 序列化顶点布局使用的固定属性 ID。
uint16_t Attribute(const Param& P)
{
    auto I = P.SemanticIndex;
    auto Is = [&](const char* Name)
    {
        return !_stricmp(P.SemanticName, Name);
    };
    if (I == 0)
    {
        if (Is("POSITION"))
            return 1;
        if (Is("NORMAL"))
            return 2;
        if (Is("TANGENT"))
            return 3;
        if (Is("BITANGENT"))
            return 4;
        if (Is("BLENDINDICES"))
            return 14;
        if (Is("BLENDWEIGHT"))
            return 15;
    }
    if (Is("COLOR") && I < 4)
        return uint16_t(I < 2 ? 5 + I : 22 + I);
    if (Is("TEXCOORD") && I < 8)
        return uint16_t(16 + I);
    throw std::invalid_argument(std::string("unsupported HLSL vertex semantic: ") + P.SemanticName);
}

U::Enum UniformKind(const D3D11_SHADER_TYPE_DESC& T)
{
    if (T.Type == D3D_SVT_FLOAT && T.Elements <= 255)
    {
        if (T.Class == D3D_SVC_VECTOR && T.Columns == 4)
            return U::Vec4;
        if (T.Class == D3D_SVC_MATRIX_COLUMNS && T.Rows == T.Columns)
        {
            if (T.Rows == 3)
                return U::Mat3;
            if (T.Rows == 4)
                return U::Mat4;
        }
    }
    throw std::invalid_argument("expected float4 or column-major float3x3/float4x4 (up to 255 elements)");
}

// 按 Pipeline.cpp 解析的 shaderc v12 头部与 DXBC 反射表格式序列化着色器二进制；
// 阶段间链接已在上方通过 D3D 签名校验，且不支持原始 SRV/UAV 绑定。
struct Binary
{
    std::string Data;
    uint16_t Count{};
    bool Vertex;

    explicit Binary(bool IsVertex) : Data(IsVertex ? "VSH" : "FSH"), Vertex(IsVertex)
    {
        Byte(12);
        Data.resize(22, 0);
    }

    void Byte(unsigned N)
    {
        Data.push_back(char(N));
    }

    void Word(unsigned N)
    {
        Byte(N);
        Byte(N >> 8);
    }

    void Uniform(std::string_view Name, U::Enum Kind, UINT Elements, UINT Offset, UINT Registers,
                 unsigned Dimension = 0)
    {
        Check(Name.size() < 255 && Count < 255, "too many HLSL uniforms or name too long");
        if (Name == "u_viewRect" || Name == "u_viewTexel" || Name == "u_alphaRef4")
            Check(Kind == U::Vec4 && Elements <= 1, "expected a built-in float4");
        if (Name == "u_view" || Name == "u_invView" || Name == "u_proj" || Name == "u_invProj" ||
            Name == "u_viewProj" || Name == "u_invViewProj" || Name == "u_model" || Name == "u_modelView" ||
            Name == "u_modelViewProj" || Name == "u_invModelView")
            Check(Kind == U::Mat4 && Elements <= 1, "expected a built-in float4x4");
        ++Count;
        Byte(unsigned(Name.size()));
        Data.append(Name);
        Byte(unsigned(Kind) | (Vertex ? 0 : 0x10) | (Kind == U::Sampler ? 0x20 : 0));
        Byte(Elements);
        Word(Offset);
        Word(Registers);
        Byte(0);
        Byte(Dimension);
        Word(0);
    }

    std::string Write(const Stage& S)
    {
        auto& R = S.Reflection;
        std::set<UINT> Textures, Cubes, Samplers;
        std::map<UINT, std::string> Names;
        for (UINT I = 0; I < S.Desc.BoundResources; ++I)
        {
            D3D11_SHADER_INPUT_BIND_DESC B{};
            Check(SUCCEEDED(R->GetResourceBindingDesc(I, &B)), "invalid HLSL resource");
            if (B.Type == D3D_SIT_CBUFFER)
            {
                Check(B.BindPoint == 0, "only one HLSL constant buffer at b0 is supported");
                continue;
            }
            uint32_t MaxSamplers = bgfx::getCaps()->limits.maxTextureSamplers;
            if (MaxSamplers == 0)
                MaxSamplers = 16;
            Check(B.BindCount == 1 && B.BindPoint < MaxSamplers,
                  "unsupported HLSL resource slot or array");
            if (B.Type == D3D_SIT_SAMPLER)
            {
                Samplers.insert(B.BindPoint);
                Names.emplace(B.BindPoint, B.Name);
            }
            else
            {
                bool Cube = B.Dimension == D3D_SRV_DIMENSION_TEXTURECUBE;
                Check(B.Type == D3D_SIT_TEXTURE && (Cube || B.Dimension == D3D_SRV_DIMENSION_TEXTURE2D),
                      "expected HLSL Texture2D or TextureCube with a sampler");
                if (Cube)
                    Cubes.insert(B.BindPoint);
                Textures.insert(B.BindPoint);
            }
        }
        Check(Textures == Samplers, "use matching HLSL texture and sampler slots (t0/s0 etc.)");
        for (auto& [Slot, Name] : Names)
            Uniform(Name, U::Sampler, 1, Slot, 1, Cubes.count(Slot) ? 4 : 2);
        UINT Size = 0;
        Check(S.Desc.ConstantBuffers <= 1, "only one HLSL constant buffer at b0 is supported");
        if (S.Desc.ConstantBuffers)
        {
            auto* Buffer = R->GetConstantBufferByIndex(0);
            D3D11_SHADER_BUFFER_DESC B{};
            Check(SUCCEEDED(Buffer->GetDesc(&B)) && B.Type == D3D_CT_CBUFFER && B.Size <= UINT16_MAX,
                  "invalid HLSL constant buffer");
            Size = B.Size;
            for (UINT I = 0; I < B.Variables; ++I)
            {
                auto* Var = Buffer->GetVariableByIndex(I);
                D3D11_SHADER_VARIABLE_DESC V{};
                D3D11_SHADER_TYPE_DESC T{};
                Check(SUCCEEDED(Var->GetDesc(&V)) && SUCCEEDED(Var->GetType()->GetDesc(&T)), "invalid HLSL variable");
                if (V.uFlags & D3D_SVF_USED)
                {
                    Check(V.StartOffset % 16 == 0, "expected aligned HLSL constant");
                    Uniform(V.Name, UniformKind(T), T.Elements, V.StartOffset, (V.Size + 15) / 16);
                }
            }
        }
        Data[20] = char(Count);
        auto Length = S.Code->GetBufferSize();
        Check(Length <= UINT32_MAX, "compiled HLSL too large");
        Word(UINT(Length));
        Word(UINT(Length >> 16));
        Data.append(static_cast<const char*>(S.Code->GetBufferPointer()), Length);
        Byte(0);
        std::vector<uint16_t> Attributes;
        if (Vertex)
        {
            for (UINT I = 0; I < S.Desc.InputParameters; ++I)
            {
                auto P = S.Input(I);
                if (P.SystemValueType != D3D_NAME_UNDEFINED)
                    continue;
                // bgfx 将实例化数据流从 TEXCOORD31 向下独立绑定，这些输入不能计入逐顶点属性掩码。
                if (!_stricmp(P.SemanticName, "TEXCOORD") && P.SemanticIndex < 32 &&
                    31 - P.SemanticIndex < bgfx::getCaps()->limits.maxInstanceData)
                {
                    Check(P.ComponentType == D3D_REGISTER_COMPONENT_FLOAT32 && P.Mask == 15,
                          "instance inputs must be float4");
                    continue;
                }
                Attributes.push_back(Attribute(P));
            }
        }
        Byte(unsigned(Attributes.size()));
        for (auto Id : Attributes)
            Word(Id);
        Word(Size);
        return std::move(Data);
    }
};
} // namespace

// 编译一对 HLSL 顶点/片元着色器源码，返回可直接交给 bgfx::createShader 的 (VSH, FSH) 字节串。
std::pair<std::string, std::string> CompileHlsl(const std::string& Vertex, const std::string& Fragment)
{
    auto Type = bgfx::getRendererType();
    Check(Type == bgfx::RendererType::Direct3D11 || Type == bgfx::RendererType::Direct3D12 ||
              Type == bgfx::RendererType::Noop,
          "HLSL requires Direct3D 11 or 12");
    Stage VS(Vertex, true), PS(Fragment, false);
    CheckLink(VS, PS);
    return {Binary(true).Write(VS), Binary(false).Write(PS)};
}
} // namespace Feather::Render
#endif
