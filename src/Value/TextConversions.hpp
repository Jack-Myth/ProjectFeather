#pragma once
#include <Feather/Runtime.h>
#include <charconv>
#include <cmath>

namespace Feather::TextConversions {
inline std::optional<Value> ParseDecimal(std::string_view Text) {
    if (Text.starts_with('+')) {
        Text.remove_prefix(1);
        if (Text.starts_with('-')) return {};
    }
    double Number;
    auto End = Text.data() + Text.size();
    auto [Ptr, Error] = std::from_chars(Text.data(), End, Number);
    if (Error != std::errc{} || Ptr != End || !std::isfinite(Number)) return {};
    return Value::Number(Number);
}

inline std::optional<Value> ParseInteger(std::string_view Text, bool Byte, int Radix) {
    bool Negative = Text.starts_with('-');
    if (Negative || Text.starts_with('+')) Text.remove_prefix(1);
    if (Radix == 0) {
        Radix = 10;
        if (Text.starts_with("0x") || Text.starts_with("0X")) Radix = 16;
        if (Text.starts_with("0o") || Text.starts_with("0O")) Radix = 8;
        if (Text.starts_with("0b") || Text.starts_with("0B")) Radix = 2;
        if (Radix != 10) Text.remove_prefix(2);
    }
    std::uint64_t Magnitude;
    auto End = Text.data() + Text.size();
    auto [Ptr, Error] = std::from_chars(Text.data(), End, Magnitude, Radix);
    if (Error != std::errc{} || Ptr != End || Magnitude > 9007199254740991ULL)
        return {};
    if (Byte) {
        if (Magnitude > 255 || (Negative && Magnitude)) return {};
        return Value::Byte(static_cast<std::uint8_t>(Magnitude));
    }
    double Number = static_cast<double>(Magnitude);
    return Value::Number(Negative ? -Number : Number);
}

inline std::optional<Value> ParseBool(std::string_view Text) {
    if (Text == "true") return Value::Bool(true);
    if (Text == "false") return Value::Bool(false);
    return {};
}

inline Value Join(const Value& Items, const Value& Separator) {
    if (Separator.GetType() != ValueType::String) return Value::Error("expected string separator");
    if (!Items.IsScriptObject() || !Items.AsScriptObject()->IsArray()) return Value::Error("Join expects an array");
    const auto* Array = Items.AsScriptObject();
    std::string Out;
    for (size_t I = 0; I < Array->GetArrayLength(); ++I) {
        auto Item = Array->GetArrayElement(I);
        if (Item.GetType() != ValueType::String) return Value::Error("Join expects string elements");
        if (I) Out += Separator.AsString();
        Out += Item.AsString();
    }
    return Value::String(std::move(Out));
}
} // namespace Feather::TextConversions
