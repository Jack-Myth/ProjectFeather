#include "Mesh.hpp"
#include <charconv>
#include <sstream>

namespace Feather::Render {
Vec3 FaceVector(const Vec3& A, const Vec3& B, const Vec3& C) {
    Vec3 U, V;
    for (int I = 0; I < 3; ++I) {
        U[I] = B[I] - A[I];
        V[I] = C[I] - A[I];
    }
    return {U[1] * V[2] - U[2] * V[1], U[2] * V[0] - U[0] * V[2], U[0] * V[1] - U[1] * V[0]};
}
Vec3 Unit(Vec3 V) {
    auto Length = std::hypot(V[0], V[1], V[2]);
    if (Length > 0)
        for (float& X : V)
            X /= Length;
    return V;
}
namespace {
size_t ObjIndex(std::string_view S, size_t Count) {
    int64_t I = 0;
    auto [End, Err] = std::from_chars(S.data(), S.data() + S.size(), I);
    Check(Err == std::errc{} && End == S.data() + S.size() && I != 0, "invalid OBJ index");
    I = I < 0 ? int64_t(Count) + I : I - 1;
    Check(I >= 0 && size_t(I) < Count, "OBJ index out of range");
    return size_t(I);
}
// Project onto the plane with the largest signed area. Clip ears only for concave faces.
void Triangulate(Mesh& M, size_t Base, const Vec3& Normal) {
    const size_t Count = M.Vertices.size() - Base;
    unsigned Axis = 0;
    for (unsigned I = 1; I < 3; ++I)
        if (std::abs(Normal[I]) > std::abs(Normal[Axis]))
            Axis = I;
    auto Turn = [&](size_t I, size_t J, size_t K) {
        const auto& A = M.Vertices[I].Position;
        const auto& B = M.Vertices[J].Position;
        const auto& C = M.Vertices[K].Position;
        unsigned X = (Axis + 1) % 3, Y = (Axis + 2) % 3;
        double Area =
            (double(B[X]) - A[X]) * (double(C[Y]) - A[Y]) - (double(B[Y]) - A[Y]) * (double(C[X]) - A[X]);
        return Normal[Axis] < 0 ? -Area : Area;
    };
    auto Emit = [&](size_t I, size_t J, size_t K) {
        M.Indices.insert(M.Indices.end(), {uint32_t(I), uint32_t(J), uint32_t(K)});
    };
    bool Convex = true;
    for (size_t I = 0; I < Count; ++I)
        if (Turn(Base + I, Base + (I + 1) % Count, Base + (I + 2) % Count) < 0) {
            Convex = false;
            break;
        }
    if (Convex) {
        for (size_t I = 2; I < Count; ++I)
            Emit(Base, Base + I - 1, Base + I);
        return;
    }
    std::vector<size_t> Ring;
    for (size_t I = 0; I < Count; ++I)
        Ring.push_back(Base + I);
    while (Ring.size() > 3) {
        bool Clipped = false;
        for (size_t I = 0; I < Ring.size(); ++I) {
            auto A = Ring[(I + Ring.size() - 1) % Ring.size()], B = Ring[I], C = Ring[(I + 1) % Ring.size()];
            if (Turn(A, B, C) <= 0)
                continue;
            auto Inside = [&](size_t V) {
                return V != A && V != B && V != C && Turn(A, B, V) >= 0 && Turn(B, C, V) >= 0 &&
                       Turn(C, A, V) >= 0;
            };
            if (std::any_of(Ring.begin(), Ring.end(), Inside))
                continue;
            Emit(A, B, C);
            Ring.erase(Ring.begin() + I);
            Clipped = true;
            break;
        }
        Check(Clipped, "cannot triangulate OBJ face");
    }
    Emit(Ring[0], Ring[1], Ring[2]);
}
Ptr<Mesh> ParseObj(const std::string& Text) {
    std::vector<Vec3> Positions, Normals;
    std::vector<std::array<float, 2>> UVs;
    auto P = std::make_shared<Mesh>();
    std::istringstream Input(Text);
    std::string Name, Line;
    bool Start = true;
    while (std::getline(Input, Line)) {
        std::istringstream Row(Line.substr(0, Line.find('#')));
        Row.imbue(std::locale::classic());
        std::string Tag;
        Row >> Tag;
        if (Tag == "v" || Tag == "vn") {
            Vec3 V;
            Check(bool(Row >> V[0] >> V[1] >> V[2]), "invalid OBJ vector");
            (Tag == "v" ? Positions : Normals).push_back(V);
        } else if (Tag == "vt") {
            std::array<float, 2> V{};
            Check(bool(Row >> V[0]), "invalid OBJ texcoord");
            Row >> std::ws;
            if (!Row.eof())
                Check(bool(Row >> V[1]), "invalid OBJ texcoord");
            UVs.push_back(V);
        } else if (Tag == "g" || Tag == "o") {
            std::getline(Row >> std::ws, Name);
            Start = true;
        } else if (Tag == "f") {
            const auto Base = P->Vertices.size();
            std::vector<size_t> Missing;
            std::string Token;
            while (Row >> Token) {
                std::string_view Rest(Token);
                auto Split = Rest.find('/');
                Vertex V;
                V.Position = Positions.at(ObjIndex(Rest.substr(0, Split), Positions.size()));
                bool HasNormal = false;
                if (Split != Rest.npos) {
                    Rest.remove_prefix(Split + 1);
                    Split = Rest.find('/');
                    auto UV = Rest.substr(0, Split);
                    if (!UV.empty())
                        V.UV = UVs.at(ObjIndex(UV, UVs.size()));
                    if (Split != Rest.npos && Split + 1 < Rest.size()) {
                        V.Normal = Normals.at(ObjIndex(Rest.substr(Split + 1), Normals.size()));
                        HasNormal = true;
                    }
                }
                if (!HasNormal)
                    Missing.push_back(P->Vertices.size());
                P->Vertices.push_back(V);
            }
            Check(P->Vertices.size() - Base >= 3 && P->Vertices.size() <= UINT32_MAX / sizeof(Vertex),
                  "invalid OBJ face size");
            if (Start) {
                P->Parts.push_back({Name, P->Indices.size(), 0});
                Start = false;
            }
            Vec3 Sum{};
            for (size_t I = Base + 2; I < P->Vertices.size(); ++I) {
                auto V = FaceVector(P->Vertices[Base].Position, P->Vertices[I - 1].Position,
                                    P->Vertices[I].Position);
                for (int J = 0; J < 3; ++J)
                    Sum[J] += V[J];
            }
            Triangulate(*P, Base, Sum);
            P->Parts.back().Count = P->Indices.size() - P->Parts.back().First;
            auto Normal = Unit(Sum);
            for (auto I : Missing)
                P->Vertices[I].Normal = Normal;
        }
    }
    Check(!P->Indices.empty(), "OBJ contains no faces");
    return P;
}
Value Attributes(Frame& F) {
    auto A = F.Machine().CreateArray();
    for (auto [Name, Count] : {std::pair{"Position", 3}, {"Normal", 3}, {"TexCoord0", 2}, {"Color0", 4}})
        A->AppendArray(Record(
            F, {{"Semantic", Value::String(Name)}, {"Type", Value::String("Float")}, {"Count", N(Count)}}));
    return Value::FromScript(A);
}
template <size_t K> Value Numbers(Frame& F, const std::array<float, K>& V) {
    auto A = F.Machine().CreateArray(F.Machine().PrimitiveDescriptor(ValueType::Number));
    for (auto X : V)
        A->AppendArray(N(X));
    return Value::FromScript(A);
}
} // namespace
void ExportMesh(NativeRegistry& R) {
    auto Part = R.Class<SubMesh>("SubMesh");
    Part.Property("Name", T::String, [](const auto& V) { return Value::String(V.Name); });
    Part.Property("FirstIndex", T::Number, [](const auto& V) { return Value::Number(V.First); });
    Part.Property("IndexCount", T::Number, [](const auto& V) { return Value::Number(V.Count); });
    Part.Property("MaterialIndex", T::Number, [](const auto& V) { return Value::Number(V.Material); });
    struct MaterialInfo { Material Source; Value BaseColor; };
    auto Info = R.Class<MaterialInfo>("MaterialInfo");
    Info.Property("Name", T::String, [](const auto& V) { return Value::String(V.Source.Name); });
    Info.Property("BaseColor", Info.Type("Array<number>"), [](const auto& V) { return V.BaseColor; });
    Info.Property("Metallic", T::Number, [](const auto& V) { return Value::Number(V.Source.Metallic); });
    Info.Property("Roughness", T::Number, [](const auto& V) { return Value::Number(V.Source.Roughness); });
    Info.Property("BaseColorTexture", T::Number, [](const auto& V) { return Value::Number(V.Source.Texture); });
    struct Bounds { Value Min, Max; };
    auto Box = R.Class<Bounds>("Bounds");
    Box.Property("Min", Box.Type("Array<number>"), [](const Bounds& B) { return B.Min; });
    Box.Property("Max", Box.Type("Array<number>"), [](const Bounds& B) { return B.Max; });
    auto C = R.Class<Ptr<Mesh>>(Mesh::Name);
    C.StaticMethod("ParseObj", {C.Key.Id, {{"text", T::String}}},
                   [](Frame& F) { return Wrap(F, ParseObj(F.Argument(0).AsString())); });
    C.StaticMethod("ParseGltf",
                   {C.Key.Id, {{"bytesOrText", T::Dynamic}, {"baseDir", T::String, Value::String("")}}},
                   [](Frame& F) {
                       auto& V = F.Argument(0);
                       return Wrap(F, ParseGltf(V.GetType() == ValueType::String ? V.AsString() : Bytes(V),
                                                AssetPath(F.ArgumentOrDefault(1).AsString())));
                   });
    C.StaticMethod("Load", {C.Key.Id, {{"path", T::String}}}, [](Frame& F) {
        auto Path = AssetPath(F.Argument(0).AsString());
        auto Data = ReadAsset(Path);
        auto Ext = FileModulePath::ToUtf8(Path.extension());
        std::transform(Ext.begin(), Ext.end(), Ext.begin(),
                       [](unsigned char Ch) { return char(std::tolower(Ch)); });
        auto First = Data.find_first_not_of(" \t\r\n");
        bool Gltf = Ext == ".glb" || Ext == ".gltf" || Data.starts_with("glTF") ||
                    (First < Data.size() && Data[First] == '{');
        return Wrap(F, Gltf ? ParseGltf(Data, Path.parent_path()) : ParseObj(Data));
    });
    C.Property("VertexCount", T::Number, [](auto& P) { return N(P->Vertices.size()); });
    C.Property("IndexCount", T::Number, [](auto& P) { return N(P->Indices.size()); });
    C.Property("VertexStride", T::Number, [](auto&) { return N(sizeof(Vertex)); });
    C.Property("Is32BitIndex", T::Bool, [](auto& P) { return Value::Bool(P->Vertices.size() > 65536); });
    Method(C, "GetLayoutAttributes", {T::Array, {}}, [](Mesh&, Frame& F) { return Attributes(F); });
    Method(C, "CreateVertexLayout", {Key<Layout>().Id, {}},
           [](Mesh&, Frame& F) { return MakeLayout(F, Attributes(F)); });
    Method(C, "GetVertices", {T::Buffer, {}}, [](Mesh& P, Frame& F) {
        return ByteBufferLibrary(F.Machine())
            .Create({reinterpret_cast<const char*>(P.Vertices.data()), P.Vertices.size() * sizeof(Vertex)});
    });
    Method(C, "GetIndices", {T::Buffer, {}}, [](Mesh& P, Frame& F) {
        std::string Data;
        bool Wide = P.Vertices.size() > 65536;
        Data.reserve(P.Indices.size() * (Wide ? 4 : 2));
        for (auto I : P.Indices) {
            if (Wide)
                Data.append(reinterpret_cast<const char*>(&I), 4);
            else {
                uint16_t Small = uint16_t(I);
                Data.append(reinterpret_cast<const char*>(&Small), 2);
            }
        }
        return ByteBufferLibrary(F.Machine()).Create(std::move(Data));
    });
    Method(C, "GetSubMeshes", {C.Type("Array<SubMesh>"), {}}, [Key = Part.Key](Mesh& P, Frame& F) {
        auto A = F.Machine().CreateArray(F.Machine().NativeDescriptor(Key.Id));
        for (auto& S : P.Parts)
            A->AppendArray(Key.In(F.Machine()).New(S));
        return Value::FromScript(A);
    });
    Method(C, "GetMaterials", {C.Type("Array<MaterialInfo>"), {}}, [Key = Info.Key](Mesh& P, Frame& F) {
        auto A = F.Machine().CreateArray(F.Machine().NativeDescriptor(Key.Id));
        for (auto& M : P.Materials) {
            auto Color = Numbers(F, M.Color);
            auto Item = Key.In(F.Machine()).New(MaterialInfo{M, Color});
            Item.AsNativeObject()->SetGcVisibleMember("BaseColor", Color);
            A->AppendArray(Item);
        }
        return Value::FromScript(A);
    });
    Method(C, "GetBounds", {Box.Key.Id, {}}, [Key = Box.Key](Mesh& P, Frame& F) {
        auto Min = P.Vertices.front().Position, Max = Min;
        for (auto& V : P.Vertices)
            for (int I = 0; I < 3; ++I) {
                Min[I] = std::min(Min[I], V.Position[I]);
                Max[I] = std::max(Max[I], V.Position[I]);
            }
        Bounds B{Numbers(F, Min), Numbers(F, Max)};
        auto Result = Key.In(F.Machine()).New(B);
        Result.AsNativeObject()->SetGcVisibleMember("Min", B.Min);
        Result.AsNativeObject()->SetGcVisibleMember("Max", B.Max);
        return Result;
    });
}
} // namespace Feather::Render
