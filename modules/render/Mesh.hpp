#pragma once
#include "Assets.hpp"

namespace Feather::Render {
using Vec3 = std::array<float, 3>;
struct Vertex {
    Vec3 Position{}, Normal{};
    std::array<float, 2> UV{};
    std::array<float, 4> Color{1, 1, 1, 1};
};
static_assert(sizeof(Vertex) == 48);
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
    std::vector<uint32_t> Indices;
    std::vector<SubMesh> Parts;
    std::vector<Material> Materials;
};
Vec3 FaceVector(const Vec3&, const Vec3&, const Vec3&);
Vec3 Unit(Vec3);
Ptr<Mesh> ParseGltf(const std::string&, const std::filesystem::path&);
} // namespace Feather::Render
