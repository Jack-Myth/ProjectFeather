#pragma once
// 提供调试协议与 DAP 适配器共用的轻量级 JSON 值类型及编解码工具。

#include <Feather/Export.h>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace Feather
{
class Vm;
class Value;
} // namespace Feather

namespace Feather::Protocol
{

// 基于 std::variant 的不可变风格 JSON 值容器，支持 null/bool/number/string/object/array。
class Json final
{
public:
    using Object = std::map<std::string, Json>;
    using Array = std::vector<Json>;
    using Storage = std::variant<std::nullptr_t, bool, double, std::string, Object, Array>;

    Json() : Data(nullptr)
    {
    }

    Json(std::nullptr_t) : Data(nullptr)
    {
    }

    Json(bool Input) : Data(Input)
    {
    }

    Json(double Input) : Data(Input)
    {
    }

    Json(std::uint64_t Input) : Data(static_cast<double>(Input))
    {
    }

    Json(std::string Input) : Data(std::move(Input))
    {
    }

    Json(std::string_view Input) : Data(std::string(Input))
    {
    }

    Json(const char* Input) : Data(std::string(Input))
    {
    }

    Json(Object Input) : Data(std::move(Input))
    {
    }

    Json(Array Input) : Data(std::move(Input))
    {
    }

    bool IsNull() const
    {
        return std::holds_alternative<std::nullptr_t>(Data);
    }

    bool IsBool() const
    {
        return std::holds_alternative<bool>(Data);
    }

    bool IsNumber() const
    {
        return std::holds_alternative<double>(Data);
    }

    bool IsString() const
    {
        return std::holds_alternative<std::string>(Data);
    }

    bool IsObject() const
    {
        return std::holds_alternative<Object>(Data);
    }

    bool IsArray() const
    {
        return std::holds_alternative<Array>(Data);
    }

    bool Bool() const
    {
        return std::get<bool>(Data);
    }

    double Number() const
    {
        return std::get<double>(Data);
    }

    const std::string& String() const
    {
        return std::get<std::string>(Data);
    }

    const Object& Members() const
    {
        return std::get<Object>(Data);
    }

    const Array& Items() const
    {
        return std::get<Array>(Data);
    }

    const Storage& Get() const
    {
        return Data;
    }

private:
    Storage Data;
};

// 解析 UTF-8 JSON 文本；格式非法时抛出异常。
FEATHER_API Json ParseJson(std::string_view Input);
// 直接将 UTF-8 JSON 文本流式解析为 VM 托管的脚本 Value（跳过 Protocol::Json 中间树）。
FEATHER_API Value ParseJsonToScript(Vm& Machine, std::string_view Input);
// 将 JSON 值编码为紧凑单行字符串。
FEATHER_API std::string EncodeJson(const Json& Input);
// 将 JSON 值编码为按指定空格数缩进的格式化字符串。
FEATHER_API std::string EncodeJson(const Json& Input, unsigned Indent);
// 直接将脚本 Value 流式序列化为 JSON 字符串（跳过 Protocol::Json 中间树，键按字典序输出）。
FEATHER_API std::string EncodeScriptToJson(const Value& Input, unsigned Indent = 0);
// 在 JSON 对象中按名称查找成员，未找到时返回 nullptr。
FEATHER_API const Json* Find(const Json::Object& Object, std::string_view Name);
// 将 JSON 数值安全提取为非负整数（用于协议字段校验），无效时抛出异常。
FEATHER_API std::uint64_t Integer(const Json& Input, std::string_view Name);

} // namespace Feather::Protocol
