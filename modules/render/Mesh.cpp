// 实现 Wavefront OBJ 网格解析（含多边形耳切三角化与缺失法线补全）、按指定 VertexLayout 打包顶点/变形目标缓冲，
// 以及 Mesh / SubMesh / MaterialInfo / Bounds 的脚本绑定。
#include "Mesh.hpp"
#include <charconv>
#include <cstring>
#include <sstream>

namespace Feather::Render
{
Vec3 FaceVector(const Vec3& A, const Vec3& B, const Vec3& C)
{
    Vec3 U, V;
    for (int I = 0; I < 3; ++I)
    {
        U[I] = B[I] - A[I];
        V[I] = C[I] - A[I];
    }
    return {U[1] * V[2] - U[2] * V[1], U[2] * V[0] - U[0] * V[2], U[0] * V[1] - U[1] * V[0]};
}

Vec3 Unit(Vec3 V)
{
    auto Length = std::hypot(V[0], V[1], V[2]);
    if (Length > 0)
        for (float& X : V)
            X /= Length;
    return V;
}

namespace
{
size_t ObjIndex(std::string_view S, size_t Count)
{
    int64_t I = 0;
    auto [End, Err] = std::from_chars(S.data(), S.data() + S.size(), I);
    Check(Err == std::errc{} && End == S.data() + S.size() && I != 0, "invalid OBJ index");
    I = I < 0 ? int64_t(Count) + I : I - 1;
    Check(I >= 0 && size_t(I) < Count, "OBJ index out of range");
    return size_t(I);
}

// 将多边形投影到有向面积最大的坐标平面：凸多边形直接扇形三角化，凹多边形采用耳切法（ear clipping）。
void Triangulate(Mesh& M, size_t Base, const Vec3& Normal)
{
    const size_t Count = M.Vertices.size() - Base;
    unsigned Axis = 0;
    for (unsigned I = 1; I < 3; ++I)
        if (std::abs(Normal[I]) > std::abs(Normal[Axis]))
            Axis = I;
    auto Turn = [&](size_t I, size_t J, size_t K)
    {
        const auto& A = M.Vertices[I].Position;
        const auto& B = M.Vertices[J].Position;
        const auto& C = M.Vertices[K].Position;
        unsigned X = (Axis + 1) % 3, Y = (Axis + 2) % 3;
        double Area = (double(B[X]) - A[X]) * (double(C[Y]) - A[Y]) - (double(B[Y]) - A[Y]) * (double(C[X]) - A[X]);
        return Normal[Axis] < 0 ? -Area : Area;
    };
    auto Emit = [&](size_t I, size_t J, size_t K)
    {
        M.Indices.insert(M.Indices.end(), {uint32_t(I), uint32_t(J), uint32_t(K)});
    };
    bool Convex = true;
    for (size_t I = 0; I < Count; ++I)
        if (Turn(Base + I, Base + (I + 1) % Count, Base + (I + 2) % Count) < 0)
        {
            Convex = false;
            break;
        }
    if (Convex)
    {
        for (size_t I = 2; I < Count; ++I)
            Emit(Base, Base + I - 1, Base + I);
        return;
    }
    std::vector<size_t> Ring;
    for (size_t I = 0; I < Count; ++I)
        Ring.push_back(Base + I);
    while (Ring.size() > 3)
    {
        bool Clipped = false;
        for (size_t I = 0; I < Ring.size(); ++I)
        {
            auto A = Ring[(I + Ring.size() - 1) % Ring.size()], B = Ring[I], C = Ring[(I + 1) % Ring.size()];
            if (Turn(A, B, C) <= 0)
                continue;
            auto Inside = [&](size_t V)
            {
                return V != A && V != B && V != C && Turn(A, B, V) >= 0 && Turn(B, C, V) >= 0 && Turn(C, A, V) >= 0;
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

// 解析 Wavefront OBJ 文本，生成顶点、法线、UV0 与按组/对象划分的 SubMesh 列表。
Ptr<Mesh> ParseObj(const std::string& Text)
{
    std::vector<Vec3> Positions, Normals;
    std::vector<std::array<float, 2>> UVs;
    auto P = std::make_shared<Mesh>();
    std::istringstream Input(Text);
    std::string Name, Line;
    bool Start = true;
    while (std::getline(Input, Line))
    {
        std::istringstream Row(Line.substr(0, Line.find('#')));
        Row.imbue(std::locale::classic());
        std::string Tag;
        Row >> Tag;
        if (Tag == "v" || Tag == "vn")
        {
            Vec3 V;
            Check(bool(Row >> V[0] >> V[1] >> V[2]), "invalid OBJ vector");
            (Tag == "v" ? Positions : Normals).push_back(V);
        }
        else if (Tag == "vt")
        {
            std::array<float, 2> V{};
            Check(bool(Row >> V[0]), "invalid OBJ texcoord");
            Row >> std::ws;
            if (!Row.eof())
                Check(bool(Row >> V[1]), "invalid OBJ texcoord");
            UVs.push_back(V);
        }
        else if (Tag == "g" || Tag == "o")
        {
            std::getline(Row >> std::ws, Name);
            Start = true;
        }
        else if (Tag == "f")
        {
            const auto Base = P->Vertices.size();
            std::vector<size_t> Missing;
            std::string Token;
            while (Row >> Token)
            {
                std::string_view Rest(Token);
                auto Split = Rest.find('/');
                Vertex V;
                std::optional<std::array<float, 2>> TexCoord;
                V.Position = Positions.at(ObjIndex(Rest.substr(0, Split), Positions.size()));
                bool HasNormal = false;
                if (Split != Rest.npos)
                {
                    Rest.remove_prefix(Split + 1);
                    Split = Rest.find('/');
                    auto UV = Rest.substr(0, Split);
                    if (!UV.empty())
                        TexCoord = UVs.at(ObjIndex(UV, UVs.size()));
                    if (Split != Rest.npos && Split + 1 < Rest.size())
                    {
                        V.Normal = Normals.at(ObjIndex(Rest.substr(Split + 1), Normals.size()));
                        HasNormal = true;
                    }
                }
                if (!HasNormal)
                    Missing.push_back(P->Vertices.size());
                P->Vertices.push_back(V);
                if (TexCoord)
                {
                    auto& UV = P->Stream(Attribute::TexCoord0).back();
                    UV[0] = (*TexCoord)[0];
                    UV[1] = (*TexCoord)[1];
                }
            }
            Check(P->Vertices.size() - Base >= 3 && P->Vertices.size() <= UINT32_MAX / sizeof(Vertex),
                  "invalid OBJ face size");
            if (Start)
            {
                P->Parts.push_back({Name, P->Indices.size(), 0});
                Start = false;
            }
            Vec3 Sum{};
            for (size_t I = Base + 2; I < P->Vertices.size(); ++I)
            {
                auto V = FaceVector(P->Vertices[Base].Position, P->Vertices[I - 1].Position, P->Vertices[I].Position);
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

// Mesh 内部存储独立于 GPU 顶点布局；缺失通道默认填 0（颜色通道填 1），由传入的 VertexLayout 决定顺序、编码和步长。
// 当 Skin 为 true 时，额外将 5~8 号骨骼索引/权重打包至 TexCoord6 / TexCoord7。
std::string Pack(const Mesh& M, const bgfx::VertexLayout& L, bool Skin)
{
    auto Stride = L.getStride();
    Check(Stride && M.Vertices.size() <= UINT32_MAX / Stride, "packed mesh too large");
    std::string Data(M.Vertices.size() * Stride, '\0');
    for (unsigned K = 0; K < Attribute::Count; ++K)
    {
        auto Id = Attribute::Enum(K);
        if (!L.has(Id))
            continue;
        auto It = M.Channels.find(Id);
        for (size_t I = 0; I < M.Vertices.size(); ++I)
        {
            std::array<float, 4> V{};
            if (Id == Attribute::Position || Id == Attribute::Normal)
            {
                auto& XYZ = Id == Attribute::Position ? M.Vertices[I].Position : M.Vertices[I].Normal;
                std::copy(XYZ.begin(), XYZ.end(), V.begin());
                if (Id == Attribute::Position)
                    V[3] = 1;
            }
            else if (Skin && (Id == Attribute::TexCoord6 || Id == Attribute::TexCoord7))
            {
                const auto& Extra = Id == Attribute::TexCoord6 ? M.ExtraJoints : M.ExtraWeights;
                if (I < Extra.size())
                    V = Extra[I];
            }
            else if (It != M.Channels.end() && I < It->second.size())
            {
                V = It->second[I];
            }
            else if (Id >= Attribute::Color0 && Id <= Attribute::Color3)
            {
                V.fill(1);
            }
            bgfx::vertexPack(V.data(), Id != Attribute::Indices, Id, L, Data.data(), uint32_t(I));
        }
    }
    return Data;
}

template <size_t K> Value Numbers(Frame& F, const std::array<float, K>& V)
{
    auto A = F.Machine().CreateArray(F.Machine().PrimitiveDescriptor(ValueType::Number));
    for (auto X : V)
        A->AppendArray(N(X));
    return Value::FromScript(A);
}
} // namespace

// 向 NativeRegistry 导出 SubMesh、MaterialInfo、Bounds 与 Mesh 类，并触发 glTF 文档绑定注册。
void ExportMesh(NativeRegistry& R)
{
    auto Part = R.Class<SubMesh>("SubMesh");
    Part.Property("Name", T::String, [](const auto& V) { return Value::String(V.Name); });
    Part.Property("FirstIndex", T::Number, [](const auto& V) { return Value::Number(V.First); });
    Part.Property("IndexCount", T::Number, [](const auto& V) { return Value::Number(V.Count); });
    Part.Property("MaterialIndex", T::Number, [](const auto& V) { return Value::Number(V.Material); });

    struct MaterialInfo
    {
        Material Source;
        Value BaseColor;
    };

    auto Info = R.Class<MaterialInfo>("MaterialInfo");
    Info.Property("Name", T::String, [](const auto& V) { return Value::String(V.Source.Name); });
    Info.Property("BaseColor", Info.Type("Array<number>"), [](const auto& V) { return V.BaseColor; });
    Info.Property("Metallic", T::Number, [](const auto& V) { return Value::Number(V.Source.Metallic); });
    Info.Property("Roughness", T::Number, [](const auto& V) { return Value::Number(V.Source.Roughness); });
    Info.Property("BaseColorTexture", T::Number, [](const auto& V) { return Value::Number(V.Source.Texture); });

    struct Bounds
    {
        Value Min, Max;
    };

    auto Box = R.Class<Bounds>("Bounds");
    Box.Property("Min", Box.Type("Array<number>"), [](const Bounds& B) { return B.Min; });
    Box.Property("Max", Box.Type("Array<number>"), [](const Bounds& B) { return B.Max; });
    auto C = R.Class<Ptr<Mesh>>(Mesh::Name);
    ExportGltf(R);
    C.StaticMethod("ParseObj", {C.Key.Id, {{"text", T::String}}},
                   [](Frame& F) { return Wrap(F, ParseObj(F.Argument(0).AsString())); });
    C.StaticMethod("ParseGltf", {C.Key.Id, {{"bytesOrText", T::Dynamic}, {"baseDir", T::String, Value::String("")}}},
                   [](Frame& F)
                   {
                       auto& V = F.Argument(0);
                       return Wrap(F, ParseGltf(V.GetType() == ValueType::String ? V.AsString() : Bytes(V),
                                                AssetPath(F.ArgumentOrDefault(1).AsString())));
                   });
    C.StaticMethod("Load", {C.Key.Id, {{"path", T::String}}},
                   [](Frame& F)
                   {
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
    C.Property("Is32BitIndex", T::Bool, [](auto& P) { return Value::Bool(P->Vertices.size() > 65536); });
    C.Property("MorphCount", T::Number, [](auto& P) { return N(P->Targets.size()); });
    C.Property("RequiredJoints", T::Number, [](auto& P) { return N(P->RequiredJoints); });
    Method(C, "HasAttribute", {T::Bool, {{"semantic", T::String}}},
           [](Mesh& P, Frame& F)
           {
               auto Id = VertexSemantic(F.Argument(0).AsString());
               return Value::Bool(Id == Attribute::Position || Id == Attribute::Normal || P.Channels.contains(Id));
           });
    Method(C, "PackVertices", {T::Buffer, {{"layout", Key<Layout>().Id}, {"skinExtras", T::Bool, Value::Bool(false)}}},
           [](Mesh& P, Frame& F)
           {
               auto L = Get<Layout>(F, F.Argument(0));
               return ByteBufferLibrary(F.Machine()).Create(Pack(P, L->Data, F.ArgumentOrDefault(1).AsBool()));
           });
    Method(C, "PackMorphTargets", {T::Buffer, {{"rowWidth", T::Number}}},
           [](Mesh& P, Frame& F)
           {
               auto Width = UInt(F.Argument(0), 1, UINT16_MAX);
               uint64_t Texels = uint64_t(P.Vertices.size()) * P.Targets.size() * 3;
               auto Length = (Texels + Width - 1) / Width * Width * 16;
               Check(Length <= UINT32_MAX, "morph texture too large");
               std::string Bytes(size_t(Length), '\0');
               size_t Offset = 0;
               for (auto& Target : P.Targets)
               {
                   for (auto& V : Target)
                   {
                       for (auto* Delta : {&V.Position, &V.Normal, &V.Tangent})
                       {
                           std::memcpy(Bytes.data() + Offset, Delta->data(), sizeof(Vec3));
                           Offset += 16;
                       }
                   }
               }
               return ByteBufferLibrary(F.Machine()).Create(Bytes);
           });
    Method(C, "GetIndices", {T::Buffer, {}},
           [](Mesh& P, Frame& F)
           {
               std::string Data;
               bool Wide = P.Vertices.size() > 65536;
               Data.reserve(P.Indices.size() * (Wide ? 4 : 2));
               for (auto I : P.Indices)
               {
                   if (Wide)
                       Data.append(reinterpret_cast<const char*>(&I), 4);
                   else
                   {
                       uint16_t Small = uint16_t(I);
                       Data.append(reinterpret_cast<const char*>(&Small), 2);
                   }
               }
               return ByteBufferLibrary(F.Machine()).Create(std::move(Data));
           });
    Method(C, "GetSubMeshes", {C.Type("Array<SubMesh>"), {}},
           [Key = Part.Key](Mesh& P, Frame& F)
           {
               auto A = F.Machine().CreateArray(F.Machine().NativeDescriptor(Key.Id));
               for (auto& S : P.Parts)
                   A->AppendArray(Key.In(F.Machine()).New(S));
               return Value::FromScript(A);
           });
    Method(C, "GetMaterials", {C.Type("Array<MaterialInfo>"), {}},
           [Key = Info.Key](Mesh& P, Frame& F)
           {
               auto A = F.Machine().CreateArray(F.Machine().NativeDescriptor(Key.Id));
               if (!P.Materials)
                   return Value::FromScript(A);
               for (auto& M : *P.Materials)
               {
                   auto Color = Numbers(F, M.Color);
                   auto Item = Key.In(F.Machine()).New(MaterialInfo{M, Color});
                   Item.AsNativeObject()->SetGcVisibleMember("BaseColor", Color);
                   A->AppendArray(Item);
               }
               return Value::FromScript(A);
           });
    Method(C, "GetBounds", {Box.Key.Id, {}},
           [Key = Box.Key](Mesh& P, Frame& F)
           {
               auto Min = P.Vertices.front().Position, Max = Min;
               for (auto& V : P.Vertices)
                   for (int I = 0; I < 3; ++I)
                   {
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
