#include <Feather/NativeModule.h>
#include <cmath>
#include <algorithm>
#include <numbers>

namespace Feather {
void ExportRandom(NativeRegistry& Registry);
void ExportLinearAlgebra(NativeRegistry& Registry);
}

namespace {
using namespace Feather;
using T = NativeValueType;

void ExportMath(NativeRegistry& Module) {
    using std::numbers::pi;
    Module.Constant("Pi", T::Number, Value::Number(pi));
    Module.Constant("E", T::Number, Value::Number(std::numbers::e));
    Module.Constant("Tau", T::Number, Value::Number(2 * pi));
    auto Unary = [&](const char* Name, double (*Fn)(double), const char* Arg = "x") {
        Module.Function(Name, {T::Number, {{Arg, T::Number}}}, [Fn](NativeCallFrame& F) {
            return Value::Number(Fn(F.Argument(0).AsNumber()));
        });
    };
    auto Binary = [&](const char* Name, double (*Fn)(double, double), const char* A, const char* B) {
        Module.Function(Name, {T::Number, {{A, T::Number}, {B, T::Number}}}, [Fn](NativeCallFrame& F) {
            return Value::Number(Fn(F.Argument(0).AsNumber(), F.Argument(1).AsNumber()));
        });
    };
    Unary("Abs", std::abs);
    Unary("Floor", std::floor);
    Unary("Ceil", std::ceil);
    Unary("Round", std::round);
    Unary("Trunc", std::trunc);
    Unary("Sqrt", std::sqrt);
    Unary("Cbrt", std::cbrt);
    Unary("Exp", std::exp);
    Unary("Log", std::log);
    Unary("Log2", std::log2);
    Unary("Log10", std::log10);
    Unary("Sin", std::sin);
    Unary("Cos", std::cos);
    Unary("Tan", std::tan);
    Unary("Asin", std::asin);
    Unary("Acos", std::acos);
    Unary("Atan", std::atan);
    Unary("Sign", [](double X) { return std::isnan(X) || X == 0 ? X : std::copysign(1.0, X); });
    Unary("Radians", [](double X) { return X * (pi / 180); }, "deg");
    Unary("Degrees", [](double X) { return X * (180 / pi); }, "rad");
    Binary("Min", std::fmin, "a", "b");
    Binary("Max", std::fmax, "a", "b");
    Binary("Pow", std::pow, "x", "y");
    Binary("Hypot", std::hypot, "x", "y");
    Binary("Atan2", std::atan2, "y", "x");
    Module.Function("Clamp", {T::Number, {{"x", T::Number}, {"min", T::Number}, {"max", T::Number}}},
        [](NativeCallFrame& F) {
            double X = F.Argument(0).AsNumber(), Lo = F.Argument(1).AsNumber(), Hi = F.Argument(2).AsNumber();
            if (Lo > Hi) return Value::Error("Clamp expects min <= max");
            if (std::isnan(Lo) || std::isnan(Hi)) return Value::Number(NAN);
            return Value::Number(std::clamp(X, Lo, Hi));
        });
    Module.Function("Lerp", {T::Number, {{"a", T::Number}, {"b", T::Number}, {"t", T::Number}}},
        [](NativeCallFrame& F) {
            double A = F.Argument(0).AsNumber(), B = F.Argument(1).AsNumber(), T = F.Argument(2).AsNumber();
            if (std::isnan(A) || std::isnan(B) || std::isnan(T)) return Value::Number(NAN);
            return Value::Number(std::lerp(A, B, T));
        });
    auto Predicate = [&](const char* Name, bool (*Test)(double)) {
        Module.Function(Name, {T::Bool, {{"x", T::Number}}}, [Test](NativeCallFrame& F) {
            return Value::Bool(Test(F.Argument(0).AsNumber()));
        });
    };
    Predicate("IsNaN", [](double X) { return std::isnan(X); });
    Predicate("IsInfinite", [](double X) { return std::isinf(X); });
    Predicate("IsFinite", [](double X) { return std::isfinite(X); });
}
}

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModuleV2() {
    static const Feather::NativeModuleDescriptor Descriptor{
        {{0xc0,0xa1,0x24,0x32,0xf6,0x58,0x4b,0x42,0xb6,0x9a,0x87,0x73,0x2f,0xb4,0x08,0xa1}}, "math", nullptr};
    return &Descriptor;
}

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypesV2(Feather::NativeRegistry& Registry) {
    ExportMath(Registry);
    Feather::ExportRandom(Registry);
    Feather::ExportLinearAlgebra(Registry);
}
