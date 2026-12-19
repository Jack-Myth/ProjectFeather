// 提供协议层 JSON 到 Feather 脚本 Value（数组、对象及基本类型）的递归解码工具。
#pragma once
#include <Feather/NativeModule.h>
#include <Feather/Protocol/Json.h>

namespace Feather::ScriptJson
{
// 将 Protocol::Json 递归解码为 VM 托管的脚本 Value。
inline Value Decode(Vm& Machine, const Protocol::Json& Input)
{
    if (Input.IsNull())
        return {};
    if (Input.IsBool())
        return Value::Bool(Input.Bool());
    if (Input.IsNumber())
        return Value::Number(Input.Number());
    if (Input.IsString())
        return Value::String(Input.String());
    if (Input.IsArray())
    {
        auto* Array = Machine.CreateArray();
        for (const auto& Item : Input.Items())
            Array->AppendArray(Decode(Machine, Item));
        return Value::FromScript(Array);
    }
    auto* Object = Machine.CreateScriptObject();
    for (const auto& [Name, Item] : Input.Members())
        Object->SetRawString(Name, Decode(Machine, Item));
    return Value::FromScript(Object);
}
} // namespace Feather::ScriptJson
