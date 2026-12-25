// 协议层 JSON 解析与序列化实现（支持严格 UTF-8 校验、UTF-16 代理对与可选缩进格式化）。
#include <Feather/Protocol/Json.h>
#include <Feather/Utf8.hpp>

#include <Feather/Runtime.h>
#include "../Vm/Internal.h"
#include "../Object/MemberTable.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <stdexcept>
#include <unordered_set>
#include <vector>

namespace Feather::Protocol
{
namespace
{

// 递归下降 JSON 解析器：限制最大嵌套深度为 64，禁止对象重复键并校验有限数值与 UTF-8 编码。
class Parser final
{
public:
    explicit Parser(std::string_view Input) : Input(Input)
    {
    }

    Json Parse()
    {
        auto Result = ParseValue(0);
        Space();
        if (Position != Input.size())
            Fail();
        return Result;
    }

private:
    [[noreturn]] void Fail() const
    {
        throw std::invalid_argument("invalid JSON protocol message");
    }

    void Space()
    {
        while (Position < Input.size() && (Input[Position] == ' ' || Input[Position] == '\t' ||
                                           Input[Position] == '\r' || Input[Position] == '\n'))
            ++Position;
    }

    bool Take(char Expected)
    {
        Space();
        if (Position == Input.size() || Input[Position] != Expected)
            return false;
        ++Position;
        return true;
    }

    Json ParseValue(unsigned Depth)
    {
        if (Depth >= 64)
            Fail();
        Space();
        if (Position == Input.size())
            Fail();
        switch (Input[Position])
        {
        case '{':
            return ParseObject(Depth + 1);
        case '[':
            return ParseArray(Depth + 1);
        case '"':
            return Json(ParseString());
        case 't':
            Literal("true");
            return Json(true);
        case 'f':
            Literal("false");
            return Json(false);
        case 'n':
            Literal("null");
            return Json();
        default:
            return ParseNumber();
        }
    }

    void Literal(std::string_view Text)
    {
        if (Input.substr(Position, Text.size()) != Text)
            Fail();
        Position += Text.size();
    }

    Json ParseObject(unsigned Depth)
    {
        ++Position;
        Json::Object Result;
        if (Take('}'))
            return Result;
        while (true)
        {
            Space();
            if (Position == Input.size() || Input[Position] != '"')
                Fail();
            auto Name = ParseString();
            if (!Take(':'))
                Fail();
            if (!Result.emplace(std::move(Name), ParseValue(Depth)).second)
                Fail();
            if (Take('}'))
                return Result;
            if (!Take(','))
                Fail();
        }
    }

    Json ParseArray(unsigned Depth)
    {
        ++Position;
        Json::Array Result;
        if (Take(']'))
            return Result;
        while (true)
        {
            Result.push_back(ParseValue(Depth));
            if (Take(']'))
                return Result;
            if (!Take(','))
                Fail();
        }
    }

    std::uint32_t Hex4()
    {
        if (Position + 4 > Input.size())
            Fail();
        std::uint32_t Result = 0;
        for (unsigned I = 0; I < 4; ++I)
        {
            char C = Input[Position++];
            unsigned Digit = C >= '0' && C <= '9'   ? C - '0'
                             : C >= 'a' && C <= 'f' ? C - 'a' + 10
                             : C >= 'A' && C <= 'F' ? C - 'A' + 10
                                                    : 16;
            if (Digit == 16)
                Fail();
            Result = Result * 16 + Digit;
        }
        return Result;
    }

