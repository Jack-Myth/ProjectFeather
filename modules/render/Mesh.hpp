// 定义 CPU 端 3D 网格（Mesh）、子网格（SubMesh）、PBR 材质（Material）与变形目标（MorphDelta）数据结构，
// 供 glTF 解析、网格处理与 GPU 缓冲打包共享。
#pragma once
#include "Assets.hpp"

namespace Feather::Render
{
using Vec3 = std::array<float, 3>;

struct Vertex
{
    Vec3 Position{}, Normal{};
};

using Attribute = bgfx::Attrib;
using Channel = std::vector<std::array<float, 4>>;

// 变形目标（Morph Target）的逐顶点位置、法线与切线增量。
struct MorphDelta
{
    Vec3 Position{}, Normal{}, Tangent{};
};

// 子网格切片，记录在 Mesh::Indices 中的起始索引、索引数量与关联材质下标。
struct SubMesh
{
    std::string Name;
    size_t First, Count;
    int Material = -1;
};

// 简化的 PBR 金属度/粗糙度材质描述。
struct Material
{
    std::string Name;
    std::array<float, 4> Color{1, 1, 1, 1};
    float Metallic = 1, Roughness = 1;
    int Texture = -1;
};

// 通用 3D 网格资产，包含基础位置/法线、按语义分类的扩展属性通道、骨骼蒙皮及多子网格信息。
struct Mesh
{
    static constexpr auto Name = "Mesh";
    std::vector<Vertex> Vertices;
    std::map<Attribute::Enum, Channel> Channels;
    std::vector<std::vector<MorphDelta>> Targets;
    Channel ExtraJoints, ExtraWeights;
    uint32_t RequiredJoints = 0;

    // 获取或按顶点数延迟初始化指定语义的属性通道（颜色通道默认填充为不透明白色）。
    Channel& Stream(Attribute::Enum Semantic)
    {
        auto& C = Channels[Semantic];
        std::array<float, 4> Default{};
        if (Semantic >= Attribute::Color0 && Semantic <= Attribute::Color3)
            Default.fill(1);
        C.resize(Vertices.size(), Default);
        return C;
    }

    std::vector<uint32_t> Indices;
    std::vector<SubMesh> Parts;
    Ptr<const std::vector<Material>> Materials;
};

Vec3 FaceVector(const Vec3&, const Vec3&, const Vec3&);
Vec3 Unit(Vec3);
void ExportGltf(NativeRegistry&);
Ptr<Mesh> ParseGltf(const std::string&, const std::filesystem::path&);
} // namespace Feather::Render
