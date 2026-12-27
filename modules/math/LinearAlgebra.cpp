// math 原生模块的线性代数子集：导出 Vec2、Vec3、Vec4、Quat 与列主序 Mat4 及 ByteBuffer 浮点序列化。
#include <Feather/ByteBuffer.h>
#include <Feather/NativeModule.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <numeric>

namespace Feather
{
namespace
{
using T = NativeValueType;
using Frame = NativeCallFrame;
template <size_t N> using Vector = std::array<double, N>;
using Vec3 = Vector<3>;
using Vec4 = Vector<4>;
using Matrix = Vector<16>;
using Quat = Vec4;
template <class V> using Class = NativeRegistry::ClassRegistration<V>;
template <class V> using Key = NativeRegistry::ClassKey<V>;

template <class V> const V& Arg(Frame& F, Key<V> K, size_t I)
{
    return K.In(F.Machine()).Get(F.Argument(I));
}

template <class V, class Fn>
void Method(Class<V>& C, const char* Name, NativeSignature Sig, Fn Body, RawNativeEntry Raw = nullptr)
{
    C.Method(
        Name, Sig, [K = C.Key, Body](Frame& F) { return Body(K.In(F.Machine()).Get(F.Receiver()), F); },
        NativeCallMode::Replayable, Raw);
}

// Vec4 与 Quat 共享底层 std::array<double, 4>，对 N == 4 额外校验原生类名避免混用。
template <size_t N> inline const Vector<N>* FastVec(VmValue V) noexcept
{
    auto* P = NativeClass<Vector<N>>::FastGet(V);
    if constexpr (N == 4)
        if (P && V.AsNativeObject()->GetNativeObjectType()->GetId().Name != "Vec4")
            return nullptr;
    return P;
}

template <size_t N> bool RawVecDot(Vm&, const VmValue* Args, size_t Count, VmValue& Out) noexcept
{
    if (Count != 2)
        return false;
    auto* A = FastVec<N>(Args[0]);
    auto* B = FastVec<N>(Args[1]);
    if (!A || !B)
        return false;
    double Sum = 0;
    for (size_t I = 0; I < N; ++I)
        Sum += (*A)[I] * (*B)[I];
    Out = VmValue::FromNumber(Sum);
    return true;
}

template <size_t N> bool RawVecLengthSq(Vm&, const VmValue* Args, size_t Count, VmValue& Out) noexcept
{
    if (Count != 1)
        return false;
    auto* A = FastVec<N>(Args[0]);
    if (!A)
        return false;
    double Sum = 0;
    for (size_t I = 0; I < N; ++I)
        Sum += (*A)[I] * (*A)[I];
    Out = VmValue::FromNumber(Sum);
    return true;
}

template <size_t N> bool RawVecLength(Vm&, const VmValue* Args, size_t Count, VmValue& Out) noexcept
{
    if (Count != 1)
        return false;
    auto* A = FastVec<N>(Args[0]);
    if (!A)
        return false;
    double Sum = 0;
    for (size_t I = 0; I < N; ++I)
        Sum += (*A)[I] * (*A)[I];
    Out = VmValue::FromNumber(std::sqrt(Sum));
    return true;
}

template <size_t N> bool RawVecDistance(Vm&, const VmValue* Args, size_t Count, VmValue& Out) noexcept
{
    if (Count != 2)
        return false;
    auto* A = FastVec<N>(Args[0]);
    auto* B = FastVec<N>(Args[1]);
    if (!A || !B)
        return false;
    double Sum = 0;
    for (size_t I = 0; I < N; ++I)
    {
        double D = (*A)[I] - (*B)[I];
        Sum += D * D;
    }
    Out = VmValue::FromNumber(std::sqrt(Sum));
    return true;
}

bool RawMatGet(Vm&, const VmValue* Args, size_t Count, VmValue& Out) noexcept
{
    if (Count != 3 || !Args[1].IsNumber() || !Args[2].IsNumber())
        return false;
    auto* M = NativeClass<Matrix>::FastGet(Args[0]);
    if (!M)
        return false;
    double R = Args[1].AsNumber(), C = Args[2].AsNumber();
    if (!(R >= 0 && R <= 3 && C >= 0 && C <= 3 && R == std::trunc(R) && C == std::trunc(C)))
        return false;
    Out = VmValue::FromNumber((*M)[4 * static_cast<size_t>(C) + static_cast<size_t>(R)]);
    return true;
}

double Num(Frame& F, size_t I)
{
    return F.ArgumentOrDefault(I).AsNumber();
}

template <class V> double Dot(const V& A, const V& B)
{
    return std::inner_product(A.begin(), A.end(), B.begin(), 0.0);
}

// 先按最大绝对分量缩放再归一化，避免极大/极小向量求平方和时发生浮点溢出或下溢。
template <class V> V Normalize(V A)
{
    double Scale = 0;
    for (double X : A)
        Scale = std::max(Scale, std::abs(X));
    if (!(Scale > 0))
        throw std::invalid_argument("cannot normalize zero");
    for (double& X : A)
        X /= Scale;
    double Length = std::sqrt(Dot(A, A));
    for (double& X : A)
        X /= Length;
    return A;
}

Vec3 Cross(const Vec3& A, const Vec3& B)
{
    return {A[1] * B[2] - A[2] * B[1], A[2] * B[0] - A[0] * B[2], A[0] * B[1] - A[1] * B[0]};
}

template <class V> bool RawWriteToBuffer(Vm&, const VmValue* Args, size_t Count, VmValue& Out) noexcept
{
    if (Count < 2 || Count > 3)
        return false;
    auto* A = NativeClass<V>::FastGet(Args[0]);
    if (!A || !Args[1].IsNativeObject())
        return false;
    auto* Buf = Args[1].NativeBox()->Buffer;
    if (!Buf)
        return false;
    size_t Offset = 0;
    if (Count == 3)
    {
        if (!Args[2].IsNumeric())
            return false;
        double D = Args[2].NumericValue();
        if (!(D >= 0 && D <= Buf->Size && D == std::trunc(D)))
            return false;
        Offset = static_cast<size_t>(D);
    }
    const size_t BytesNeeded = A->size() * 4;
    if (Offset > Buf->Size || Buf->Size - Offset < BytesNeeded)
        return false;
    char* Dst = Buf->Data + Offset;
    for (size_t I = 0; I < A->size(); ++I)
    {
        float F = static_cast<float>((*A)[I]);
        if constexpr (std::endian::native == std::endian::big)
        {
            auto Bytes = std::bit_cast<std::array<char, 4>>(F);
            std::reverse(Bytes.begin(), Bytes.end());
            std::memcpy(Dst + 4 * I, Bytes.data(), 4);
        }
        else
            std::memcpy(Dst + 4 * I, &F, 4);
    }
    Out = VmValue::Null();
    return true;
}

// 注册 WriteToBuffer 方法：将分量按小端 32 位 float 连续写入 ByteBuffer，便于上传至 GPU/FFI。
template <class V> void BufferWriter(Class<V>& C)
{
    Method(
        C, "WriteToBuffer", {T::Void, {{"buf", T::Buffer}, {"offset", T::Number, Value::Number(0)}}},
        [](const V& A, Frame& F)
        {
            auto* B = dynamic_cast<ByteBufferView*>(F.Argument(0).AsObject());
            double Offset = Num(F, 1);
            if (!B || !(Offset >= 0 && Offset <= B->Data().size() && Offset == std::trunc(Offset)))
                return Value::Error("invalid buffer or offset");
            auto Out = B->WriteRange(static_cast<size_t>(Offset), A.size() * 4);
            for (size_t I = 0; I < A.size(); ++I)
            {
                auto Bytes = std::bit_cast<std::array<char, 4>>(static_cast<float>(A[I]));
                if constexpr (std::endian::native == std::endian::big)
                    std::reverse(Bytes.begin(), Bytes.end());
                std::memcpy(Out.data() + 4 * I, Bytes.data(), 4);
            }
            return Value{};
        },
        &RawWriteToBuffer<V>);
}

template <class V> void ArrayReader(Class<V>& C)
{
    Method(C, "ToArray", {T::Generic(C.Key.Id.Module, "Array<number>"), {}},
           [](const V& A, Frame& F)
           {
               auto Out = F.Machine().CreateArray(F.Machine().PrimitiveDescriptor(ValueType::Number));
               for (double X : A)
                   Out->AppendArray(Value::Number(X));
               return Value::FromScript(Out);
           });
}

template <class V> void Components(Class<V>& C, bool Quaternion = false)
{
    constexpr const char* Props[] = {"X", "Y", "Z", "W"};
    constexpr const char* Args[] = {"x", "y", "z", "w"};
    NativeSignature Sig{C.Key.Id, {}};
    for (size_t I = 0; I < V{}.size(); ++I)
    {
        C.Property(Props[I], T::Number, [I](const V& A) { return Value::Number(A[I]); });
        Sig.Parameters.push_back({Args[I], T::Number, Value::Number(Quaternion && I == 3 ? 1 : 0)});
    }
    C.StaticMethod("Create", NativeBinding(Sig,
                                           [K = C.Key](Frame& F)
                                           {
                                               V A{};
                                               for (size_t I = 0; I < A.size(); ++I)
                                                   A[I] = Num(F, I);
                                               return K.In(F.Machine()).New(A);
                                           },
                                           NativeCallMode::Replayable));
    BufferWriter(C);
}

template <class V> void Constant(Class<V>& C, const char* Name, V A)
{
    C.StaticMethod(Name, NativeBinding({C.Key.Id, {}}, [K = C.Key, A](Frame& F) { return K.In(F.Machine()).New(A); },
                                       NativeCallMode::Replayable));
}

template <size_t N> void Vectors(Class<Vector<N>>& C)
{
    using V = Vector<N>;
    Components(C);
    auto K = C.Key;
    V Ones;
    Ones.fill(1);
    Constant(C, "Zero", V{});
    Constant(C, "One", Ones);
    NativeSignature Other{K.Id, {{"other", K.Id}}};
    auto Binary = [&](const char* Name, auto Op)
    {
        Method(C, Name, Other,
               [K, Op](V A, Frame& F)
               {
                   const auto& B = Arg(F, K, 0);
                   for (size_t I = 0; I < N; ++I)
                       A[I] = Op(A[I], B[I]);
                   return K.In(F.Machine()).New(A);
               });
    };
    Binary("Add", std::plus<>{});
    Binary("Sub", std::minus<>{});
    Binary("Mul", std::multiplies<>{});
    Method(C, "Scale", {K.Id, {{"s", T::Number}}},
           [K](V A, Frame& F)
           {
               for (auto& X : A)
                   X *= Num(F, 0);
               return K.In(F.Machine()).New(A);
           });
    Method(
        C, "Dot", {T::Number, Other.Parameters},
        [K](const V& A, Frame& F) { return Value::Number(Dot(A, Arg(F, K, 0))); }, &RawVecDot<N>);
    Method(
        C, "LengthSquared", {T::Number, {}}, [](const V& A, Frame&) { return Value::Number(Dot(A, A)); },
        &RawVecLengthSq<N>);
    Method(
        C, "Length", {T::Number, {}}, [](const V& A, Frame&) { return Value::Number(std::sqrt(Dot(A, A))); },
        &RawVecLength<N>);
    Method(C, "Normalize", {K.Id, {}}, [K](const V& A, Frame& F) { return K.In(F.Machine()).New(Normalize(A)); });
    Method(C, "Lerp", {K.Id, {{"other", K.Id}, {"t", T::Number}}},
           [K](V A, Frame& F)
           {
               const auto& B = Arg(F, K, 0);
               for (size_t I = 0; I < N; ++I)
                   A[I] = std::lerp(A[I], B[I], Num(F, 1));
               return K.In(F.Machine()).New(A);
           });
    ArrayReader(C);
    if constexpr (N != 4)
        Method(
            C, "Distance", {T::Number, Other.Parameters},
            [K](V A, Frame& F)
            {
                const auto& B = Arg(F, K, 0);
                for (size_t I = 0; I < N; ++I)
                    A[I] -= B[I];
                return Value::Number(std::sqrt(Dot(A, A)));
            },
            &RawVecDistance<N>);
    if constexpr (N == 3)
    {
        Constant(C, "UnitX", V{1, 0, 0});
        Constant(C, "UnitY", V{0, 1, 0});
        Constant(C, "UnitZ", V{0, 0, 1});
        Method(C, "Cross", Other, [K](const V& A, Frame& F) { return K.In(F.Machine()).New(Cross(A, Arg(F, K, 0))); });
    }
}

constexpr Matrix Identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

Quat AxisAngle(Vec3 Axis, double Angle)
{
    Axis = Normalize(Axis);
    double S = std::sin(Angle / 2);
    return {Axis[0] * S, Axis[1] * S, Axis[2] * S, std::cos(Angle / 2)};
}

Quat Product(const Quat& A, const Quat& B)
{
    auto [x, y, z, w] = A;
    auto [i, j, k, s] = B;
    return {w * i + x * s + y * k - z * j, w * j + y * s + z * i - x * k, w * k + z * s + x * j - y * i,
            w * s - x * i - y * j - z * k};
}

Matrix Rotation(const Quat& Q)
{
    auto [x, y, z, w] = Normalize(Q);
    return {1 - 2 * (y * y + z * z),
            2 * (x * y + w * z),
            2 * (x * z - w * y),
            0,
            2 * (x * y - w * z),
            1 - 2 * (x * x + z * z),
            2 * (y * z + w * x),
            0,
            2 * (x * z + w * y),
            2 * (y * z - w * x),
            1 - 2 * (x * x + y * y),
            0,
            0,
            0,
            0,
            1};
}

Vec4 Transform(const Matrix& M, const Vec4& V)
{
    Vec4 Out{};
    for (size_t C = 0; C < 4; ++C)
        for (size_t R = 0; R < 4; ++R)
            Out[R] += M[C * 4 + R] * V[C];
    return Out;
}

// 列主序 4x4 矩阵的高斯-约旦消元求逆（主元选择以提升数值稳定性）。
Matrix Inverse(const Matrix& M)
{
    double Rows[4][8]{};
    for (int R = 0; R < 4; ++R)
    {
        for (int C = 0; C < 4; ++C)
            Rows[R][C] = M[C * 4 + R];
        Rows[R][4 + R] = 1;
    }
    for (int C = 0; C < 4; ++C)
    {
        int Pivot = C;
        for (int R = C + 1; R < 4; ++R)
            if (std::abs(Rows[R][C]) > std::abs(Rows[Pivot][C]))
                Pivot = R;
        if (Rows[Pivot][C] == 0)
            throw std::invalid_argument("singular matrix");
        if (Pivot != C)
            std::swap(Rows[Pivot], Rows[C]);
        double Factor = Rows[C][C];
        for (double& X : Rows[C])
            X /= Factor;
        for (int R = 0; R < 4; ++R)
            if (R != C)
            {
                double S = Rows[R][C];
                for (int J = 0; J < 8; ++J)
                    Rows[R][J] -= S * Rows[C][J];
            }
    }
    Matrix Out;
    for (int C = 0; C < 4; ++C)
        for (int R = 0; R < 4; ++R)
            Out[4 * C + R] = Rows[R][4 + C];
    return Out;
}

// 注册 Quat（四元数）的构造、运算、球面线性插值（Slerp）及向 Mat4 转换方法。
void Quaternions(Class<Quat>& C, Key<Vec3> V, Key<Matrix> M)
{
    auto K = C.Key;
    Components(C, true);
    Constant(C, "Identity", Quat{0, 0, 0, 1});
    C.StaticMethod("FromAxisAngle",
                   NativeBinding({K.Id, {{"axis", V.Id}, {"radians", T::Number}}},
                                 [=](Frame& F) { return K.In(F.Machine()).New(AxisAngle(Arg(F, V, 0), Num(F, 1))); },
                                 NativeCallMode::Replayable));
    C.StaticMethod("FromEuler",
                   NativeBinding({K.Id, {{"pitch", T::Number}, {"yaw", T::Number}, {"roll", T::Number}}},
                                 [=](Frame& F)
                                 {
                                     auto Pitch = AxisAngle({1, 0, 0}, Num(F, 0)),
                                          Yaw = AxisAngle({0, 1, 0}, Num(F, 1)), Roll = AxisAngle({0, 0, 1}, Num(F, 2));
                                     return K.In(F.Machine()).New(Product(Yaw, Product(Pitch, Roll)));
                                 },
                                 NativeCallMode::Replayable));
    Method(C, "Mul", {K.Id, {{"other", K.Id}}},
           [=](const Quat& A, Frame& F) { return K.In(F.Machine()).New(Product(A, Arg(F, K, 0))); });
    Method(C, "Normalize", {K.Id, {}}, [=](const Quat& A, Frame& F) { return K.In(F.Machine()).New(Normalize(A)); });
    Method(C, "Conjugate", {K.Id, {}},
           [=](const Quat& A, Frame& F) { return K.In(F.Machine()).New(Quat{-A[0], -A[1], -A[2], A[3]}); });
    Method(C, "Inverse", {K.Id, {}},
           [=](Quat A, Frame& F)
           {
               double D = Dot(A, A);
               if (D == 0)
                   return Value::Error("zero quaternion has no inverse");
               for (auto& X : A)
                   X /= -D;
               A[3] = -A[3];
               return K.In(F.Machine()).New(A);
           });
    Method(C, "Slerp", {K.Id, {{"other", K.Id}, {"t", T::Number}}},
           [=](Quat A, Frame& F)
           {
               A = Normalize(A);
               auto B = Normalize(Arg(F, K, 0));
               double Cos = Dot(A, B), t = Num(F, 1);
               if (Cos < 0)
               {
                   for (auto& X : B)
                       X = -X;
                   Cos = -Cos;
               }
               double L = 1 - t, R = t;
               if (Cos < 0.9995)
               {
                   double Angle = std::acos(Cos), S = std::sin(Angle);
                   L = std::sin((1 - t) * Angle) / S;
                   R = std::sin(t * Angle) / S;
               }
               for (size_t I = 0; I < 4; ++I)
                   A[I] = L * A[I] + R * B[I];
               return K.In(F.Machine()).New(Normalize(A));
           });
    Method(C, "RotateVec3", {V.Id, {{"v", V.Id}}},
           [=](const Quat& A, Frame& F)
           {
               auto [x, y, z] = Arg(F, V, 0);
               auto Out = Transform(Rotation(A), {x, y, z, 0});
               return V.In(F.Machine()).New(Vec3{Out[0], Out[1], Out[2]});
           });
    Method(C, "ToMat4", {M.Id, {}}, [=](const Quat& A, Frame& F) { return M.In(F.Machine()).New(Rotation(A)); });
}

// 注册列主序 Mat4 类型的工厂函数（TRS、LookAt、Perspective、Ortho 等）与矩阵变换方法。
void Matrices(Class<Matrix>& C, Key<Vec3> V, Key<Vec4> V4, Key<Quat> Q)
{
    auto K = C.Key;
    Constant(C, "Identity", Identity);
    ArrayReader(C);
    BufferWriter(C);
    auto Factory = [&](const char* Name, std::vector<NativeParameter> Args, auto Fn)
    {
        C.StaticMethod(Name,
                       NativeBinding({K.Id, std::move(Args)}, [=](Frame& F) { return K.In(F.Machine()).New(Fn(F)); },
                                     NativeCallMode::Replayable));
    };
    Factory("FromArray", {{"values", T::Array}},
            [](Frame& F)
            {
                auto A = F.Argument(0).AsScriptObject();
                if (A->GetArrayLength() != 16)
                    throw std::invalid_argument("expected 16 matrix elements");
                Matrix M;
                for (size_t I = 0; I < 16; ++I)
                {
                    auto X = A->GetArrayElement(I);
                    if (!X.IsNumeric())
                        throw std::invalid_argument("expected numeric matrix elements");
                    M[I] = X.AsNumber();
                }
                return M;
            });
    Factory("Translate", {{"v", V.Id}},
            [=](Frame& F)
            {
                Matrix M = Identity;
                const auto& P = Arg(F, V, 0);
                std::copy(P.begin(), P.end(), M.begin() + 12);
                return M;
            });
    Factory("Scale", {{"v", V.Id}},
            [=](Frame& F)
            {
                Matrix M = Identity;
                const auto& S = Arg(F, V, 0);
                for (int I = 0; I < 3; ++I)
                    M[5 * I] = S[I];
                return M;
            });
    constexpr const char* Names[] = {"RotateX", "RotateY", "RotateZ"};
    for (int I = 0; I < 3; ++I)
        Factory(Names[I], {{"radians", T::Number}},
                [I](Frame& F)
                {
                    Vec3 Axis{};
                    Axis[I] = 1;
                    return Rotation(AxisAngle(Axis, Num(F, 0)));
                });
    Factory("RotateAxis", {{"axis", V.Id}, {"radians", T::Number}},
            [=](Frame& F) { return Rotation(AxisAngle(Arg(F, V, 0), Num(F, 1))); });
    Factory("TRS", {{"position", V.Id}, {"rotation", Q.Id}, {"scale", V.Id}},
            [=](Frame& F)
            {
                Matrix M = Rotation(Arg(F, Q, 1));
                const auto& S = Arg(F, V, 2);
                for (int C = 0; C < 3; ++C)
                    for (int R = 0; R < 3; ++R)
                        M[4 * C + R] *= S[C];
                const auto& P = Arg(F, V, 0);
                std::copy(P.begin(), P.end(), M.begin() + 12);
                return M;
            });
    Factory("LookAt", {{"eye", V.Id}, {"target", V.Id}, {"up", V.Id}},
            [=](Frame& F)
            {
                const auto& Eye = Arg(F, V, 0);
                const auto& Target = Arg(F, V, 1);
                auto Z = Normalize(Vec3{Eye[0] - Target[0], Eye[1] - Target[1], Eye[2] - Target[2]});
                auto X = Normalize(Cross(Arg(F, V, 2), Z)), Y = Cross(Z, X);
                return Matrix{X[0], Y[0], Z[0], 0, X[1],         Y[1],         Z[1],         0,
                              X[2], Y[2], Z[2], 0, -Dot(X, Eye), -Dot(Y, Eye), -Dot(Z, Eye), 1};
            });
    Factory("Perspective", {{"fovYRadians", T::Number}, {"aspect", T::Number}, {"near", T::Number}, {"far", T::Number}},
            [](Frame& F)
            {
                double Angle = Num(F, 0), Aspect = Num(F, 1), Near = Num(F, 2), Far = Num(F, 3);
                if (!(Angle > 0 && Angle < std::acos(-1.) && Aspect > 0 && Near > 0 && Far > Near &&
                      std::isfinite(Far) && std::isfinite(Aspect)))
                    throw std::invalid_argument("invalid perspective frustum");
                double S = 1 / std::tan(Angle / 2), D = Near - Far;
                return Matrix{S / Aspect, 0, 0, 0, 0, S, 0, 0, 0, 0, (Far + Near) / D, -1, 0, 0, 2 * Far * Near / D, 0};
            });
    Factory("Ortho",
            {{"left", T::Number},
             {"right", T::Number},
             {"bottom", T::Number},
             {"top", T::Number},
             {"near", T::Number},
             {"far", T::Number}},
            [](Frame& F)
            {
                double L = Num(F, 0), R = Num(F, 1), B = Num(F, 2), T = Num(F, 3), N = Num(F, 4), Z = Num(F, 5);
                if (L == R || B == T || N == Z)
                    throw std::invalid_argument("degenerate orthographic frustum");
                return Matrix{2 / (R - L),
                              0,
                              0,
                              0,
                              0,
                              2 / (T - B),
                              0,
                              0,
                              0,
                              0,
                              2 / (N - Z),
                              0,
                              (R + L) / (L - R),
                              (T + B) / (B - T),
                              (Z + N) / (N - Z),
                              1};
            });
    Method(C, "Mul", {K.Id, {{"other", K.Id}}},
           [=](const Matrix& A, Frame& F)
           {
               const auto& B = Arg(F, K, 0);
               Matrix M{};
               for (int C = 0; C < 4; ++C)
                   for (int R = 0; R < 4; ++R)
                       for (int J = 0; J < 4; ++J)
                           M[4 * C + R] += A[4 * J + R] * B[4 * C + J];
               return K.In(F.Machine()).New(M);
           });
    Method(C, "Transpose", {K.Id, {}},
           [=](Matrix M, Frame& F)
           {
               for (int C = 0; C < 4; ++C)
                   for (int R = 0; R < C; ++R)
                       std::swap(M[4 * C + R], M[4 * R + C]);
               return K.In(F.Machine()).New(M);
           });
    Method(C, "Inverse", {K.Id, {}}, [=](const Matrix& A, Frame& F) { return K.In(F.Machine()).New(Inverse(A)); });
    for (bool Point : {false, true})
        Method(C, Point ? "TransformPoint" : "TransformDirection", {V.Id, {{"v", V.Id}}},
               [=](const Matrix& A, Frame& F)
               {
                   auto [x, y, z] = Arg(F, V, 0);
                   auto Out = Transform(A, {x, y, z, Point ? 1. : 0.});
                   double W = Point ? Out[3] : 1.;
                   if (W == 0)
                       return Value::Error("point projects to infinity");
                   return V.In(F.Machine()).New(Vec3{Out[0] / W, Out[1] / W, Out[2] / W});
               });
    Method(C, "TransformVec4", {V4.Id, {{"v", V4.Id}}},
           [=](const Matrix& A, Frame& F) { return V4.In(F.Machine()).New(Transform(A, Arg(F, V4, 0))); });
    Method(
        C, "Get", {T::Number, {{"row", T::Number}, {"col", T::Number}}},
        [](const Matrix& A, Frame& F)
        {
            double R = Num(F, 0), C = Num(F, 1);
            if (!(R >= 0 && R <= 3 && C >= 0 && C <= 3 && R == std::trunc(R) && C == std::trunc(C)))
                return Value::Error("matrix index out of bounds");
            return Value::Number(A[4 * size_t(C) + size_t(R)]);
        },
        &RawMatGet);
}
} // namespace

// 向 math 模块注册全部线性代数原生类型（Vec2/Vec3/Vec4/Quat/Mat4）。
void ExportLinearAlgebra(NativeRegistry& Registry)
{
    auto V2 = Registry.Class<Vector<2>>("Vec2");
    auto V3 = Registry.Class<Vec3>("Vec3");
    auto V4 = Registry.Class<Vec4>("Vec4");
    auto Q = Registry.Class<Quat>("Quat");
    auto M = Registry.Class<Matrix>("Mat4");
    Vectors(V2);
    Vectors(V3);
    Vectors(V4);
    Quaternions(Q, V3.Key, M.Key);
    Matrices(M, V3.Key, V4.Key, Q.Key);
}
} // namespace Feather
