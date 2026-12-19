// text 原生模块：导出字符串模板格式化、数值/进制格式化、UTF-8/UTF-16LE 编解码及按 Unicode 码点切片工具。
#include <Feather/NativeModule.h>
#include <cmath>
#include <charconv>
#include <Feather/ByteBuffer.h>

namespace
{
using namespace Feather;
constexpr NativeModuleGuid Guid{
    {0x48, 0x31, 0x99, 0x28, 0x13, 0xd2, 0x49, 0x19, 0xa4, 0x43, 0x0d, 0x63, 0xca, 0x25, 0x93, 0x12}};

// 扫描 UTF-8 字符串，返回每个 Unicode 码点的起始字节偏移数组（末尾附带总字节长度）。
std::vector<std::size_t> Offsets(const std::string& s)
{
    std::vector<std::size_t> result;
    for (std::size_t i = 0; i < s.size(); ++i)
        if ((static_cast<unsigned char>(s[i]) & 0xc0) != 0x80)
            result.push_back(i);
    result.push_back(s.size());
    return result;
}

bool IsWide(const Value& Encoding)
{
    if (Encoding.GetType() == ValueType::String)
    {
        if (Encoding.AsString() == "UTF-16LE")
            return true;
        if (Encoding.AsString() == "UTF-8")
            return false;
    }
    throw std::invalid_argument("unknown text encoding");
}

// Feather 字符串均已通过 UTF-8 校验，此处直接编码为 UTF-16LE 字节序列。
std::string Utf16Bytes(const std::string& Text)
{
    std::string Out;
    auto Unit = [&](unsigned U)
    {
        Out.push_back(char(U));
        Out.push_back(char(U >> 8));
    };
    for (size_t I = 0; I < Text.size();)
    {
        unsigned C = static_cast<unsigned char>(Text[I++]);
        if (C >= 128)
        {
            unsigned Count = C < 224 ? 1 : C < 240 ? 2 : 3;
            C &= 0x7f >> (Count + 1);
            while (Count--)
                C = (C << 6) | (Text[I++] & 63);
        }
        if (C < 65536)
            Unit(C);
        else
        {
            C -= 65536;
            Unit(0xd800 + (C >> 10));
            Unit(0xdc00 + (C & 1023));
        }
    }
    return Out;
}

// 将 UTF-16LE 字节序列解码为 UTF-8（严格校验偶数长度与代理项对合法性）。
std::string FromUtf16(std::string_view Bytes)
{
    if (Bytes.size() % 2)
        throw std::invalid_argument("odd UTF-16LE byte count");
    auto Unit = [&](size_t I) -> unsigned
    {
        return static_cast<unsigned char>(Bytes[I]) | (static_cast<unsigned char>(Bytes[I + 1]) << 8);
    };
    std::string Out;
    for (size_t I = 0; I < Bytes.size(); I += 2)
    {
        unsigned C = Unit(I);
        if (C >= 0xd800 && C <= 0xdfff)
        {
            if (C >= 0xdc00 || I + 3 >= Bytes.size() || Unit(I + 2) < 0xdc00 || Unit(I + 2) > 0xdfff)
                throw std::invalid_argument("invalid UTF-16 surrogate pair");
            C = 0x10000 + ((C - 0xd800) << 10) + Unit(I + 2) - 0xdc00;
            I += 2;
        }
        if (C < 128)
        {
            Out.push_back(char(C));
            continue;
        }
        unsigned Count = C < 2048 ? 1 : C < 65536 ? 2 : 3;
        Out.push_back(char((0xff << (7 - Count)) | (C >> (6 * Count))));
        while (Count)
            Out.push_back(char(0x80 | ((C >> (6 * --Count)) & 63)));
    }
    return Out;
}

std::string NumberText(double Number, int Precision = -1)
{
    char Buffer[512]; // 足以容纳最大有限 double 的定点表示及最多 100 位小数。
    auto Result = Precision < 0
                      ? std::to_chars(Buffer, Buffer + sizeof Buffer, Number)
                      : std::to_chars(Buffer, Buffer + sizeof Buffer, Number, std::chars_format::fixed, Precision);
    if (Result.ec != std::errc{})
        throw std::invalid_argument("number formatting failed");
    return {Buffer, Result.ptr};
}

std::string PrimitiveText(const Value& Input)
{
    switch (Input.GetType())
    {
    case ValueType::Null:
        return "null";
    case ValueType::Bool:
        return Input.AsBool() ? "true" : "false";
    case ValueType::Byte:
        return std::to_string(Input.AsByte());
    case ValueType::Number:
        return NumberText(Input.AsNumber());
    case ValueType::String:
        return Input.AsString();
    default:
        throw std::invalid_argument("Format expects primitive values");
    }
}

// 位置模板格式化（支持 {} 自动递增、{N} 显式索引与 {{ / }} 转义）。
Value Format(NativeCallFrame& Frame)
{
    const auto& Pattern = Frame.Argument(0).AsString();
    auto Values = Frame.Arguments().subspan(1);
    std::string Out;
    size_t Next = 0;
    for (size_t I = 0; I < Pattern.size();)
    {
        char C = Pattern[I++];
        if (C != '{' && C != '}')
        {
            Out += C;
        }
        else if (I < Pattern.size() && Pattern[I] == C)
        {
            Out += C;
            ++I;
        }
        else
        {
            size_t End = Pattern.find('}', I);
            if (C == '}' || End == std::string::npos)
                return Value::Error("unmatched format brace");
            size_t Index;
            if (End == I)
            {
                Index = Next++;
            }
            else
            {
                auto [Ptr, Error] = std::from_chars(Pattern.data() + I, Pattern.data() + End, Index);
                if (Error != std::errc{} || Ptr != Pattern.data() + End)
                    return Value::Error("invalid format index");
            }
            if (Index >= Values.size())
                return Value::Error("missing format argument");
            Out += PrimitiveText(Values[Index]);
            I = End + 1;
        }
    }
    return Value::String(std::move(Out));
}

// 注册 text 模块的格式化、UTF-8/UTF-16LE 编解码（含 NUL 终止变体）与码点级字符串操作。
void ExportText(NativeRegistry& Module)
{
    using T = NativeValueType;
    Module.Function("Format", {T::String, {{"template", T::String}}, NativeParameter{"values", T::Dynamic}}, Format,
                    NativeCallMode::Replayable);
    Module.Function(
        "FormatNumber", {T::String, {{"value", T::Number}, {"precision", T::Number, Value::Number(-1)}}},
        [](NativeCallFrame& Frame)
        {
            double Precision = Frame.ArgumentOrDefault(1).AsNumber();
            if (Precision != std::trunc(Precision) || Precision < -1 || Precision > 100)
                return Value::Error("precision must be -1 or 0..100");
            return Value::String(NumberText(Frame.Argument(0).AsNumber(), static_cast<int>(Precision)));
        },
        NativeCallMode::Replayable);
    Module.Function(
        "FormatInt", {T::String, {{"value", T::Number}, {"radix", T::Number, Value::Number(10)}}},
        [](NativeCallFrame& Frame)
        {
            double Number = Frame.Argument(0).AsNumber();
            double Radix = Frame.ArgumentOrDefault(1).AsNumber();
            if (Number != std::trunc(Number) || std::abs(Number) > 9007199254740991.0)
                return Value::Error("FormatInt expects a safe integer");
            if (Radix != std::trunc(Radix) || Radix < 2 || Radix > 36)
                return Value::Error("radix must be 2..36");
            char Buffer[66];
            auto Result = std::to_chars(Buffer, Buffer + sizeof Buffer, static_cast<std::int64_t>(Number),
                                        static_cast<int>(Radix));
            return Value::String(std::string(Buffer, Result.ptr));
        },
        NativeCallMode::Replayable);
    Module.Constant("UTF8", T::String, Value::String("UTF-8"));
    Module.Constant("UTF16LE", T::String, Value::String("UTF-16LE"));
    for (bool Z : {false, true})
    {
        Module.Function(Z ? "EncodeZ" : "Encode", {T::Buffer, {{"text", T::String}, {"encoding", T::String}}},
                        [Z](NativeCallFrame& Frame)
                        {
                            auto A = Frame.Arguments();
                            ByteBufferLibrary Buffers(Frame.Machine());
                            if (A.size() != 2 || A[0].GetType() != ValueType::String)
                                return Value::Error("Encode expects a string and encoding");
                            bool Wide = IsWide(A[1]);
                            auto Bytes = A[0].AsString();
                            if (Z && Bytes.find('\0') != std::string::npos)
                                return Value::Error("embedded NUL in EncodeZ");
                            if (Wide)
                                Bytes = Utf16Bytes(Bytes);
                            if (Z)
                                Bytes.append(Wide ? 2 : 1, '\0');
                            return Buffers.Create(std::move(Bytes));
                        });
        Module.Function(Z ? "DecodeZ" : "Decode", {T::String, {{"buffer", T::Buffer}, {"encoding", T::String}}},
                        [Z](NativeCallFrame& Frame)
                        {
                            auto A = Frame.Arguments();
                            if (A.size() != 2)
                                return Value::Error("Decode expects a ByteBuffer and encoding");
                            auto* Data = ByteBufferData(A[0]);
                            if (!Data)
                                return Value::Error("Decode expects a ByteBuffer");
                            bool Wide = IsWide(A[1]);
                            std::string_view Bytes = *Data;
                            if (Z)
                            {
                                size_t I = 0, Width = Wide ? 2 : 1;
                                while (I + Width <= Bytes.size() && (Bytes[I] || (Wide && Bytes[I + 1])))
                                    I += Width;
                                if (I + Width > Bytes.size())
                                    return Value::Error("missing string terminator");
                                Bytes = Bytes.substr(0, I);
                            }
                            return Value::String(Wide ? FromUtf16(Bytes) : std::string(Bytes));
                        });
    }
    Module.Function("Length", {T::Number, {{"text", T::String}}},
                    [](NativeCallFrame& Frame)
                    {
                        auto a = Frame.Arguments();
                        if (a.size() != 1 || a[0].GetType() != ValueType::String)
                            return Value::Error("text.Length expects string");
                        return Value::Number(static_cast<double>(Offsets(a[0].AsString()).size() - 1));
                    });
    Module.Function(
        "Slice", {T::String, {{"text", T::String}, {"start", T::Number}, {"count", T::Number}}},
        [](NativeCallFrame& Frame)
        {
            auto a = Frame.Arguments();
            if (a.size() != 3 || a[0].GetType() != ValueType::String || !a[1].IsNumeric() || !a[2].IsNumeric())
                return Value::Error("text.Slice expects string, start, count");
            auto offsets = Offsets(a[0].AsString());
            auto start = a[1].AsNumber(), count = a[2].AsNumber();
            auto length = offsets.size() - 1;
            if (!std::isfinite(start) || !std::isfinite(count) || start < 0 || count < 0 ||
                std::trunc(start) != start || std::trunc(count) != count || start > length || count > length - start)
                return Value::Error("text.Slice range out of bounds");
            auto first = static_cast<std::size_t>(start), last = static_cast<std::size_t>(start + count);
            return Value::String(a[0].AsString().substr(offsets[first], offsets[last] - offsets[first]));
        });
    for (bool after : {false, true})
    {
        Module.Function(after ? "After" : "Before", {T::String, {{"text", T::String}, {"delimiter", T::String}}},
                        [after](NativeCallFrame& Frame)
                        {
                            auto a = Frame.Arguments();
                            if (a.size() != 2 || a[0].GetType() != ValueType::String ||
                                a[1].GetType() != ValueType::String || a[1].AsString().empty())
                                return Value::Error("text.Before/After expects string and nonempty delimiter");
                            const auto& value = a[0].AsString();
                            const auto& delimiter = a[1].AsString();
                            auto at = value.find(delimiter);
                            if (at == std::string::npos)
                                return after ? Value::String("") : a[0];
                            return Value::String(after ? value.substr(at + delimiter.size()) : value.substr(0, at));
                        });
    }
}
} // namespace

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModule()
{
    static const Feather::NativeModuleDescriptor descriptor{Guid, "text", nullptr};
    return &descriptor;
}

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypes(Feather::NativeRegistry& Registry)
{
    ExportText(Registry);
}
