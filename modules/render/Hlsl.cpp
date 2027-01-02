// 编译用户编写的 HLSL 源码（vs_5_0 / ps_5_0）并反射，打包为与 shaderc v12 格式兼容的 bgfx 二进制着色器：
// - Windows Direct3D 11/12 后端通过 D3DCompile + D3DReflect 输出 DXBC；
// - OpenGL ES 3.0 / WebGL2 / OpenGL（非 Windows 或启用 FEATHER_HLSL_GLSLANG）通过 glslang + SPIRV-Cross 输出 GLSL/ESSL。
#include "Render.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3dcompiler.h>
#include <d3d11shader.h>
#include <wrl/client.h>
#endif

#ifdef FEATHER_HLSL_GLSLANG
#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>
#include <SPIRV/GlslangToSpv.h>
#include <spirv_glsl.hpp>
#include <mutex>
#endif

namespace Feather::Render
{
namespace
{
using U = bgfx::UniformType;

#ifdef _WIN32
using Microsoft::WRL::ComPtr;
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

std::pair<std::string, std::string> CompileHlslD3d(const std::string& Vertex, const std::string& Fragment)
{
    Stage VS(Vertex, true), PS(Fragment, false);
    CheckLink(VS, PS);
    return {Binary(true).Write(VS), Binary(false).Write(PS)};
}
#endif // _WIN32

#ifdef FEATHER_HLSL_GLSLANG
void EnsureGlslangInitialized()
{
    static std::once_flag Once;
    std::call_once(Once, []() { glslang::InitializeProcess(); });
}

std::string ToUpperAscii(std::string_view S)
{
    std::string Out(S);
    for (char& C : Out)
        C = static_cast<char>(std::toupper(static_cast<unsigned char>(C)));
    return Out;
}

std::pair<std::string, uint32_t> SplitSemantic(std::string_view Raw)
{
    std::size_t End = Raw.size();
    while (End > 0 && std::isdigit(static_cast<unsigned char>(Raw[End - 1])))
        --End;
    std::string Name = ToUpperAscii(Raw.substr(0, End));
    uint32_t Index = 0;
    if (End < Raw.size())
    {
        for (std::size_t I = End; I < Raw.size(); ++I)
            Index = Index * 10u + static_cast<uint32_t>(Raw[I] - '0');
    }
    return {std::move(Name), Index};
}

struct VertexAttribMapping
{
    std::string GlslName;
    uint16_t BgfxId = 0;
    bool IsInstance = false;
};

// 将 HLSL 顶点输入语义映射到 bgfx OpenGL / OpenGL ES 后端识别的属性名与序列化属性 ID。
VertexAttribMapping MapVertexSemantic(std::string_view RawSemantic)
{
    auto [Name, I] = SplitSemantic(RawSemantic);
    if (I == 0)
    {
        if (Name == "POSITION")
            return {"a_position", 1, false};
        if (Name == "NORMAL")
            return {"a_normal", 2, false};
        if (Name == "TANGENT")
            return {"a_tangent", 3, false};
        if (Name == "BITANGENT")
            return {"a_bitangent", 4, false};
        if (Name == "BLENDINDICES")
            return {"a_indices", 14, false};
        if (Name == "BLENDWEIGHT")
            return {"a_weight", 15, false};
    }
    if (Name == "COLOR" && I < 4)
        return {"a_color" + std::to_string(I), static_cast<uint16_t>(I < 2 ? 5 + I : 22 + I), false};
    if (Name == "TEXCOORD")
    {
        if (I < 8)
            return {"a_texcoord" + std::to_string(I), static_cast<uint16_t>(16 + I), false};
        if (I < 32)
        {
            uint32_t Inst = 31u - I;
            uint32_t MaxInst = bgfx::getCaps()->limits.maxInstanceData;
            if (MaxInst == 0)
                MaxInst = 8;
            if (Inst < MaxInst)
                return {"i_data" + std::to_string(Inst), 0, true};
        }
    }
    throw std::invalid_argument(std::string("unsupported HLSL vertex semantic: ") + std::string(RawSemantic));
}

U::Enum MapUniformKind(const spirv_cross::SPIRType& Type)
{
    if (Type.basetype == spirv_cross::SPIRType::Float)
    {
        if (Type.columns == 1 && Type.vecsize == 4)
            return U::Vec4;
        if (Type.columns == 3 && Type.vecsize == 3)
            return U::Mat3;
        if (Type.columns == 4 && Type.vecsize == 4)
            return U::Mat4;
    }
    throw std::invalid_argument("expected float4 or float3x3/float4x4 uniform");
}

uint32_t ArrayElementCount(const spirv_cross::SPIRType& Type)
{
    if (Type.array.empty())
        return 1;
    if (Type.array.size() != 1 || !Type.array_size_literal[0] || Type.array[0] > 255)
        throw std::invalid_argument("expected 1D uniform array up to 255 elements");
    return Type.array[0];
}

std::vector<uint32_t> CompileHlslStageToSpv(const std::string& Source, bool IsVertex)
{
    EnsureGlslangInitialized();
    const EShLanguage Stage = IsVertex ? EShLangVertex : EShLangFragment;
    const char* StageName = IsVertex ? "vertex.hlsl" : "fragment.hlsl";

    glslang::TShader Shader(Stage);
    const char* Sources[] = {Source.c_str()};
    const int Lengths[] = {static_cast<int>(Source.size())};
    const char* Names[] = {StageName};
    Shader.setStringsWithLengthsAndNames(Sources, Lengths, Names, 1);
    Shader.setEntryPoint("main");
    Shader.setSourceEntryPoint("main");
    Shader.setEnvInput(glslang::EShSourceHlsl, Stage, glslang::EShClientVulkan, 100);
    Shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_0);
    Shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_0);
    Shader.setEnvTargetHlslFunctionality1();
    Shader.setAutoMapBindings(true);
    Shader.setAutoMapLocations(true);
    Shader.setHlslIoMapping(true);

