#pragma once
#include <Feather/NativeModule.h>
#include <Feather/Protocol/Json.h>

namespace Feather::ScriptJson {
inline Value Decode(Vm& Machine, const Protocol::Json& Input) {
    if (Input.IsNull()) return {};
    if (Input.IsBool()) return Value::Bool(Input.Bool());
    if (Input.IsNumber()) return Value::Number(Input.Number());
    if (Input.IsString()) return Value::String(Input.String());
    if (Input.IsArray()) {
        auto* Array = Machine.CreateArray();
        for (const auto& Item : Input.Items()) Array->AppendArray(Decode(Machine, Item));
        return Value::FromScript(Array);
    }
    auto* Object = Machine.CreateScriptObject();
    for (const auto& [Name, Item] : Input.Members())
        Object->SetRawString(Name, Decode(Machine, Item));
    return Value::FromScript(Object);
}
} // namespace Feather::ScriptJson