    std::string ParseString()
    {
        if (Input[Position++] != '"')
            Fail();
        std::string Result;
        while (Position < Input.size())
        {
            unsigned char C = static_cast<unsigned char>(Input[Position++]);
            if (C == '"')
            {
                ValidateUtf8(Result);
                return Result;
            }
            if (C < 0x20)
                Fail();
            if (C != '\\')
            {
                Result.push_back(static_cast<char>(C));
                continue;
            }
            if (Position == Input.size())
                Fail();
            switch (Input[Position++])
            {
            case '"':
                Result.push_back('"');
                break;
            case '\\':
                Result.push_back('\\');
                break;
            case '/':
                Result.push_back('/');
                break;
            case 'b':
                Result.push_back('\b');
                break;
            case 'f':
                Result.push_back('\f');
                break;
            case 'n':
                Result.push_back('\n');
                break;
            case 'r':
                Result.push_back('\r');
                break;
            case 't':
                Result.push_back('\t');
                break;
            case 'u':
            {
                // 解析 \uXXXX 转义，并将 UTF-16 高低代理对合并为完整 Unicode 码点。
                auto Point = Hex4();
                if (Point >= 0xd800 && Point <= 0xdbff)
                {
                    if (Position + 2 > Input.size() || Input[Position] != '\\' || Input[Position + 1] != 'u')
                        Fail();
                    Position += 2;
                    auto Low = Hex4();
                    if (Low < 0xdc00 || Low > 0xdfff)
                        Fail();
                    Point = 0x10000 + ((Point - 0xd800) << 10) + (Low - 0xdc00);
                }
                else if (Point >= 0xdc00 && Point <= 0xdfff)
                    Fail();
                AppendUtf8(Result, Point);
                break;
            }
            default:
                Fail();
            }
        }
        Fail();
    }

    Json ParseNumber()
    {
        auto Start = Position;
        if (Input[Position] == '-')
            ++Position;
        if (Position == Input.size())
            Fail();
        if (Input[Position] == '0')
            ++Position;
        else
        {
            if (Input[Position] < '1' || Input[Position] > '9')
                Fail();
            while (Position < Input.size() && Input[Position] >= '0' && Input[Position] <= '9')
                ++Position;
        }
        if (Position < Input.size() && Input[Position] == '.')
        {
            ++Position;
            auto Fraction = Position;
            while (Position < Input.size() && Input[Position] >= '0' && Input[Position] <= '9')
                ++Position;
            if (Fraction == Position)
                Fail();
        }
        if (Position < Input.size() && (Input[Position] == 'e' || Input[Position] == 'E'))
        {
            ++Position;
            if (Position < Input.size() && (Input[Position] == '+' || Input[Position] == '-'))
                ++Position;
            auto Exponent = Position;
            while (Position < Input.size() && Input[Position] >= '0' && Input[Position] <= '9')
                ++Position;
            if (Exponent == Position)
                Fail();
        }
        double Result = 0;
        auto Text = Input.substr(Start, Position - Start);
        auto Parsed = std::from_chars(Text.data(), Text.data() + Text.size(), Result);
        if (Parsed.ec != std::errc{} || Parsed.ptr != Text.data() + Text.size() || !std::isfinite(Result))
            Fail();
        return Json(Result);
    }