    const EShMessages Messages = static_cast<EShMessages>(
        EShMsgSpvRules | EShMsgVulkanRules | EShMsgReadHlsl | EShMsgHlslOffsets | EShMsgHlslLegalization);

    if (!Shader.parse(GetDefaultResources(), 100, false, Messages))
    {
        std::string Log = Shader.getInfoLog();
        if (Log.empty())
            Log = "HLSL parse failed";
        throw std::invalid_argument(std::string(StageName) + ": " + Log);
    }

    glslang::TProgram Program;
    Program.addShader(&Shader);
    if (!Program.link(Messages))
    {
        std::string Log = Program.getInfoLog();
        if (Log.empty())
            Log = "HLSL link failed";
        throw std::invalid_argument(std::string(StageName) + ": " + Log);
    }

    if (!Program.mapIO())
    {
        std::string Log = Program.getInfoLog();
        if (Log.empty())
            Log = "HLSL IO mapping failed";
        throw std::invalid_argument(std::string(StageName) + ": " + Log);
    }

    std::vector<uint32_t> Spv;
    glslang::SpvOptions SpvOpts{};
    SpvOpts.generateDebugInfo = false;
    SpvOpts.disableOptimizer = true;
    SpvOpts.optimizeSize = false;
    SpvOpts.validate = false;
    spv::SpvBuildLogger Logger;
    glslang::GlslangToSpv(*Program.getIntermediate(Stage), Spv, &Logger, &SpvOpts);
    if (Spv.empty())
        throw std::invalid_argument(std::string(StageName) + ": SPIR-V generation failed: " + Logger.getAllMessages());
    return Spv;
}

