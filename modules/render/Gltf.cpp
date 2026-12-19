// 实现 glTF 2.0 / GLB 场景文档解析与异步加载，支持稀疏访问器、骨骼蒙皮（最多 8 权重）、变形目标、
// PBR 材质、EXT/KHR_meshopt_compression 解压与 KHR_draco_mesh_compression 动态解码，并导出 GltfDocument / GltfLoad。
#include "Mesh.hpp"
#include "../ScriptJson.hpp"
#include <cstring>
#include <future>
#include <atomic>
#include <meshoptimizer/src/meshoptimizer.h>
#include "Codec.hpp"

namespace Feather::Render
{
namespace
{
using Protocol::Json;

const Json& FieldOf(const Json& J, const char* K)
{
    return J.Members().at(K);
}

const Json* Optional(const Json& J, const char* K)
{
    return Protocol::Find(J.Members(), K);
}

uint32_t Integer(const Json& J)
{
    auto V = J.Number();
    Check(V >= 0 && V <= UINT32_MAX && V == std::trunc(V), "invalid glTF integer");
    return uint32_t(V);
}

uint32_t Number(const Json& J, const char* K, uint32_t Default = 0)
{
    auto V = Optional(J, K);
    return V ? Integer(*V) : Default;
}

std::string Name(const Json& J)
{
    auto V = Optional(J, "name");
    return V ? V->String() : "";
}

uint32_t Word(std::string_view S, size_t Pos)
{
    Check(Pos <= S.size() && S.size() - Pos >= 4, "truncated GLB");
    auto B = reinterpret_cast<const unsigned char*>(S.data() + Pos);
    return B[0] | (uint32_t(B[1]) << 8) | (uint32_t(B[2]) << 16) | (uint32_t(B[3]) << 24);
}

std::string Base64(std::string_view S)
{
    constexpr std::string_view Alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    Check(S.size() % 4 == 0, "invalid base64 length");
    std::string Out;
    uint32_t Bits = 0;
    int Available = 0;
    for (size_t I = 0; I < S.size(); ++I)
    {
        if (S[I] == '=')
        {
            Check((I % 4 == 3 || (I % 4 == 2 && S.back() == '=')) && S.size() - I <= 2, "invalid base64 padding");
            break;
        }
        auto D = Alphabet.find(S[I]);
        Check(D != S.npos, "invalid base64 digit");
        Bits = (Bits << 6) | uint32_t(D);
        Available += 6;
        if (Available >= 8)
        {
            Available -= 8;
            Out.push_back(char(Bits >> Available));
        }
    }
    return Out;
}

std::filesystem::path RelativeUri(std::string_view Uri)
{
    std::string Path;
    for (size_t I = 0; I < Uri.size(); ++I)
    {
        if (Uri[I] != '%')
        {
            Path.push_back(Uri[I]);
            continue;
        }
        Check(I + 2 < Uri.size(), "invalid percent escape");
        int N = 0;
        for (int K = 0; K < 2; ++K)
        {
            char C = Uri[++I];
            int D = C >= '0' && C <= '9' ? C - '0' : std::tolower(static_cast<unsigned char>(C)) - 'a' + 10;
            Check(std::isxdigit(static_cast<unsigned char>(C)) != 0, "invalid percent escape");
            N = N * 16 + D;
        }
        Path.push_back(char(N));
    }
    auto P = AssetPath(Path);
    Check(!P.has_root_path() && Path.find(':') == Path.npos, "expected relative asset URI");
    return P;
}

std::string ReadUri(std::string_view Uri, const std::filesystem::path& Dir)
{
    if (!Uri.starts_with("data:"))
        return ReadAsset(Dir / RelativeUri(Uri));
    auto Comma = Uri.find(',');
    Check(Comma != Uri.npos && Uri.substr(0, Comma).ends_with(";base64"), "expected base64 data URI");
    return Base64(Uri.substr(Comma + 1));
}

const Json* Extension(const Json& J, const char* Name)
{
    auto E = Optional(J, "extensions");
    return E ? Optional(*E, Name) : nullptr;
}

const Json* Meshopt(const Json& J)
{
    auto E = Extension(J, "EXT_meshopt_compression");
    return E ? E : Extension(J, "KHR_meshopt_compression");
}

// 解码 EXT_meshopt_compression / KHR_meshopt_compression 压缩的 bufferView，支持属性滤波器还原与索引解压。
std::string DecodeView(const Json& V, const Json& E, const std::vector<std::string>& Buffers)
{
    const auto& Source = Buffers.at(Integer(FieldOf(E, "buffer")));
    auto Offset = Number(E, "byteOffset"), Bytes = Number(E, "byteLength");
    auto Count = Number(E, "count"), Stride = Number(E, "byteStride");
    Check(Bytes && uint64_t(Offset) + Bytes <= Source.size(), "invalid meshopt source range");
    Check(Count && Stride && uint64_t(Count) * Stride == Number(V, "byteLength") &&
              Stride == Number(V, "byteStride", Stride) && uint64_t(Count) * Stride <= 512 * 1024 * 1024,
          "invalid meshopt view size");
    const auto* Input = reinterpret_cast<const unsigned char*>(Source.data() + Offset);
    const auto& Mode = FieldOf(E, "mode").String();
    auto Filter = Optional(E, "filter") ? FieldOf(E, "filter").String() : "NONE";
    std::string Out(size_t(Count) * Stride, 0);
    auto P = Out.data();
    if (Mode == "ATTRIBUTES")
    {
        Check(Stride <= 256 && Stride % 4 == 0, "invalid meshopt vertex stride");
        Check(!meshopt_decodeVertexBuffer(P, Count, Stride, Input, Bytes), "invalid meshopt vertices");
        if (Filter == "OCTAHEDRAL" && (Stride == 4 || Stride == 8))
            meshopt_decodeFilterOct(P, Count, Stride);
        else if (Filter == "QUATERNION" && Stride == 8)
            meshopt_decodeFilterQuat(P, Count, Stride);
        else if (Filter == "EXPONENTIAL")
            meshopt_decodeFilterExp(P, Count, Stride);
        else if (Filter == "COLOR" && (Stride == 4 || Stride == 8))
            meshopt_decodeFilterColor(P, Count, Stride);
        else
            Check(Filter == "NONE", "invalid meshopt attribute filter");
    }
    else
    {
        Check((Stride == 2 || Stride == 4) && Filter == "NONE", "invalid meshopt index layout");
        if (Mode == "TRIANGLES")
        {
            Check(Count % 3 == 0 && !meshopt_decodeIndexBuffer(P, Count, Stride, Input, Bytes),
                  "invalid meshopt triangles");
        }
        else
        {
            Check(Mode == "INDICES" && !meshopt_decodeIndexSequence(P, Count, Stride, Input, Bytes),
                  "invalid meshopt indices");
        }
    }
    return Out;
}

// glTF/GLB 原始数据读取器：解析 JSON 与 BIN 块、加载外部/data URI 缓冲，并预处理 meshopt 与 Draco 压缩数据。
struct Reader
{
    Json Root;
    std::vector<std::string> Buffers;
    std::map<uint32_t, std::string> Views, Attributes;