    std::string_view Input;
    std::size_t Position = 0;
};

void WriteString(std::string& Output, std::string_view Input)
{
    constexpr char Hex[] = "0123456789abcdef";
    Output.push_back('"');
    std::size_t Start = 0;
    for (std::size_t I = 0; I < Input.size(); ++I)
    {
        unsigned char C = static_cast<unsigned char>(Input[I]);
        if (C >= 0x20 && C != '"' && C != '\\')
            continue;
        if (I > Start)
            Output.append(Input.data() + Start, I - Start);
        switch (C)
        {
        case '"':
            Output.append("\\\"", 2);
            break;
        case '\\':
            Output.append("\\\\", 2);
            break;
        case '\b':
            Output.append("\\b", 2);
            break;
        case '\f':
            Output.append("\\f", 2);
            break;
        case '\n':
            Output.append("\\n", 2);
            break;
        case '\r':
            Output.append("\\r", 2);
            break;
        case '\t':
            Output.append("\\t", 2);
            break;
        default:
            Output.append("\\u00", 4);
            Output.push_back(Hex[C >> 4]);
            Output.push_back(Hex[C & 15]);
            break;
        }
        Start = I + 1;
    }
    if (Start < Input.size())
        Output.append(Input.data() + Start, Input.size() - Start);
    Output.push_back('"');
}

void WriteJson(std::string& Output, const Json& Input, unsigned Indent, std::size_t Depth)
{
    auto Line = [&](std::size_t Level)
    {
        if (Indent)
        {
            Output.push_back('\n');
            Output.append(Level * Indent, ' ');
        }
    };
    const auto& Data = Input.Get();
    if (std::holds_alternative<std::nullptr_t>(Data))
    {
        Output += "null";
        return;
    }
    if (auto Value = std::get_if<bool>(&Data))
    {
        Output += *Value ? "true" : "false";
        return;
    }
    if (auto Value = std::get_if<double>(&Data))
    {
        char Buffer[64];
        // 在 IEEE 754 安全整数范围内保留整数文本形式，便于模式敏感读取器（如 glTF 偏移量）解析。
        const bool Integer = std::abs(*Value) <= 9007199254740991.0 && std::trunc(*Value) == *Value;
        auto Result = std::to_chars(Buffer, Buffer + sizeof(Buffer), *Value,
                                    Integer ? std::chars_format::fixed : std::chars_format::general);
        if (Result.ec != std::errc{})
            throw std::runtime_error("cannot encode JSON number");
        Output.append(Buffer, Result.ptr);
        return;
    }
    if (auto Value = std::get_if<std::string>(&Data))
    {
        WriteString(Output, *Value);
        return;
    }
    if (auto Value = std::get_if<Json::Object>(&Data))
    {
        Output.push_back('{');
        bool First = true;
        for (const auto& [Name, Item] : *Value)
        {
            if (!First)
                Output.push_back(',');
            First = false;
            Line(Depth + 1);
            WriteString(Output, Name);
            Output += Indent ? ": " : ":";
            WriteJson(Output, Item, Indent, Depth + 1);
        }
        if (!First)
            Line(Depth);
        Output.push_back('}');
        return;
    }
    const auto& Value = std::get<Json::Array>(Data);
    Output.push_back('[');
    for (std::size_t I = 0; I < Value.size(); ++I)
    {
        if (I)
            Output.push_back(',');
        Line(Depth + 1);
        WriteJson(Output, Value[I], Indent, Depth + 1);
    }
    if (!Value.empty())
        Line(Depth);
    Output.push_back(']');
}

} // namespace

Json ParseJson(std::string_view Input)
{
    return Parser(Input).Parse();
}

struct ScriptJsonCodec
{
    class DirectParser final
    {
    public:
        DirectParser(Vm& Machine, std::string_view Input) : Machine(Machine), Input(Input)
        {
        }

        VmValue Parse()
        {
            auto Result = ParseValue(0);
            Space();
            if (Position != Input.size())
                Fail();
            return Result;
        }

    private:
        [[noreturn]] void Fail() const
        {
            throw std::invalid_argument("invalid JSON protocol message");
        }

        void Space()
        {
            while (Position < Input.size())
            {
                char C = Input[Position];
                if (C != ' ' && C != '\t' && C != '\r' && C != '\n')
                    break;
                ++Position;
            }
        }

        bool Take(char Expected)
        {
            Space();
            if (Position == Input.size() || Input[Position] != Expected)
                return false;
            ++Position;
            return true;
        }

        void Literal(std::string_view Text)
        {
            if (Position + Text.size() > Input.size() || std::memcmp(Input.data() + Position, Text.data(), Text.size()) != 0)
                Fail();
            Position += Text.size();
        }

        std::uint32_t Hex4()
        {
            if (Position + 4 > Input.size())
                Fail();
            std::uint32_t Result = 0;
            for (unsigned I = 0; I < 4; ++I)
            {
                char C = Input[Position++];
                unsigned Digit = C >= '0' && C <= '9'   ? C - '0'
                                 : C >= 'a' && C <= 'f' ? C - 'a' + 10
                                 : C >= 'A' && C <= 'F' ? C - 'A' + 10
                                                        : 16;
                if (Digit == 16)
                    Fail();
                Result = Result * 16 + Digit;
            }
            return Result;
        }