// 将 SPIRV-Cross 输出的 legacy struct uniform block 展平为顶级 GLSL `uniform <type> <name>;`，
// 使 bgfx OpenGL / OpenGL ES 后端能通过 glGetUniformLocation 按原始名称直接绑定。
std::string FlattenPlainUniformBlock(std::string Glsl, std::string_view StructName, std::string_view VarName)
{
    std::string StructHeader = "struct " + std::string(StructName);
    auto StructPos = Glsl.find(StructHeader);
    if (StructPos != std::string::npos)
    {
        auto BraceOpen = Glsl.find('{', StructPos);
        auto BraceClose = Glsl.find("};", BraceOpen);
        if (BraceOpen != std::string::npos && BraceClose != std::string::npos)
        {
            std::string Body = Glsl.substr(BraceOpen + 1, BraceClose - BraceOpen - 1);
            std::string Flattened;
            std::size_t Pos = 0;
            while (Pos < Body.size())
            {
                auto End = Body.find('\n', Pos);
                if (End == std::string::npos)
                    End = Body.size();
                std::string Line = Body.substr(Pos, End - Pos);
                Pos = End + 1;
                auto First = Line.find_first_not_of(" \t\r");
                if (First == std::string::npos)
                    continue;
                std::string Trimmed = Line.substr(First);
                if (!Trimmed.empty() && Trimmed.back() == '\r')
                    Trimmed.pop_back();
                if (Trimmed.empty())
                    continue;
                Flattened += "uniform " + Trimmed + "\n";
            }
            Glsl.replace(StructPos, (BraceClose + 2) - StructPos, Flattened);
        }
    }

    std::string VarDecl = "uniform " + std::string(StructName) + " " + std::string(VarName) + ";";
    if (auto DeclPos = Glsl.find(VarDecl); DeclPos != std::string::npos)
    {
        auto EraseLen = VarDecl.size();
        if (DeclPos + EraseLen < Glsl.size() && Glsl[DeclPos + EraseLen] == '\n')
            ++EraseLen;
        Glsl.erase(DeclPos, EraseLen);
    }

    std::string Prefix = std::string(VarName) + ".";
    std::size_t Search = 0;
    while ((Search = Glsl.find(Prefix, Search)) != std::string::npos)
        Glsl.erase(Search, Prefix.size());

    return Glsl;
}

// bgfx OpenGL/WebGL2 后端使用普通 uniform 矩阵（glUniformMatrix*fv 恒为列主序），不支持 UBO 的 layout(row_major)；
// 关闭 SPIRV-Cross 的 native_row_major_matrix，让其在 IR/代码生成层原生处理 HLSL RowMajor 矩阵。
struct BgfxGlslCompiler : spirv_cross::CompilerGLSL
{
    using CompilerGLSL::CompilerGLSL;

    void DisableNativeRowMajor()
    {
        backend.native_row_major_matrix = false;
    }
};

struct ReflectedUniform
{
    std::string Name;
    U::Enum Kind = U::Vec4;
    uint32_t Elements = 1;
    uint32_t Offset = 0;
    uint32_t Registers = 1;
    unsigned Dimension = 0;
};

std::string PackBgfxShaderV12(bool IsVertex, const std::vector<ReflectedUniform>& Uniforms,
                              const std::string& GlslSource, const std::vector<uint16_t>& Attributes)
{
    std::string Data(IsVertex ? "VSH" : "FSH");
    auto Byte = [&](unsigned N) { Data.push_back(static_cast<char>(N & 0xffu)); };
    auto Word = [&](unsigned N)
    {
        Byte(N);
        Byte(N >> 8);
    };

    Byte(12);
    Data.resize(22, 0);

    uint16_t Count = 0;
    for (const auto& Un : Uniforms)
    {
        Check(Un.Name.size() < 255 && Count < 255, "too many HLSL uniforms or name too long");
        ++Count;
        Byte(static_cast<unsigned>(Un.Name.size()));
        Data.append(Un.Name);
        Byte(static_cast<unsigned>(Un.Kind) | (IsVertex ? 0u : 0x10u) | (Un.Kind == U::Sampler ? 0x20u : 0u));
        Byte(Un.Elements);
        Word(Un.Offset);
        Word(Un.Registers);
        Byte(0);
        Byte(Un.Dimension);
        Word(0);
    }

    Data[20] = static_cast<char>(Count & 0xffu);
    Data[21] = static_cast<char>((Count >> 8) & 0xffu);

    const auto Length = GlslSource.size();
    Check(Length <= UINT32_MAX, "compiled GLSL too large");
    Word(static_cast<unsigned>(Length));
    Word(static_cast<unsigned>(Length >> 16));
    Data.append(GlslSource.data(), Length);
    Byte(0);

    Byte(static_cast<unsigned>(Attributes.size()));
    for (auto Id : Attributes)
        Word(Id);
    Word(0);
    return Data;
}