    Reader(const std::string& Input, const std::filesystem::path& Dir, const std::atomic<bool>* Cancelled = nullptr)
    {
        auto CheckCancelled = [&]
        {
            Check(!Cancelled || !Cancelled->load(), "glTF load cancelled");
        };
        std::string_view Text = Input, Bin;
        if (Text.starts_with("glTF"))
        {
            Check(Word(Input, 4) == 2 && Word(Input, 8) == Input.size(), "invalid GLB header");
            for (size_t Pos = 12; Pos < Input.size();)
            {
                auto Size = Word(Input, Pos), Kind = Word(Input, Pos + 4);
                Check(Size % 4 == 0 && Size <= Input.size() - Pos - 8, "invalid GLB chunk");
                auto Data = std::string_view(Input).substr(Pos + 8, Size);
                if (Pos == 12)
                {
                    Check(Kind == 0x4e4f534a, "expected GLB JSON");
                    Text = Data;
                }
                else if (Kind == 0x004e4942)
                {
                    Check(Bin.data() == nullptr, "duplicate GLB BIN");
                    Bin = Data;
                }
                Pos += 8 + Size;
            }
        }
        Root = Protocol::ParseJson(Text);
        Check(FieldOf(FieldOf(Root, "asset"), "version").String() == "2.0", "expected glTF 2.0");
        auto List = Optional(Root, "buffers");
        if (!List)
            return;
        for (auto& B : List->Items())
        {
            CheckCancelled();
            std::string Data;
            if (auto U = Optional(B, "uri"))
            {
                Data = ReadUri(U->String(), Dir);
            }
            else
            {
                if (!Buffers.empty() || !Bin.data())
                {
                    auto Fallback = Meshopt(B);
                    bool Placeholder =
                        Fallback && Optional(*Fallback, "fallback") && FieldOf(*Fallback, "fallback").Bool();
                    if (auto Views = Optional(Root, "bufferViews"))
                        for (auto& V : Views->Items())
                            if (Number(V, "buffer") == Buffers.size() && Meshopt(V))
                                Placeholder = true;
                    Check(Placeholder, "missing glTF buffer URI");
                    Buffers.emplace_back();
                    continue;
                }
                Data = Bin;
            }
            auto Length = Integer(FieldOf(B, "byteLength"));
            Check(Data.size() >= Length, "truncated glTF buffer");
            Data.resize(Length);
            Buffers.push_back(std::move(Data));
        }
        if (auto List = Optional(Root, "bufferViews"))
        {
            uint32_t I = 0;
            for (auto& V : List->Items())
            {
                CheckCancelled();
                if (auto E = Meshopt(V))
                    Views.emplace(I, DecodeView(V, *E, Buffers));
                ++I;
            }
        }
        if (auto Meshes = Optional(Root, "meshes"))
            for (auto& M : Meshes->Items())
                for (auto& P : FieldOf(M, "primitives").Items())
                    if (auto E = Extension(P, "KHR_draco_mesh_compression"))
                    {
                        CheckCancelled();
                        DecodeDraco(P, *E);
                    }
    }