        VmValue ParseString()
        {
            if (Position == Input.size() || Input[Position++] != '"')
                Fail();
            const std::size_t Start = Position;
            bool HasHigh = false;
            while (Position < Input.size())
            {
                unsigned char C = static_cast<unsigned char>(Input[Position]);
                if (C == '"')
                {
                    std::string_view Slice(Input.data() + Start, Position - Start);
                    ++Position;
                    if (HasHigh)
                        ValidateUtf8(Slice);
                    return Machine.BoxString(Slice);
                }
                if (C == '\\')
                    break;
                if (C < 0x20)
                    Fail();
                if (C >= 0x80)
                    HasHigh = true;
                ++Position;
            }
            if (Position == Input.size())
                Fail();
            Scratch.assign(Input.data() + Start, Position - Start);
            while (Position < Input.size())
            {
                unsigned char C = static_cast<unsigned char>(Input[Position++]);
                if (C == '"')
                {
                    ValidateUtf8(Scratch);
                    return Machine.BoxString(Scratch);
                }
                if (C < 0x20)
                    Fail();
                if (C != '\\')
                {
                    Scratch.push_back(static_cast<char>(C));
                    continue;
                }
                if (Position == Input.size())
                    Fail();
                switch (Input[Position++])
                {
                case '"':
                    Scratch.push_back('"');
                    break;
                case '\\':
                    Scratch.push_back('\\');
                    break;
                case '/':
                    Scratch.push_back('/');
                    break;
                case 'b':
                    Scratch.push_back('\b');
                    break;
                case 'f':
                    Scratch.push_back('\f');
                    break;
                case 'n':
                    Scratch.push_back('\n');
                    break;
                case 'r':
                    Scratch.push_back('\r');
                    break;
                case 't':
                    Scratch.push_back('\t');
                    break;
                case 'u':
                {
                    auto Point = Hex4();
                    if (Point >= 0xd800 && Point <= 0xdbff)
                    {
                        if (Position + 2 > Input.size() || Input[Position] != '\\' || Input[Position + 1] != 'u')
                            Fail();
                        Position += 2;
                        auto Low = Hex4();
                        if (Low < 0xdc00 || Low > 0xdfff)
                            Fail();
                        Point = 0x10000 + ((Point - 0xd800) << 10) + (Low - 0xdc00);
                    }
                    else if (Point >= 0xdc00 && Point <= 0xdfff)
                        Fail();
                    AppendUtf8(Scratch, Point);
                    break;
                }
                default:
                    Fail();
                }
            }
            Fail();
        }

        VmValue ParseNumber()
        {
            auto Start = Position;
            if (Input[Position] == '-')
                ++Position;
            if (Position == Input.size())
                Fail();
            if (Input[Position] == '0')
                ++Position;
            else
            {
                if (Input[Position] < '1' || Input[Position] > '9')
                    Fail();
                while (Position < Input.size() && Input[Position] >= '0' && Input[Position] <= '9')
                    ++Position;
            }
            if (Position < Input.size() && Input[Position] == '.')
            {
                ++Position;
                auto Fraction = Position;
                while (Position < Input.size() && Input[Position] >= '0' && Input[Position] <= '9')
                    ++Position;
                if (Fraction == Position)
                    Fail();
            }
            if (Position < Input.size() && (Input[Position] == 'e' || Input[Position] == 'E'))
            {
                ++Position;
                if (Position < Input.size() && (Input[Position] == '+' || Input[Position] == '-'))
                    ++Position;
                auto Exponent = Position;
                while (Position < Input.size() && Input[Position] >= '0' && Input[Position] <= '9')
                    ++Position;
                if (Exponent == Position)
                    Fail();
            }
            double Result = 0;
            auto Text = Input.substr(Start, Position - Start);
            auto Parsed = std::from_chars(Text.data(), Text.data() + Text.size(), Result);
            if (Parsed.ec != std::errc{} || Parsed.ptr != Text.data() + Text.size() || !std::isfinite(Result))
                Fail();
            return VmValue::FromNumber(Result);
        }