struct InterStageVar
{
    uint32_t Slot = 0;
    uint32_t VecSize = 4;
    spirv_cross::SPIRType::BaseType BaseType = spirv_cross::SPIRType::Float;
};

struct VaryingWidthFixup
{
    std::string Name;
    uint32_t VsVecSize = 4;
    uint32_t PsVecSize = 4;
};

std::string FloatVecTypeName(uint32_t VecSize)
{
    switch (VecSize)
    {
    case 1:
        return "float";
    case 2:
        return "vec2";
    case 3:
        return "vec3";
    default:
        return "vec4";
    }
}

std::string AdaptVaryingExpr(const std::string& Name, uint32_t VsVec, uint32_t PsVec)
{
    if (PsVec < VsVec)
    {
        static const char* Swizzles[] = {"", ".x", ".xy", ".xyz"};
        return "(" + Name + Swizzles[PsVec] + ")";
    }
    std::string Out = FloatVecTypeName(PsVec) + "(" + Name;
    for (uint32_t I = VsVec; I < PsVec; ++I)
        Out += (I == 3) ? ", 1.0" : ", 0.0";
    Out += ")";
    return Out;
}

std::string ApplyVaryingWidthFixup(std::string Glsl, const VaryingWidthFixup& Fix)
{
    std::string OldDecl = "in " + FloatVecTypeName(Fix.PsVecSize) + " " + Fix.Name + ";";
    std::string NewDecl = "in " + FloatVecTypeName(Fix.VsVecSize) + " " + Fix.Name + ";";
    auto DeclPos = Glsl.find(OldDecl);
    if (DeclPos == std::string::npos)
        return Glsl;
    Glsl.replace(DeclPos, OldDecl.size(), NewDecl);
    std::size_t Pos = DeclPos + NewDecl.size();
    std::string Replacement = AdaptVaryingExpr(Fix.Name, Fix.VsVecSize, Fix.PsVecSize);
    auto IsIdent = [](char C)
    {
        unsigned char U = static_cast<unsigned char>(C);
        return std::isalnum(U) || U == '_';
    };
    while ((Pos = Glsl.find(Fix.Name, Pos)) != std::string::npos)
    {
        bool LeftOk = (Pos == 0) || !IsIdent(Glsl[Pos - 1]);
        bool RightOk = (Pos + Fix.Name.size() >= Glsl.size()) || !IsIdent(Glsl[Pos + Fix.Name.size()]);
        if (LeftOk && RightOk)
        {
            Glsl.replace(Pos, Fix.Name.size(), Replacement);
            Pos += Replacement.size();
        }
        else
        {
            Pos += Fix.Name.size();
        }
    }
    return Glsl;
}

