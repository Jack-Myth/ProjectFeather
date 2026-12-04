#include "Mesh.hpp"
#include <Feather/Protocol/Json.h>
#include <cstring>

namespace Feather::Render {
namespace {
using Protocol::Json;
const Json& FieldOf(const Json& J, const char* K) {
    return J.Members().at(K);
}
const Json* Optional(const Json& J, const char* K) {
    return Protocol::Find(J.Members(), K);
}
uint32_t Integer(const Json& J) {
    auto V = J.Number();
    Check(V >= 0 && V <= UINT32_MAX && V == std::trunc(V), "invalid glTF integer");
    return uint32_t(V);
}
uint32_t Number(const Json& J, const char* K, uint32_t Default = 0) {
    auto V = Optional(J, K);
    return V ? Integer(*V) : Default;
}
std::string Name(const Json& J) {
    auto V = Optional(J, "name");
    return V ? V->String() : "";
}
uint32_t Word(std::string_view S, size_t Pos) {
    Check(Pos <= S.size() && S.size() - Pos >= 4, "truncated GLB");
    auto B = reinterpret_cast<const unsigned char*>(S.data() + Pos);
    return B[0] | (uint32_t(B[1]) << 8) | (uint32_t(B[2]) << 16) | (uint32_t(B[3]) << 24);
}
std::string Base64(std::string_view S) {
    constexpr std::string_view Alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    Check(S.size() % 4 == 0, "invalid base64 length");
    std::string Out;
    uint32_t Bits = 0;
    int Available = 0;
    for (size_t I = 0; I < S.size(); ++I) {
        if (S[I] == '=') {
            Check((I % 4 == 3 || (I % 4 == 2 && S.back() == '=')) && S.size() - I <= 2,
                  "invalid base64 padding");
            break;
        }
        auto D = Alphabet.find(S[I]);
        Check(D != S.npos, "invalid base64 digit");
        Bits = (Bits << 6) | uint32_t(D);
        Available += 6;
        if (Available >= 8) {
            Available -= 8;
            Out.push_back(char(Bits >> Available));
        }
    }
    return Out;
}
std::filesystem::path RelativeUri(std::string_view Uri) {
    std::string Path;
    for (size_t I = 0; I < Uri.size(); ++I) {
        if (Uri[I] != '%') {
            Path.push_back(Uri[I]);
            continue;
        }
        Check(I + 2 < Uri.size(), "invalid percent escape");
        int N = 0;
        for (int K = 0; K < 2; ++K) {
            char C = Uri[++I];
            int D = C >= '0' && C <= '9' ? C - '0' : std::tolower(static_cast<unsigned char>(C)) - 'a' + 10;
            Check(std::isxdigit(static_cast<unsigned char>(C)) != 0, "invalid percent escape");
            N = N * 16 + D;
        }
        Path.push_back(char(N));
    }
    auto P = AssetPath(Path);
    Check(!P.has_root_path() && Path.find(':') == Path.npos, "expected relative buffer URI");
    return P;
}
struct Reader {
    Json Root;
    std::vector<std::string> Buffers;
    Reader(const std::string& Input, const std::filesystem::path& Dir) {
        std::string_view Text = Input, Bin;
        if (Text.starts_with("glTF")) {
            Check(Word(Input, 4) == 2 && Word(Input, 8) == Input.size(), "invalid GLB header");
            for (size_t Pos = 12; Pos < Input.size();) {
                auto Size = Word(Input, Pos), Kind = Word(Input, Pos + 4);
                Check(Size % 4 == 0 && Size <= Input.size() - Pos - 8, "invalid GLB chunk");
                auto Data = std::string_view(Input).substr(Pos + 8, Size);
                if (Pos == 12) {
                    Check(Kind == 0x4e4f534a, "expected GLB JSON");
                    Text = Data;
                } else if (Kind == 0x004e4942) {
                    Check(Bin.data() == nullptr, "duplicate GLB BIN");
                    Bin = Data;
                }
                Pos += 8 + Size;
            }
        }
        Root = Protocol::ParseJson(Text);
        Check(FieldOf(FieldOf(Root, "asset"), "version").String() == "2.0", "expected glTF 2.0");
        for (auto& B : FieldOf(Root, "buffers").Items()) {
            std::string Data;
            if (auto U = Optional(B, "uri")) {
                std::string_view Uri = U->String();
                if (Uri.starts_with("data:")) {
                    auto Comma = Uri.find(',');
                    Check(Comma != Uri.npos && Uri.substr(0, Comma).ends_with(";base64"),
                          "expected base64 data URI");
                    Data = Base64(Uri.substr(Comma + 1));
                } else
                    Data = ReadAsset(Dir / RelativeUri(Uri));
            } else {
                Check(Buffers.empty() && Bin.data(), "missing glTF buffer URI");
                Data = Bin;
            }
            auto Length = Integer(FieldOf(B, "byteLength"));
            Check(Data.size() >= Length, "truncated glTF buffer");
            Data.resize(Length);
            Buffers.push_back(std::move(Data));
        }
    }
    const Json& Entry(const char* K, const Json& Index) const {
        return FieldOf(Root, K).Items().at(Integer(Index));
    }
};
struct Accessor {
    std::string_view Data;
    uint32_t Count, Type, Components, Size, Stride;
    bool Normalized;
    Accessor(const Reader& R, const Json& Index) {
        const auto& A = R.Entry("accessors", Index);
        Check(!Optional(A, "sparse"), "sparse glTF accessor unsupported");
        const auto& V = R.Entry("bufferViews", FieldOf(A, "bufferView"));
        auto& B = R.Buffers.at(Integer(FieldOf(V, "buffer")));
        auto Start = Number(V, "byteOffset"), Length = Integer(FieldOf(V, "byteLength")),
             Offset = Number(A, "byteOffset");
        Check(uint64_t(Start) + Length <= B.size() && Offset <= Length, "invalid glTF buffer view");
        Data = std::string_view(B).substr(size_t(Start) + Offset, Length - Offset);
        Count = Integer(FieldOf(A, "count"));
        Type = Integer(FieldOf(A, "componentType"));
        Components = Choice<unsigned>(FieldOf(A, "type").String(),
                                      {{"SCALAR", 1}, {"VEC2", 2}, {"VEC3", 3}, {"VEC4", 4}});
        switch (Type) {
        case 5120:
        case 5121:
            Size = 1;
            break;
        case 5122:
        case 5123:
            Size = 2;
            break;
        case 5125:
        case 5126:
            Size = 4;
            break;
        default:
            throw std::invalid_argument("invalid glTF component type");
        }
        Stride = Number(V, "byteStride", Components * Size);
        Check(Count && Stride >= Components * Size &&
                  uint64_t(Count - 1) * Stride + Components * Size <= Data.size(),
              "glTF accessor outside buffer view");
        auto Flag = Optional(A, "normalized");
        Normalized = Flag && Flag->Bool();
    }
    double Read(size_t I, unsigned J) const {
        const char* P = Data.data() + I * Stride + J * Size;
        auto Scalar = [&]<class T>(T) {
            T V;
            std::memcpy(&V, P, sizeof(V));
            return double(V);
        };
        switch (Type) {
        case 5120: {
            auto V = Scalar(int8_t{});
            return Normalized ? std::max(-1., V / 127) : V;
        }
        case 5121:
            return Scalar(uint8_t{}) / (Normalized ? 255 : 1);
        case 5122: {
            auto V = Scalar(int16_t{});
            return Normalized ? std::max(-1., V / 32767) : V;
        }
        case 5123:
            return Scalar(uint16_t{}) / (Normalized ? 65535 : 1);
        case 5125:
            return Scalar(uint32_t{});
        default: {
            auto V = Scalar(float{});
            Check(std::isfinite(V), "invalid glTF float");
            return V;
        }
        }
    }
};
void Primitive(Mesh& M, const Reader& R, const Json& P, const std::string& Label) {
    auto Mode = Number(P, "mode", 4);
    Check(Mode >= 4 && Mode <= 6, "expected glTF triangles, triangle strip or fan");
    const auto& Attr = FieldOf(P, "attributes");
    Accessor Pos(R, FieldOf(Attr, "POSITION"));
    Check(Pos.Components == 3 && Pos.Type == 5126, "invalid POSITION accessor");
    size_t Base = M.Vertices.size();
    Check(uint64_t(Base) + Pos.Count <= UINT32_MAX / sizeof(Vertex), "mesh too large");
    M.Vertices.resize(Base + Pos.Count);
    auto CopyAttr = [&](const Accessor& A, auto Member, unsigned Min, unsigned Max) {
        Check(A.Count == Pos.Count && A.Components >= Min && A.Components <= Max,
              "incompatible glTF attribute");
        for (size_t I = 0; I < A.Count; ++I)
            for (unsigned J = 0; J < A.Components; ++J)
                (M.Vertices[Base + I].*Member)[J] = float(A.Read(I, J));
    };
    CopyAttr(Pos, &Vertex::Position, 3, 3);
    auto Norm = Optional(Attr, "NORMAL");
    if (Norm)
        CopyAttr(Accessor(R, *Norm), &Vertex::Normal, 3, 3);
    if (auto UV = Optional(Attr, "TEXCOORD_0"))
        CopyAttr(Accessor(R, *UV), &Vertex::UV, 2, 2);
    if (auto Color = Optional(Attr, "COLOR_0"))
        CopyAttr(Accessor(R, *Color), &Vertex::Color, 3, 4);
    auto First = M.Indices.size();
    std::vector<uint32_t> Sequence;
    if (auto Id = Optional(P, "indices")) {
        Accessor A(R, *Id);
        Check(A.Components == 1 && !A.Normalized && (A.Type == 5121 || A.Type == 5123 || A.Type == 5125),
              "invalid index accessor");
        for (size_t I = 0; I < A.Count; ++I) {
            auto V = uint32_t(A.Read(I, 0));
            Check(V < Pos.Count, "glTF index out of range");
            Sequence.push_back(uint32_t(Base) + V);
        }
    } else
        for (uint32_t I = 0; I < Pos.Count; ++I)
            Sequence.push_back(uint32_t(Base) + I);
    Check(Sequence.size() >= 3, "incomplete glTF triangle");
    if (Mode == 4) {
        Check(Sequence.size() % 3 == 0, "incomplete glTF triangle list");
        M.Indices.insert(M.Indices.end(), Sequence.begin(), Sequence.end());
    } else {
        for (size_t I = 2; I < Sequence.size(); ++I) {
            auto A = Mode == 6 ? Sequence.front() : Sequence[I - 2];
            auto B = Sequence[I - 1];
            if (Mode == 5 && I % 2)
                std::swap(A, B);
            M.Indices.insert(M.Indices.end(), {A, B, Sequence[I]});
        }
    }
    auto Count = M.Indices.size() - First;
    if (!Norm) {
        for (size_t I = First; I < M.Indices.size(); I += 3) {
            auto& A = M.Vertices[M.Indices[I]];
            auto& B = M.Vertices[M.Indices[I + 1]];
            auto& C = M.Vertices[M.Indices[I + 2]];
            auto V = FaceVector(A.Position, B.Position, C.Position);
            for (auto* Corner : {&A, &B, &C})
                for (int J = 0; J < 3; ++J)
                    Corner->Normal[J] += V[J];
        }
        for (size_t I = Base; I < M.Vertices.size(); ++I)
            M.Vertices[I].Normal = Unit(M.Vertices[I].Normal);
    }
    int Mat = -1;
    if (auto V = Optional(P, "material")) {
        auto I = Integer(*V);
        Check(I < M.Materials.size(), "invalid material index");
        Mat = int(I);
    }
    M.Parts.push_back({Label, First, Count, Mat});
}
} // namespace
Ptr<Mesh> ParseGltf(const std::string& Input, const std::filesystem::path& Dir) {
    Reader R(Input, Dir);
    auto M = std::make_shared<Mesh>();
    if (auto Materials = Optional(R.Root, "materials"))
        for (auto& J : Materials->Items()) {
            Material Mat;
            Mat.Name = Name(J);
            if (auto P = Optional(J, "pbrMetallicRoughness")) {
                if (auto V = Optional(*P, "baseColorFactor")) {
                    Check(V->Items().size() == 4, "invalid baseColorFactor");
                    for (int I = 0; I < 4; ++I)
                        Mat.Color[I] = float(V->Items()[I].Number());
                }
                if (auto V = Optional(*P, "metallicFactor"))
                    Mat.Metallic = float(V->Number());
                if (auto V = Optional(*P, "roughnessFactor"))
                    Mat.Roughness = float(V->Number());
                if (auto V = Optional(*P, "baseColorTexture")) {
                    auto& Id = FieldOf(*V, "index");
                    R.Entry("textures", Id);
                    Mat.Texture = int(Integer(Id));
                }
            }
            M->Materials.push_back(Mat);
        }
    for (auto& J : FieldOf(R.Root, "meshes").Items())
        for (auto& P : FieldOf(J, "primitives").Items())
            Primitive(*M, R, P, Name(J));
    Check(!M->Indices.empty(), "glTF contains no triangles");
    return M;
}
} // namespace Feather::Render