    // 通过外部 bf_intern_draco_bridge.dll 解码 KHR_draco_mesh_compression 图元的索引与顶点属性。
    void DecodeDraco(const Json& P, const Json& E)
    {
        Check(Number(P, "mode", 4) == 4, "Draco requires TRIANGLES");
        static const Codec Lib("bf_intern_draco_bridge.dll",
                               "Draco decoder unavailable: set FEATHER_RENDER_CODECS to an absolute folder with "
                               "bf_intern_draco_bridge.dll and draco.dll");
        auto Release = Lib.Function<void(void*)>("decoderRelease");
        std::unique_ptr<void, decltype(Release)> Handle(Lib.Function<void*()>("decoderCreate")(), Release);
        auto D = Handle.get();
        auto Input = View(FieldOf(E, "bufferView"));
        Check(D && Lib.Function<bool(void*, const void*, size_t)>("decoderDecode")(D, Input.data(), Input.size()),
              "invalid Draco mesh");
        auto Points = Lib.Function<uint32_t(void*)>("decoderGetVertexCount")(D);
        auto Indices = Lib.Function<uint32_t(void*)>("decoderGetIndexCount")(D);
        auto Store = [&](const Json& Index, uint32_t Id, bool Faces)
        {
            const auto& A = Entry("accessors", Index);
            auto Type = Integer(FieldOf(A, "componentType"));
            auto Shape = FieldOf(A, "type").String();
            auto Count = Number(A, "count");
            auto Width = Choice<unsigned>(Shape, {{"SCALAR", 1}, {"VEC2", 2}, {"VEC3", 3}, {"VEC4", 4}});
            Check(Count && Count == (Faces ? Indices : Points), "Draco accessor count mismatch");
            Check(Faces ? Width == 1 && (Type == 5121 || Type == 5123 || Type == 5125)
                        : (Type >= 5120 && Type <= 5123) || Type == 5126,
                  "invalid Draco component type");
            auto Size = uint64_t(Count) * Width * (Type <= 5121 ? 1 : Type <= 5123 ? 2 : 4);
            Check(Size <= 512 * 1024 * 1024, "Draco accessor too large");
            std::string Out(size_t(Size), 0);
            if (Faces)
            {
                Check(Lib.Function<bool(void*, size_t)>("decoderReadIndices")(D, Type) &&
                          Lib.Function<size_t(void*)>("decoderGetIndicesByteLength")(D) == Size,
                      "invalid Draco indices");
                Lib.Function<void(void*, void*)>("decoderCopyIndices")(D, Out.data());
            }
            else
            {
                Check(Lib.Function<bool(void*, uint32_t, size_t, const char*)>("decoderReadAttribute")(D, Id, Type,
                                                                                                       Shape.c_str()) &&
                          Lib.Function<size_t(void*, uint32_t)>("decoderGetAttributeByteLength")(D, Id) == Size,
                      "invalid Draco attribute");
                Lib.Function<void(void*, uint32_t, void*)>("decoderCopyAttribute")(D, Id, Out.data());
            }
            auto [It, Added] = Attributes.try_emplace(Integer(Index), std::move(Out));
            Check(Added || It->second == Out, "conflicting Draco accessors");
        };
        Store(FieldOf(P, "indices"), 0, true);
        for (auto& [Name, Id] : FieldOf(E, "attributes").Members())
            Store(FieldOf(FieldOf(P, "attributes"), Name.c_str()), Integer(Id), false);
    }

