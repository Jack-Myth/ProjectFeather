#pragma once
#include "Assets.hpp"

namespace Feather::Render {
using Vec3 = std::array<float, 3>;
struct Vertex {
    Vec3 Position{}, Normal{};
};
using Attribute = bgfx::Attrib;
using Channel = std::vector<std::array<float, 4>>;
struct MorphDelta {
    Vec3 Position{}, Normal{}, Tangent{};
};
struct SubMesh {
    std::string Name;
    size_t First, Count;
    int Material = -1;
};
struct Material {
    std::string Name;
    std::array<float, 4> Color{1, 1, 1, 1};
    float Metallic = 1, Roughness = 1;
    int Texture = -1;
};
struct Mesh {
    static constexpr auto Name = "Mesh";
    std::vector<Vertex> Vertices;
    std::map<Attribute::Enum, Channel> Channels;
    std::vector<std::vector<MorphDelta>> Targets;
    Channel ExtraJoints, ExtraWeights;
    uint32_t RequiredJoints = 0;
    Channel& Stream(Attribute::Enum Semantic) {
        auto& C = Channels[Semantic];
        std::array<float, 4> Default{};
        if (Semantic >= Attribute::Color0 && Semantic <= Attribute::Color3) Default.fill(1);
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