        VmValue ParseObject(unsigned Depth)
        {
            ++Position;
            auto* Object = Machine.CreateScriptObject();
            if (Take('}'))
                return VmValue::FromScript(Object);
            while (true)
            {
                Space();
                if (Position == Input.size() || Input[Position] != '"')
                    Fail();
                auto Key = ParseString();
                if (!Take(':'))
                    Fail();
                ScriptObject::LookupKey Lookup(Key);
                if (Object->GetFieldValue(Lookup))
                    Fail();
                Object->SetFieldValue(Lookup, ParseValue(Depth));
                if (Take('}'))
                    return VmValue::FromScript(Object);
                if (!Take(','))
                    Fail();
            }
        }

        VmValue ParseArray(unsigned Depth)
        {
            ++Position;
            auto* Array = Machine.CreateArray();
            if (Take(']'))
                return VmValue::FromScript(Array);
            while (true)
            {
                Array->AppendArrayValue(ParseValue(Depth));
                if (Take(']'))
                    return VmValue::FromScript(Array);
                if (!Take(','))
                    Fail();
            }
        }

        VmValue ParseValue(unsigned Depth)
        {
            if (Depth >= 64)
                Fail();
            Space();
            if (Position == Input.size())
                Fail();
            switch (Input[Position])
            {
            case '{':
                return ParseObject(Depth + 1);
            case '[':
                return ParseArray(Depth + 1);
            case '"':
                return ParseString();
            case 't':
                Literal("true");
                return VmValue::FromBool(true);
            case 'f':
                Literal("false");
                return VmValue::FromBool(false);
            case 'n':
                Literal("null");
                return VmValue::Null();
            default:
                return ParseNumber();
            }
        }

        Vm& Machine;
        std::string_view Input;
        std::size_t Position = 0;
        std::string Scratch;
    };

    static void WriteNumber(std::string& Output, double Value)
    {
        if (!std::isfinite(Value))
            throw std::invalid_argument("non-finite JSON number");
        char Buffer[64];
        const bool Integer = std::abs(Value) <= 9007199254740991.0 && std::trunc(Value) == Value;
        auto Result = std::to_chars(Buffer, Buffer + sizeof(Buffer), Value,
                                    Integer ? std::chars_format::fixed : std::chars_format::general);
        if (Result.ec != std::errc{})
            throw std::runtime_error("cannot encode JSON number");
        Output.append(Buffer, Result.ptr);
    }

    static void WriteVmValue(std::string& Output, VmValue Input, unsigned Indent, std::size_t Depth,
                             std::unordered_set<const ScriptObject*>& Active)
    {
        if (Active.size() >= 64)
            throw std::invalid_argument("JSON nesting limit exceeded");
        if (Input.IsNull())
        {
            Output.append("null", 4);
            return;
        }
        if (Input.IsBool())
        {
            if (Input.AsBool())
                Output.append("true", 4);
            else
                Output.append("false", 5);
            return;
        }
        if (Input.IsByte())
        {
            WriteNumber(Output, static_cast<double>(Input.AsByte()));
            return;
        }
        if (Input.IsNumber())
        {
            WriteNumber(Output, Input.AsNumber());
            return;
        }
        if (Input.IsString())
        {
            WriteString(Output, Input.AsString());
            return;
        }
        if (!Input.IsScriptObject())
            throw std::invalid_argument("unsupported JSON value");
        WriteScriptObject(Output, Input.AsScriptObject(), Indent, Depth, Active);
    }