    std::string_view View(const Json& Index) const
    {
        if (auto It = Views.find(Integer(Index)); It != Views.end())
            return It->second;
        auto& V = Entry("bufferViews", Index);
        auto& B = Buffers.at(Integer(FieldOf(V, "buffer")));
        auto Start = Number(V, "byteOffset"), Length = Integer(FieldOf(V, "byteLength"));
        Check(uint64_t(Start) + Length <= B.size(), "invalid glTF buffer view");
        return std::string_view(B).substr(Start, Length);
    }

    const Json& Entry(const char* K, const Json& Index) const
    {
        return FieldOf(Root, K).Items().at(Integer(Index));
    }
};

// glTF Accessor 读取视图，封装步长、归一化换算以及 sparse 稀疏覆盖查找。
struct Accessor
{
    std::string_view Data, Overrides;
    std::vector<uint32_t> SparseIndices;
    uint32_t Count, Type, Components, Size, Stride;
    bool Normalized;

    Accessor(const Reader& R, const Json& Index)
    {
        const auto& A = R.Entry("accessors", Index);
        auto Slice = [&](const Json& Source, uint64_t Length)
        {
            auto View = R.View(FieldOf(Source, "bufferView"));
            auto Offset = Number(Source, "byteOffset");
            Check(Offset <= View.size() && Length <= View.size() - Offset, "glTF accessor outside buffer view");
            return View.substr(Offset, size_t(Length));
        };
        Count = Integer(FieldOf(A, "count"));
        Type = Integer(FieldOf(A, "componentType"));
        Components = Choice<unsigned>(FieldOf(A, "type").String(),
                                      {{"SCALAR", 1}, {"VEC2", 2}, {"VEC3", 3}, {"VEC4", 4}, {"MAT4", 16}});
        switch (Type)
        {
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
        if (Components == 16)
            Check(Type == 5126, "expected float MAT4 accessor");
        Check(Count > 0, "empty glTF accessor");
        Stride = Components * Size;
        if (auto It = R.Attributes.find(Integer(Index)); It != R.Attributes.end())
        {
            Data = It->second;
            Check(Data.size() == uint64_t(Count) * Stride, "invalid Draco accessor size");
        }
        else if (auto View = Optional(A, "bufferView"))
        {
            Stride = Number(R.Entry("bufferViews", *View), "byteStride", Stride);
            Check(Stride >= Components * Size, "invalid glTF stride");
            Data = Slice(A, uint64_t(Count - 1) * Stride + Components * Size);
        }
        else
        {
            Check(Number(A, "byteOffset") == 0, "glTF accessor offset without a buffer view");
        }
        if (auto Sparse = Optional(A, "sparse"))
        {
            auto N = Integer(FieldOf(*Sparse, "count"));
            Check(N && N <= Count, "invalid glTF sparse count");
            const auto& Indices = FieldOf(*Sparse, "indices");
            auto Code = Integer(FieldOf(Indices, "componentType"));
            Check(Code == 5121 || Code == 5123 || Code == 5125, "invalid glTF sparse index type");
            unsigned Width = Code == 5121 ? 1 : Code == 5123 ? 2 : 4;
            auto Bytes = Slice(Indices, uint64_t(N) * Width);
            Overrides = Slice(FieldOf(*Sparse, "values"), uint64_t(N) * Components * Size);
            SparseIndices.reserve(N);
            for (size_t I = 0; I < N; ++I)
            {
                uint32_t Id = 0;
                std::memcpy(&Id, Bytes.data() + I * Width, Width);
                Check(Id < Count && (!I || Id > SparseIndices.back()), "invalid glTF sparse index");
                SparseIndices.push_back(Id);
            }
        }
        auto Flag = Optional(A, "normalized");
        Normalized = Flag && Flag->Bool();
    }

    double Read(size_t I, unsigned J) const
    {
        const char* P = Data.empty() ? nullptr : Data.data() + I * Stride;
        if (!SparseIndices.empty())
        {
            auto It = std::lower_bound(SparseIndices.begin(), SparseIndices.end(), I);
            if (It != SparseIndices.end() && *It == I)
                P = Overrides.data() + (It - SparseIndices.begin()) * Components * Size;
        }
        if (!P)
            return 0;
        P += J * Size;
        auto Scalar = [&]<class T>(T)
        {
            T V;
            std::memcpy(&V, P, sizeof(V));
            return double(V);
        };
        switch (Type)
        {
        case 5120:
        {
            auto V = Scalar(int8_t{});
            return Normalized ? std::max(-1., V / 127) : V;
        }
        case 5121:
            return Scalar(uint8_t{}) / (Normalized ? 255 : 1);
        case 5122:
        {
            auto V = Scalar(int16_t{});
            return Normalized ? std::max(-1., V / 32767) : V;
        }
        case 5123:
            return Scalar(uint16_t{}) / (Normalized ? 65535 : 1);
        case 5125:
            return Scalar(uint32_t{});
        default:
        {
            auto V = Scalar(float{});
            Check(std::isfinite(V), "invalid glTF float");
            return V;
        }
        }
    }
};

// 将单个 glTF primitive 的顶点属性、蒙皮权重、变形目标、索引（三角列表/带/扇）与自动法线追加到目标 Mesh。
void Primitive(Mesh& M, const Reader& R, const Json& P, const std::string& Label)
{
    auto Mode = Number(P, "mode", 4);
    Check(Mode >= 4 && Mode <= 6, "expected glTF triangles, triangle strip or fan");
    const auto& Attr = FieldOf(P, "attributes");
    Accessor Pos(R, FieldOf(Attr, "POSITION"));
    Check(Pos.Components == 3 && Pos.Type == 5126, "invalid POSITION accessor");
    size_t Base = M.Vertices.size();
    Check(uint64_t(Base) + Pos.Count <= UINT32_MAX / sizeof(Vertex), "mesh too large");
    M.Vertices.resize(Base + Pos.Count);
    auto CopyAttr = [&](const Accessor& A, auto Member, unsigned Min, unsigned Max)
    {
        Check(A.Count == Pos.Count && A.Components >= Min && A.Components <= Max, "incompatible glTF attribute");
        for (size_t I = 0; I < A.Count; ++I)
            for (unsigned J = 0; J < A.Components; ++J)
                (M.Vertices[Base + I].*Member)[J] = float(A.Read(I, J));
    };
    CopyAttr(Pos, &Vertex::Position, 3, 3);
    auto Norm = Optional(Attr, "NORMAL");
    if (Norm)
        CopyAttr(Accessor(R, *Norm), &Vertex::Normal, 3, 3);
    auto CopyStream = [&](const Json* Index, Attribute::Enum Id, unsigned Width, Channel* Extra = nullptr)
    {
        if (!Index)
            return;
        Accessor A(R, *Index);
        bool Color = Id >= Attribute::Color0 && Id <= Attribute::Color3;
        Check(A.Count == Pos.Count && (A.Components == Width || (Color && A.Components == 3)),
              "invalid glTF channel dimensions");
        if (Id == Attribute::Indices)
            Check(!A.Normalized && (A.Type == 5121 || A.Type == 5123), "invalid glTF joints");
        if (Id == Attribute::Weight)
            Check(A.Type == 5126 || ((A.Type == 5121 || A.Type == 5123) && A.Normalized), "invalid glTF weights");
        auto& Out = Extra ? *Extra : M.Stream(Id);
        Out.resize(M.Vertices.size());
        for (size_t I = 0; I < A.Count; ++I)
            for (unsigned J = 0; J < A.Components; ++J)
                Out[Base + I][J] = float(A.Read(I, J));
    };
    CopyStream(Optional(Attr, "TANGENT"), Attribute::Tangent, 4);
    for (int I = 0; I < 8; ++I)
        CopyStream(Optional(Attr, ("TEXCOORD_" + std::to_string(I)).c_str()), Attribute::Enum(Attribute::TexCoord0 + I),
                   2);
    for (int I = 0; I < 4; ++I)
        CopyStream(Optional(Attr, ("COLOR_" + std::to_string(I)).c_str()), Attribute::Enum(Attribute::Color0 + I), 4);
    auto Joints = Optional(Attr, "JOINTS_0"), Weights = Optional(Attr, "WEIGHTS_0");
    auto More = Optional(Attr, "JOINTS_1"), MoreWeights = Optional(Attr, "WEIGHTS_1");
    Check(bool(Joints) == bool(Weights), "expected both JOINTS_0 and WEIGHTS_0");
    Check(bool(More) == bool(MoreWeights) && (!More || Joints), "invalid second set of skin influences");
    Check(!Optional(Attr, "JOINTS_2") && !Optional(Attr, "WEIGHTS_2"), "at most eight influences per vertex");
    if (Joints)
    {
        CopyStream(Joints, Attribute::Indices, 4);
        CopyStream(Weights, Attribute::Weight, 4);
        CopyStream(More, Attribute::Indices, 4, &M.ExtraJoints);
        CopyStream(MoreWeights, Attribute::Weight, 4, &M.ExtraWeights);
        auto& IDs = M.Stream(Attribute::Indices);
        auto& Blend = M.Stream(Attribute::Weight);
        for (size_t I = Base; I < M.Vertices.size(); ++I)
        {
            float Sum = 0;
            auto Accumulate = [&](Channel& Ids, Channel& Weights)
            {
                for (unsigned K = 0; K < 4; ++K)
                {
                    float W = Weights[I][K];
                    Check(W >= 0 && W <= 1, "invalid skin weight");
                    if (W == 0)
                        Ids[I][K] = 0;
                    M.RequiredJoints = std::max(M.RequiredJoints, uint32_t(Ids[I][K]) + 1);
                    Sum += W;
                }
            };
            Accumulate(IDs, Blend);
            if (More)
                Accumulate(M.ExtraJoints, M.ExtraWeights);
            Check(Sum > 0, "empty glTF skin weights");
            for (auto& W : Blend[I])
                W /= Sum;
            if (More)
                for (auto& W : M.ExtraWeights[I])
                    W /= Sum;
        }
    }
    auto Targets = Optional(P, "targets");
    size_t TargetCount = Targets ? Targets->Items().size() : 0;
    if (Base)
        Check(M.Targets.size() == TargetCount, "inconsistent morph target counts");
    Check(!TargetCount || M.Vertices.size() <= UINT32_MAX / 48 / TargetCount, "morph data too large");
    M.Targets.resize(TargetCount);
    for (size_t T = 0; T < TargetCount; ++T)
    {
        auto& Target = Targets->Items()[T];
        auto& Delta = M.Targets[T];
        Delta.resize(M.Vertices.size());
        auto CopyDelta = [&](const char* Name, auto Member)
        {
            auto Index = Optional(Target, Name);
            if (!Index)
                return;
            Accessor A(R, *Index);
            Check(A.Count == Pos.Count && A.Type == 5126 && A.Components == 3, "invalid glTF morph delta");
            for (size_t I = 0; I < A.Count; ++I)
                for (unsigned J = 0; J < 3; ++J)
                    (Delta[Base + I].*Member)[J] = float(A.Read(I, J));
        };
        CopyDelta("POSITION", &MorphDelta::Position);
        CopyDelta("NORMAL", &MorphDelta::Normal);
        CopyDelta("TANGENT", &MorphDelta::Tangent);
    }
    auto First = M.Indices.size();
    std::vector<uint32_t> Sequence;
    if (auto Id = Optional(P, "indices"))
    {
        Accessor A(R, *Id);
        Check(A.Components == 1 && !A.Normalized && (A.Type == 5121 || A.Type == 5123 || A.Type == 5125),
              "invalid index accessor");
        for (size_t I = 0; I < A.Count; ++I)
        {
            auto V = uint32_t(A.Read(I, 0));
            Check(V < Pos.Count, "glTF index out of range");
            Sequence.push_back(uint32_t(Base) + V);
        }
    }
    else
        for (uint32_t I = 0; I < Pos.Count; ++I)
            Sequence.push_back(uint32_t(Base) + I);
    Check(Sequence.size() >= 3, "incomplete glTF triangle");
    if (Mode == 4)
    {
        Check(Sequence.size() % 3 == 0, "incomplete glTF triangle list");
        M.Indices.insert(M.Indices.end(), Sequence.begin(), Sequence.end());
    }
    else
    {
        for (size_t I = 2; I < Sequence.size(); ++I)
        {
            auto A = Mode == 6 ? Sequence.front() : Sequence[I - 2];
            auto B = Sequence[I - 1];
            if (Mode == 5 && I % 2)
                std::swap(A, B);
            M.Indices.insert(M.Indices.end(), {A, B, Sequence[I]});
        }
    }
    auto Count = M.Indices.size() - First;
    if (!Norm)
    {
        for (size_t I = First; I < M.Indices.size(); I += 3)
        {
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
    if (auto V = Optional(P, "material"))
    {
        auto I = Integer(*V);
        Check(I < M.Materials->size(), "invalid material index");
        Mat = int(I);
    }
    M.Parts.push_back({Label, First, Count, Mat});
}

Ptr<const std::vector<Material>> ReadMaterials(const Reader& R)
{
    auto Result = std::make_shared<std::vector<Material>>();
    if (auto Materials = Optional(R.Root, "materials"))
        for (auto& J : Materials->Items())
        {
            Material Mat;
            Mat.Name = Name(J);
            if (auto P = Optional(J, "pbrMetallicRoughness"))
            {
                if (auto V = Optional(*P, "baseColorFactor"))
                {
                    Check(V->Items().size() == 4, "invalid baseColorFactor");
                    for (int I = 0; I < 4; ++I)
                        Mat.Color[I] = float(V->Items()[I].Number());
                }
                if (auto V = Optional(*P, "metallicFactor"))
                    Mat.Metallic = float(V->Number());
                if (auto V = Optional(*P, "roughnessFactor"))
                    Mat.Roughness = float(V->Number());
                if (auto V = Optional(*P, "baseColorTexture"))
                {
                    auto& Id = FieldOf(*V, "index");
                    R.Entry("textures", Id);
                    Mat.Texture = int(Integer(Id));
                }
            }
            Result->push_back(std::move(Mat));
        }
    return Result;
}

Ptr<Mesh> BuildMesh(const Reader& R, Ptr<const std::vector<Material>> Materials, std::optional<size_t> Index)
{
    auto M = std::make_shared<Mesh>();
    M->Materials = std::move(Materials);
    auto Append = [&](const Json& J)
    {
        for (auto& P : FieldOf(J, "primitives").Items())
            Primitive(*M, R, P, Name(J));
    };
    const auto& Meshes = FieldOf(R.Root, "meshes").Items();
    if (Index)
    {
        Check(*Index < Meshes.size(), "invalid glTF mesh index");
        Append(Meshes[*Index]);
    }
    else
    {
        for (auto& J : Meshes)
            Append(J);
    }
    Check(!M->Indices.empty(), "glTF contains no triangles");
    return M;
}

// 持有已解析的 glTF 2.0 文档、材质表及可选的预解码网格/图像缓存。
struct Document
{
    static constexpr auto Name = "GltfDocument";
    std::filesystem::path Directory;
    Reader Source;
    Ptr<const std::vector<Material>> Materials;

    Document(const std::string& Input, std::filesystem::path Dir, const std::atomic<bool>* Cancelled = nullptr)
        : Directory(std::move(Dir)), Source(Input, Directory, Cancelled), Materials(ReadMaterials(Source))
    {
    }

    std::vector<Ptr<Mesh>> Meshes;
    std::vector<std::string> Images;
    std::vector<Ptr<Image>> Decoded;

    Ptr<Image> ImageAt(size_t Index)
    {
        if (Index < Decoded.size() && Decoded[Index])
        {
            // 每张预解码图像仅移交一次，避免后续请求共享同一份可变像素缓冲。
            auto Result = std::move(Decoded[Index]);
            return Result;
        }
        return DecodeImage(ImageBytes(Index), 4);
    }

    std::string ImageBytes(size_t Index) const
    {
        if (Index < this->Images.size())
            return this->Images[Index];
        const auto& Images = FieldOf(Source.Root, "images").Items();
        Check(Index < Images.size(), "invalid glTF image index");
        const auto& Image = Images[Index];
        auto Uri = Optional(Image, "uri"), View = Optional(Image, "bufferView");
        Check(bool(Uri) != bool(View), "expected a single glTF image source");
        if (Uri)
            return ReadUri(Uri->String(), Directory);
        return std::string(Source.View(*View));
    }
};

// 后台异步加载任务：仅持有 CPU 侧数据；成员声明顺序保证 Work 析构先于原子标志完成 join。
struct LoadJob
{
    static constexpr auto Name = "GltfLoad";
    std::atomic<bool> Cancelled = false;
    std::atomic<unsigned> Progress = 0;
    std::future<Ptr<Document>> Work;

    explicit LoadJob(std::filesystem::path Path)
    {
        Work = std::async(std::launch::async,
                          [this, Path = std::move(Path)]() -> Ptr<Document>
                          {
                              auto Bytes = ReadAsset(Path);
                              Progress = 10;
                              if (Cancelled)
                                  return {};
                              auto Doc = std::make_shared<Document>(Bytes, Path.parent_path(), &Cancelled);
                              Progress = 40;
                              auto Meshes = Optional(Doc->Source.Root, "meshes"),
                                   Images = Optional(Doc->Source.Root, "images");
                              size_t M = Meshes ? Meshes->Items().size() : 0, N = Images ? Images->Items().size() : 0;
                              for (size_t I = 0; I < M + N; ++I)
                              {
                                  if (Cancelled)
                                      return {};
                                  if (I < M)
                                      Doc->Meshes.push_back(BuildMesh(Doc->Source, Doc->Materials, I));
                                  else
                                  {
                                      Doc->Images.push_back(Doc->ImageBytes(I - M));
                                      const auto& ImageData = Doc->Images.back();
                                      // KTX2 的格式选择与转码依赖 GPU 能力，推迟到渲染设备线程执行。
                                      bool Regular = ImageData.starts_with("\x89PNG") ||
                                                     ImageData.starts_with("\xff\xd8") || IsJxl(ImageData);
                                      Doc->Decoded.push_back(Regular ? DecodeImage(ImageData, 4) : nullptr);
                                  }
                                  Progress = unsigned(40 + 60 * (I + 1) / (M + N));
                              }
                              Progress = 100;
                              return Doc;
                          });
    }

    ~LoadJob()
    {
        Cancelled = true;
    }

    bool Ready() const
    {
        return Work.valid() && Work.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    }
};
} // namespace

Ptr<Mesh> ParseGltf(const std::string& Input, const std::filesystem::path& Dir)
{
    Reader Source(Input, Dir);
    return BuildMesh(Source, ReadMaterials(Source), std::nullopt);
}

// 向 NativeRegistry 导出 GltfDocument 与 GltfLoad 类，支持同步解析与后台可取消异步加载。
void ExportGltf(NativeRegistry& R)
{
    auto C = R.Class<Ptr<Document>>(Document::Name);
    auto Job = R.Class<Ptr<LoadJob>>(LoadJob::Name);
    C.StaticMethod(
        "LoadAsync", {Job.Key.Id, {{"path", T::String}}}, [](Frame& F)
        { return Wrap(F, std::make_shared<LoadJob>(std::filesystem::absolute(AssetPath(F.Argument(0).AsString())))); });
    Job.Property("Progress", T::Number, [](auto& P) { return N(P->Progress.load() / 100.0); });
    Method(Job, "IsReady", {T::Bool, {}}, [](LoadJob& J, Frame&) { return Value::Bool(J.Ready()); });
    Method(Job, "Cancel", {T::Void, {}}, [](LoadJob& J, Frame&) { J.Cancelled = true; });
    Method(Job, "Take", {C.Key.Id, {}},
           [](LoadJob& J, Frame& F)
           {
               Check(!J.Cancelled, "glTF load cancelled");
               Check(J.Ready(), "glTF result pending or already taken");
               return Wrap(F, J.Work.get());
           });
    C.StaticMethod("Load", {C.Key.Id, {{"path", T::String}}},
                   [](Frame& F)
                   {
                       auto Path = AssetPath(F.Argument(0).AsString());
                       return Wrap(F, std::make_shared<Document>(ReadAsset(Path), Path.parent_path()));
                   });
    C.StaticMethod(
        "Parse", {C.Key.Id, {{"bytesOrText", T::Dynamic}, {"baseDir", T::String, Value::String("")}}},
        [](Frame& F)
        {
            auto& V = F.Argument(0);
            auto Dir = AssetPath(F.ArgumentOrDefault(1).AsString());
            return Wrap(F, std::make_shared<Document>(V.GetType() == ValueType::String ? V.AsString() : Bytes(V), Dir));
        });
    Method(C, "GetRoot", {T::Dynamic, {}},
           [](Document& Doc, Frame& F) { return ScriptJson::Decode(F.Machine(), Doc.Source.Root); });
    Method(C, "GetAccessor", {C.Type("Array<number>"), {{"index", T::Number}}},
           [](Document& Doc, Frame& F)
           {
               Accessor A(Doc.Source, Json(uint64_t(UInt(F.Argument(0)))));
               Check(uint64_t(A.Count) * A.Components <= UINT32_MAX / sizeof(Value), "glTF accessor too large");
               auto Result = F.Machine().CreateArray(F.Machine().PrimitiveDescriptor(ValueType::Number));
               for (size_t I = 0; I < A.Count; ++I)
                   for (unsigned J = 0; J < A.Components; ++J)
                       Result->AppendArray(Value::Number(A.Read(I, J)));
               return Value::FromScript(Result);
           });
    Method(C, "GetMesh", {Key<Mesh>().Id, {{"index", T::Number}}},
           [](Document& Doc, Frame& F)
           {
               size_t I = UInt(F.Argument(0));
               return Wrap(F, I < Doc.Meshes.size() ? Doc.Meshes[I] : BuildMesh(Doc.Source, Doc.Materials, I));
           });
    Method(C, "GetImage", {Key<Image>().Id, {{"index", T::Number}}},
           [](Document& Doc, Frame& F) { return Wrap(F, Doc.ImageAt(UInt(F.Argument(0)))); });
    Method(C, "GetImageBytes", {T::Buffer, {{"index", T::Number}}}, [](Document& Doc, Frame& F)
           { return ByteBufferLibrary(F.Machine()).Create(Doc.ImageBytes(UInt(F.Argument(0)))); });
}
} // namespace Feather::Render