std::string CompileSpvToBgfxGlsl(const std::vector<uint32_t>& Spv, bool IsVertex, bool IsEs,
                                 std::map<std::string, InterStageVar>& InterStageLocations)
{
    BgfxGlslCompiler Compiler(Spv);
    Compiler.DisableNativeRowMajor();
    spirv_cross::CompilerGLSL::Options Opts;
    Opts.version = IsEs ? 300 : 330;
    Opts.es = IsEs;
    Opts.emit_uniform_buffer_as_plain_uniforms = true;
    Opts.separate_shader_objects = false;
    Opts.vertex.fixup_clipspace = false;
    Opts.fragment.default_float_precision = spirv_cross::CompilerGLSL::Options::Highp;
    Opts.fragment.default_int_precision = spirv_cross::CompilerGLSL::Options::Highp;
    Compiler.set_common_options(Opts);

    Compiler.build_dummy_sampler_for_combined_images();
    Compiler.build_combined_image_samplers();

    auto Active = Compiler.get_active_interface_variables();
    auto Resources = Compiler.get_shader_resources(Active);

    std::vector<ReflectedUniform> Uniforms;
    std::vector<uint16_t> Attributes;
    std::vector<VaryingWidthFixup> VaryingFixups;

    if (IsVertex)
    {
        for (const auto& In : Resources.stage_inputs)
        {
            std::string Sem = Compiler.get_decoration_string(In.id, spv::DecorationHlslSemanticGOOGLE);
            if (Sem.empty())
                Sem = In.name;
            auto Mapped = MapVertexSemantic(Sem);
            Compiler.set_name(In.id, Mapped.GlslName);
            Compiler.unset_decoration(In.id, spv::DecorationLocation);
            if (!Mapped.IsInstance)
                Attributes.push_back(Mapped.BgfxId);
        }

        uint32_t NextVarying = 0;
        for (const auto& Out : Resources.stage_outputs)
        {
            std::string Sem = Compiler.get_decoration_string(Out.id, spv::DecorationHlslSemanticGOOGLE);
            if (Sem.empty())
                Sem = Out.name;
            auto [SemName, SemIdx] = SplitSemantic(Sem);
            std::string Key = SemName + "#" + std::to_string(SemIdx);
            const auto& OutType = Compiler.get_type_from_variable(Out.id);
            uint32_t Slot = NextVarying++;
            InterStageLocations[Key] = {Slot, OutType.vecsize, OutType.basetype};
            Compiler.set_name(Out.id, "v_io" + std::to_string(Slot));
            Compiler.unset_decoration(Out.id, spv::DecorationLocation);
        }
    }
    else
    {
        for (const auto& In : Resources.stage_inputs)
        {
            std::string Sem = Compiler.get_decoration_string(In.id, spv::DecorationHlslSemanticGOOGLE);
            if (Sem.empty())
                Sem = In.name;
            auto [SemName, SemIdx] = SplitSemantic(Sem);
            std::string Key = SemName + "#" + std::to_string(SemIdx);
            auto It = InterStageLocations.find(Key);
            if (It == InterStageLocations.end())
                throw std::invalid_argument("HLSL interface mismatch at " + SemName + std::to_string(SemIdx) +
                                            " (use a shared VS/PS struct)");
            std::string VarName = "v_io" + std::to_string(It->second.Slot);
            const auto& InType = Compiler.get_type_from_variable(In.id);
            if (InType.basetype == spirv_cross::SPIRType::Float &&
                It->second.BaseType == spirv_cross::SPIRType::Float && InType.columns == 1 &&
                InType.vecsize != It->second.VecSize)
            {
                VaryingFixups.push_back({VarName, It->second.VecSize, InType.vecsize});
            }
            Compiler.set_name(In.id, VarName);
            Compiler.unset_decoration(In.id, spv::DecorationLocation);
        }

        for (const auto& Out : Resources.stage_outputs)
        {
            if (!Compiler.has_decoration(Out.id, spv::DecorationLocation))
                Compiler.set_decoration(Out.id, spv::DecorationLocation, 0);
        }
    }

    std::set<std::string> SeenSamplers;
    for (const auto& Combined : Compiler.get_combined_image_samplers())
    {
        std::string SamplerName = Compiler.get_name(Combined.sampler_id);
        if (SamplerName.empty())
            SamplerName = Compiler.get_name(Combined.image_id);
        if (SamplerName.empty())
            SamplerName = "s_tex" + std::to_string(Combined.image_id);

        uint32_t Slot = Compiler.get_decoration(Combined.image_id, spv::DecorationBinding);
        const auto& ImgType = Compiler.get_type_from_variable(Combined.image_id);
        unsigned Dim = (ImgType.image.dim == spv::DimCube) ? 4u : 2u;

        Compiler.set_name(Combined.combined_id, SamplerName);
        Compiler.unset_decoration(Combined.combined_id, spv::DecorationBinding);
        Compiler.unset_decoration(Combined.combined_id, spv::DecorationDescriptorSet);

        if (SeenSamplers.insert(SamplerName).second)
            Uniforms.push_back({SamplerName, U::Sampler, 1, Slot, 1, Dim});
    }

    std::vector<std::pair<std::string, std::string>> BlocksToFlatten;
    uint32_t BlockIdx = 0;
    for (const auto& Ubo : Resources.uniform_buffers)
    {
        std::string StructTag = "fg_cb" + std::to_string(BlockIdx) + "_t";
        std::string VarTag = "fg_cb" + std::to_string(BlockIdx) + "_v";
        ++BlockIdx;
        Compiler.set_name(Ubo.base_type_id, StructTag);
        Compiler.set_name(Ubo.id, VarTag);
        Compiler.unset_decoration(Ubo.id, spv::DecorationBinding);
        Compiler.unset_decoration(Ubo.id, spv::DecorationDescriptorSet);
        BlocksToFlatten.emplace_back(StructTag, VarTag);

        const auto& BlockType = Compiler.get_type(Ubo.base_type_id);
        auto Ranges = Compiler.get_active_buffer_ranges(Ubo.id);
        std::set<uint32_t> ActiveMembers;
        for (const auto& R : Ranges)
            ActiveMembers.insert(R.index);

        for (uint32_t M = 0; M < BlockType.member_types.size(); ++M)
        {
            if (!ActiveMembers.empty() && !ActiveMembers.count(M))
                continue;
            std::string MemberName = Compiler.get_member_name(Ubo.base_type_id, M);
            if (MemberName.empty())
                continue;
            const auto& MemberType = Compiler.get_type(BlockType.member_types[M]);
            U::Enum Kind = MapUniformKind(MemberType);
            uint32_t Elems = ArrayElementCount(MemberType);
            uint32_t Regs = Elems * (Kind == U::Mat4 ? 4u : Kind == U::Mat3 ? 3u : 1u);
            uint32_t Offset = Compiler.type_struct_member_offset(BlockType, M);
            Uniforms.push_back({MemberName, Kind, Elems, Offset, Regs, 0});
        }
    }

    std::string Glsl = Compiler.compile();
    for (const auto& Fix : VaryingFixups)
        Glsl = ApplyVaryingWidthFixup(std::move(Glsl), Fix);
    for (const auto& [StructTag, VarTag] : BlocksToFlatten)
        Glsl = FlattenPlainUniformBlock(std::move(Glsl), StructTag, VarTag);

    return PackBgfxShaderV12(IsVertex, Uniforms, Glsl, Attributes);
}