    static void WriteScriptObject(std::string& Output, const ScriptObject* Object, unsigned Indent, std::size_t Depth,
                                  std::unordered_set<const ScriptObject*>& Active)
    {
        if (Active.size() >= 64)
            throw std::invalid_argument("JSON nesting limit exceeded");
        if (!Active.insert(Object).second)
            throw std::invalid_argument("cyclic JSON value");
        auto Line = [&](std::size_t Level)
        {
            if (Indent)
            {
                Output.push_back('\n');
                Output.append(Level * Indent, ' ');
            }
        };
        if (Object->IsArray())
        {
            const auto& Storage = Object->Elements();
            Output.push_back('[');
            for (std::size_t I = 0; I < Storage.Size; ++I)
            {
                if (I)
                    Output.push_back(',');
                Line(Depth + 1);
                WriteVmValue(Output, Storage.Get(I), Indent, Depth + 1, Active);
            }
            if (Storage.Size)
                Line(Depth);
            Output.push_back(']');
        }
        else
        {
            std::vector<std::pair<std::string_view, VmValue>> Entries;
            if (Object->Shape)
            {
                Entries.reserve(Object->Shape->FieldSlots.size());
                for (const auto& [Key, Slot] : Object->Shape->FieldSlots)
                {
                    if (Key.Type != ValueType::String)
                        throw std::invalid_argument("JSON object keys must be strings");
                    Entries.emplace_back(Key.Text, Object->ReadSlot(Slot));
                }
            }
            else
            {
                const auto* Table = Object->Members();
                Entries.reserve(Table->Count);
                for (const auto& B : Table->Buckets)
                {
                    if (B.Key.IsNull())
                        continue;
                    if (!B.Key.IsString())
                        throw std::invalid_argument("JSON object keys must be strings");
                    Entries.emplace_back(B.Key.AsString(), B.Value);
                }
            }
            std::sort(Entries.begin(), Entries.end(),
                      [](const auto& A, const auto& B) { return A.first < B.first; });
            Output.push_back('{');
            for (std::size_t I = 0; I < Entries.size(); ++I)
            {
                if (I)
                    Output.push_back(',');
                Line(Depth + 1);
                WriteString(Output, Entries[I].first);
                Output.append(Indent ? ": " : ":", Indent ? 2 : 1);
                WriteVmValue(Output, Entries[I].second, Indent, Depth + 1, Active);
            }
            if (!Entries.empty())
                Line(Depth);
            Output.push_back('}');
        }
        Active.erase(Object);
    }

    static std::string EncodeValue(const Value& Input, unsigned Indent)
    {
        std::string Output;
        Output.reserve(256);
        switch (Input.GetType())
        {
        case ValueType::Null:
            Output.append("null", 4);
            return Output;
        case ValueType::Bool:
            Output.append(Input.AsBool() ? "true" : "false");
            return Output;
        case ValueType::Byte:
            WriteNumber(Output, static_cast<double>(Input.AsByte()));
            return Output;
        case ValueType::Number:
            WriteNumber(Output, Input.AsNumber());
            return Output;
        case ValueType::String:
            WriteString(Output, Input.AsString());
            return Output;
        default:
            break;
        }
        if (!Input.IsScriptObject())
            throw std::invalid_argument("unsupported JSON value");
        std::unordered_set<const ScriptObject*> Active;
        WriteScriptObject(Output, Input.AsScriptObject(), Indent, 0, Active);
        return Output;
    }
};

Value ParseJsonToScript(Vm& Machine, std::string_view Input)
{
    return Vm::ExportValue(ScriptJsonCodec::DirectParser(Machine, Input).Parse());
}

std::string EncodeScriptToJson(const Value& Input, unsigned Indent)
{
    return ScriptJsonCodec::EncodeValue(Input, Indent);
}

std::string EncodeJson(const Json& Input)
{
    return EncodeJson(Input, 0);
}

std::string EncodeJson(const Json& Input, unsigned Indent)
{
    std::string Result;
    WriteJson(Result, Input, Indent, 0);
    return Result;
}

const Json* Find(const Json::Object& Object, std::string_view Name)
{
    auto Found = Object.find(std::string(Name));
    return Found == Object.end() ? nullptr : &Found->second;
}

// 提取并校验非负安全整数（不超过 2^53 - 1）。
std::uint64_t Integer(const Json& Input, std::string_view Name)
{
    if (!Input.IsNumber() || Input.Number() < 0 || std::floor(Input.Number()) != Input.Number() ||
        Input.Number() > 9'007'199'254'740'991.0)
        throw std::invalid_argument(std::string(Name) + " must be a nonnegative integer");
    return static_cast<std::uint64_t>(Input.Number());
}

} // namespace Feather::Protocol
