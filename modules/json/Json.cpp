// json 原生模块：向脚本导出 JSON 解析（Parse）、安全字段读取（GetOrDefault）与序列化（Stringify）。
#include "../ScriptJson.hpp"
#include <cmath>
#include <limits>
#include <unordered_set>

namespace
{
using namespace Feather;
using T = NativeValueType;
using Protocol::Json;

// 将脚本 Value 递归编码为 Protocol::Json（限制最大嵌套深度 64 并检测循环引用与非有限浮点数）。
Json Encode(const Value& Input, std::unordered_set<const ScriptObject*>& Active)
{
    if (Active.size() >= 64)
        throw std::invalid_argument("JSON nesting limit exceeded");
    switch (Input.GetType())
    {
    case ValueType::Null:
        return {};
    case ValueType::Bool:
        return Input.AsBool();
    case ValueType::Byte:
        return static_cast<double>(Input.AsByte());
    case ValueType::Number:
        if (!std::isfinite(Input.AsNumber()))
            throw std::invalid_argument("non-finite JSON number");
        return Input.AsNumber();
    case ValueType::String:
        return Input.AsString();
    default:
        break;
    }
    if (!Input.IsScriptObject())
        throw std::invalid_argument("unsupported JSON value");
    auto* Object = Input.AsScriptObject();
    if (!Active.insert(Object).second)
        throw std::invalid_argument("cyclic JSON value");
    Json Result;
    if (Object->IsArray())
    {
        Json::Array Items;
        for (std::size_t I = 0; I < Object->GetArrayLength(); ++I)
            Items.push_back(Encode(Object->GetArrayElement(I), Active));
        Result = std::move(Items);
    }
    else
    {
        Json::Object Fields;
        for (const auto& [Key, Item] : Object->GetOwnEntries())
        {
            if (Key.GetType() != ValueType::String)
                throw std::invalid_argument("JSON object keys must be strings");
            Fields.emplace(Key.AsString(), Encode(Item, Active));
        }
        Result = std::move(Fields);
    }
    Active.erase(Object);
    return Result;
}

// 注册 json 模块的 Parse、GetOrDefault 与 Stringify 绑定函数。
void Export(NativeRegistry& Module)
{
    Module.Function("Parse", {T::Dynamic, {{"text", T::String}}}, [](NativeCallFrame& Frame)
                    { return ScriptJson::Decode(Frame.Machine(), Protocol::ParseJson(Frame.Argument(0).AsString())); });
    Module.Function(
        "GetOrDefault", {T::Dynamic, {{"value", T::Dynamic}, {"key", T::String}, {"fallback", T::Dynamic, Value{}}}},
        [](NativeCallFrame& Frame)
        {
            const auto& V = Frame.Argument(0);
            if (!V.IsScriptObject() || V.AsScriptObject()->IsArray() || V.AsScriptObject()->GetClassModule())
                return Value::Error("expected JSON object");
            auto Field = V.AsScriptObject()->GetRaw(Frame.Argument(1));
            return Field ? *Field : Frame.ArgumentOrDefault(2);
        });
    Module.Function("Stringify", {T::String, {{"value", T::Dynamic}, {"indent", T::Number, Value::Number(0)}}},
                    [](NativeCallFrame& Frame)
                    {
                        double Indent = Frame.ArgumentOrDefault(1).AsNumber();
                        if (Indent != std::trunc(Indent) || Indent < 0 || Indent > std::numeric_limits<unsigned>::max())
                            return Value::Error("indent must be a nonnegative integer");
                        std::unordered_set<const ScriptObject*> Active;
                        return Value::String(
                            Protocol::EncodeJson(Encode(Frame.Argument(0), Active), static_cast<unsigned>(Indent)));
                    });
}
} // namespace

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModule()
{
    static const Feather::NativeModuleDescriptor Descriptor{
        {{0x9e, 0xdd, 0xf7, 0x88, 0x11, 0x67, 0x49, 0xb3, 0xa1, 0x89, 0xd4, 0x9c, 0x76, 0xba, 0x09, 0xa3}},
        "json",
        nullptr};
    return &Descriptor;
}

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypes(Feather::NativeRegistry& Registry)
{
    Export(Registry);
}