std::pair<std::string, std::string> CompileHlslGlslang(const std::string& Vertex, const std::string& Fragment,
                                                       bool IsEs)
{
    auto VsSpv = CompileHlslStageToSpv(Vertex, true);
    auto PsSpv = CompileHlslStageToSpv(Fragment, false);
    std::map<std::string, InterStageVar> InterStage;
    auto VsBin = CompileSpvToBgfxGlsl(VsSpv, true, IsEs, InterStage);
    auto PsBin = CompileSpvToBgfxGlsl(PsSpv, false, IsEs, InterStage);
    return {std::move(VsBin), std::move(PsBin)};
}
#endif // FEATHER_HLSL_GLSLANG
} // namespace

#if defined(_WIN32) || defined(FEATHER_HLSL_COMPILER)
// 编译一对 HLSL 顶点/片元着色器源码，返回可直接交给 bgfx::createShader 的 (VSH, FSH) 字节串。
std::pair<std::string, std::string> CompileHlsl(const std::string& Vertex, const std::string& Fragment)
{
    auto Type = bgfx::getRendererType();
#ifdef _WIN32
    if (Type == bgfx::RendererType::Direct3D11 || Type == bgfx::RendererType::Direct3D12)
        return CompileHlslD3d(Vertex, Fragment);
#ifndef FEATHER_HLSL_GLSLANG
    if (Type == bgfx::RendererType::Noop)
        return CompileHlslD3d(Vertex, Fragment);
#endif
#endif
#ifdef FEATHER_HLSL_GLSLANG
    if (Type == bgfx::RendererType::OpenGLES || Type == bgfx::RendererType::Noop)
        return CompileHlslGlslang(Vertex, Fragment, true);
    if (Type == bgfx::RendererType::OpenGL)
        return CompileHlslGlslang(Vertex, Fragment, false);
#endif
    throw std::invalid_argument("HLSL compilation is not supported for the active render backend");
}
#endif
} // namespace Feather::Render
