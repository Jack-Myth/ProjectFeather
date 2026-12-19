// math 原生模块入口：导出常用数学常量与标量函数，并汇入随机数与线性代数类型。
#include <Feather/NativeModule.h>
#include <cmath>
#include <algorithm>
#include <numbers>

namespace Feather
{
void ExportRandom(NativeRegistry& Registry);
void ExportLinearAlgebra(NativeRegistry& Registry);
} // namespace Feather

namespace
{
using namespace Feather;
using T = NativeValueType;

// 注册数学常量（Pi/E/Tau）及走快速原生调用通道（FastFunction）的标量数学函数。
void ExportMath(NativeRegistry& Module)
{
    using std::numbers::pi;
    Module.Constant("Pi", T::Number, Value::Number(pi));
    Module.Constant("E", T::Number, Value::Number(std::numbers::e));
    Module.Constant("Tau", T::Number, Value::Number(2 * pi));
    Module.FastFunction("Abs", +[](double X) noexcept { return std::abs(X); }, {"x"});
    Module.FastFunction("Floor", +[](double X) noexcept { return std::floor(X); }, {"x"});
    Module.FastFunction("Ceil", +[](double X) noexcept { return std::ceil(X); }, {"x"});
    Module.FastFunction("Round", +[](double X) noexcept { return std::round(X); }, {"x"});
    Module.FastFunction("Trunc", +[](double X) noexcept { return std::trunc(X); }, {"x"});
    Module.FastFunction("Sqrt", +[](double X) noexcept { return std::sqrt(X); }, {"x"});
    Module.FastFunction("Cbrt", +[](double X) noexcept { return std::cbrt(X); }, {"x"});
    Module.FastFunction("Exp", +[](double X) noexcept { return std::exp(X); }, {"x"});
    Module.FastFunction("Log", +[](double X) noexcept { return std::log(X); }, {"x"});
    Module.FastFunction("Log2", +[](double X) noexcept { return std::log2(X); }, {"x"});
    Module.FastFunction("Log10", +[](double X) noexcept { return std::log10(X); }, {"x"});
    Module.FastFunction("Sin", +[](double X) noexcept { return std::sin(X); }, {"x"});
    Module.FastFunction("Cos", +[](double X) noexcept { return std::cos(X); }, {"x"});
    Module.FastFunction("Tan", +[](double X) noexcept { return std::tan(X); }, {"x"});
    Module.FastFunction("Asin", +[](double X) noexcept { return std::asin(X); }, {"x"});
    Module.FastFunction("Acos", +[](double X) noexcept { return std::acos(X); }, {"x"});
    Module.FastFunction("Atan", +[](double X) noexcept { return std::atan(X); }, {"x"});
    Module.FastFunction("Sign", +[](double X) noexcept { return std::isnan(X) || X == 0 ? X : std::copysign(1.0, X); },
                        {"x"});
    Module.FastFunction("Radians", +[](double X) noexcept { return X * (pi / 180); }, {"deg"});
    Module.FastFunction("Degrees", +[](double X) noexcept { return X * (180 / pi); }, {"rad"});
    Module.FastFunction("Min", +[](double A, double B) noexcept { return std::fmin(A, B); }, {"a", "b"});
    Module.FastFunction("Max", +[](double A, double B) noexcept { return std::fmax(A, B); }, {"a", "b"});
    Module.FastFunction("Pow", +[](double A, double B) noexcept { return std::pow(A, B); }, {"x", "y"});
    Module.FastFunction("Hypot", +[](double A, double B) noexcept { return std::hypot(A, B); }, {"x", "y"});
    Module.FastFunction("Atan2", +[](double A, double B) noexcept { return std::atan2(A, B); }, {"y", "x"});
    Module.Function("Clamp", {T::Number, {{"x", T::Number}, {"min", T::Number}, {"max", T::Number}}},
                    [](NativeCallFrame& F)
                    {
                        double X = F.Argument(0).AsNumber(), Lo = F.Argument(1).AsNumber(),
                               Hi = F.Argument(2).AsNumber();
                        if (Lo > Hi)
                            return Value::Error("Clamp expects min <= max");
                        if (std::isnan(Lo) || std::isnan(Hi))
                            return Value::Number(NAN);
                        return Value::Number(std::clamp(X, Lo, Hi));
                    });
    Module.FastFunction("Lerp",
                        +[](double A, double B, double T) noexcept -> double
                        {
                            if (std::isnan(A) || std::isnan(B) || std::isnan(T))
                                return NAN;
                            return std::lerp(A, B, T);
                        },
                        {"a", "b", "t"});
    Module.FastFunction("IsNaN", +[](double X) noexcept { return std::isnan(X); }, {"x"});
    Module.FastFunction("IsInfinite", +[](double X) noexcept { return std::isinf(X); }, {"x"});
    Module.FastFunction("IsFinite", +[](double X) noexcept { return std::isfinite(X); }, {"x"});
}
} // namespace

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModule()
{
    static const Feather::NativeModuleDescriptor Descriptor{
        {{0xc0, 0xa1, 0x24, 0x32, 0xf6, 0x58, 0x4b, 0x42, 0xb6, 0x9a, 0x87, 0x73, 0x2f, 0xb4, 0x08, 0xa1}},
        "math",
        nullptr};
    return &Descriptor;
}

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypes(Feather::NativeRegistry& Registry)
{
    ExportMath(Registry);
    Feather::ExportRandom(Registry);
    Feather::ExportLinearAlgebra(Registry);
}
