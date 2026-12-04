#include <Feather/NativeModule.h>
#include <algorithm>
#include <cmath>

namespace Feather::Collections {
namespace {
struct ComparisonError { Value Error; };

int Compare(NativeCallFrame& F, const Value& Comparator, const Value& A, const Value& B) {
    if (Comparator.GetType() != ValueType::Null) {
        auto Result = F.Machine().Call(Comparator, {A, B});
        if (Result.IsError()) throw ComparisonError{std::move(Result)};
        if (!Result.IsNumeric() || !std::isfinite(Result.AsNumber()))
            throw std::invalid_argument("comparator must return a finite number");
        return (Result.AsNumber() > 0) - (Result.AsNumber() < 0);
    }
    if (A.IsNumeric() && B.IsNumeric()) {
        auto X = A.AsNumber(), Y = B.AsNumber();
        if (std::isnan(X) || std::isnan(Y)) throw std::invalid_argument("cannot compare NaN");
        return (X > Y) - (X < Y);
    }
    if (A.GetType() == ValueType::String && B.GetType() == ValueType::String)
        return A.AsString().compare(B.AsString());
    throw std::invalid_argument("expected numbers or strings of the same kind");
}

// Every iteration consumes one element, even for inconsistent user comparisons.
// No writes reach the input until all callbacks have succeeded.
void MergeSort(std::vector<Value>& Items, std::vector<Value>& Scratch, std::size_t Begin, std::size_t End,
               NativeCallFrame& F, const Value& Comparator) {
    if (End - Begin < 2) return;
    auto Mid = Begin + (End - Begin) / 2;
    MergeSort(Items, Scratch, Begin, Mid, F, Comparator);
    MergeSort(Items, Scratch, Mid, End, F, Comparator);
    auto Left = Begin, Right = Mid;
    for (auto Out = Begin; Out < End; ++Out) {
        bool TakeLeft = Right == End || (Left < Mid && Compare(F, Comparator, Items[Left], Items[Right]) <= 0);
        Scratch[Out] = std::move(Items[TakeLeft ? Left++ : Right++]);
    }
    std::move(Scratch.begin() + Begin, Scratch.begin() + End, Items.begin() + Begin);
}

Value Sort(NativeCallFrame& F) {
    auto& Array = *F.Argument(0).AsScriptObject();
    if (Array.GetArrayLength() < 2) return F.Argument(0);
    auto Items = Array.ExportArrayElements();
    auto Comparator = F.ArgumentOrDefault(1);
    std::vector<RootHandle> Roots;
    if (Comparator.GetType() != ValueType::Null)
        for (const auto& Item : Items)
            if (Item.GetType() == ValueType::Object) Roots.push_back(F.Machine().AddToRoot(Item));
    std::vector<Value> Scratch(Items.size());
    try { MergeSort(Items, Scratch, 0, Items.size(), F, Comparator); }
    catch (ComparisonError& E) { return E.Error; }
    if (Array.GetArrayLength() != Items.size()) return Value::Error("comparator changed array length");
    for (std::size_t I = 0; I < Items.size(); ++I) Array.SetRaw(Value::Number(double(I)), Items[I]);
    return F.Argument(0);
}

Value Reverse(NativeCallFrame& F) {
    auto& Array = *F.Argument(0).AsScriptObject();
    auto Size = Array.GetArrayLength();
    for (std::size_t I = 0; I < Size / 2; ++I) Array.SwapArrayElements(I, Size - I - 1);
    return F.Argument(0);
}

Value BinarySearch(NativeCallFrame& F) {
    auto& Array = *F.Argument(0).AsScriptObject();
    auto Comparator = F.ArgumentOrDefault(2);
    const auto Size = Array.GetArrayLength();
    std::size_t Begin = 0, End = Size;
    try {
        while (Begin < End) {
            auto Mid = Begin + (End - Begin) / 2;
            int Order = Compare(F, Comparator, Array.GetArrayElement(Mid), F.Argument(1));
            if (Array.GetArrayLength() != Size) return Value::Error("comparator changed array length");
            if (!Order) return Value::Number(double(Mid));
            if (Order < 0) Begin = Mid + 1;
            else End = Mid;
        }
    } catch (ComparisonError& E) { return E.Error; }
    return Value::Number(-1);
}
}

void RegisterAlgorithms(NativeRegistry& Registry) {
    using T = NativeValueType;
    NativeParameter Items{"items", T::Array}, Comparator{"comparator", T::Dynamic, Value{}};
    Registry.Function("Sort", {T::Array, {Items, Comparator}}, Sort);
    Registry.Function("Reverse", {T::Array, {Items}}, Reverse);
    Registry.Function("BinarySearch", {T::Number, {Items, {"target", T::Dynamic}, Comparator}}, BinarySearch);
}
}
