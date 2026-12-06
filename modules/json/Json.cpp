#include <Feather/NativeModule.h>
#include <Feather/Protocol/Json.h>
#include <cmath>
#include <limits>
#include <unordered_set>

namespace {
using namespace Feather;
using T = NativeValueType;
using Protocol::Json;

Value Decode(Vm& Machine, const Json& Input) {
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
        Object->SetRaw(Value::String(Name), Decode(Machine, Item));
    return Value::FromScript(Object);
}

Json Encode(const Value& Input, std::unordered_set<const ScriptObject*>& Active) {
    if (Active.size() >= 64) throw std::invalid_argument("JSON nesting limit exceeded");
    switch (Input.GetType()) {
    case ValueType::Null: return {};
    case ValueType::Bool: return Input.AsBool();
    case ValueType::Byte: return static_cast<double>(Input.AsByte());
    case ValueType::Number:
        if (!std::isfinite(Input.AsNumber())) throw std::invalid_argument("non-finite JSON number");
        return Input.AsNumber();
    case ValueType::String: return Input.AsString();
    default: break;
    }
    if (!Input.IsScriptObject()) throw std::invalid_argument("unsupported JSON value");
    auto* Object = Input.AsScriptObject();
    if (!Active.insert(Object).second) throw std::invalid_argument("cyclic JSON value");
    Json Result;
    if (Object->IsArray()) {
        Json::Array Items;
        for (std::size_t I = 0; I < Object->GetArrayLength(); ++I)
            Items.push_back(Encode(Object->GetArrayElement(I), Active));
        Result = std::move(Items);
    } else {
        Json::Object Fields;
        for (const auto& [Key, Item] : Object->GetOwnEntries()) {
            if (Key.GetType() != ValueType::String) throw std::invalid_argument("JSON object keys must be strings");
            Fields.emplace(Key.AsString(), Encode(Item, Active));
        }
        Result = std::move(Fields);
    }
    Active.erase(Object);
    return Result;
}

void Export(NativeRegistry& Module) {
    Module.Function("Parse", {T::Unspecified, {{"text", T::String}}}, [](NativeCallFrame& Frame) {
        return Decode(Frame.Machine(), Protocol::ParseJson(Frame.Argument(0).AsString()));
    });
    Module.Function("Stringify", {T::String, {{"value", T::Dynamic}, {"indent", T::Number, Value::Number(0)}}}, [](NativeCallFrame& Frame) {
        double Indent = Frame.ArgumentOrDefault(1).AsNumber();
        if (Indent != std::trunc(Indent) || Indent < 0 || Indent > std::numeric_limits<unsigned>::max())
            return Value::Error("indent must be a nonnegative integer");
        std::unordered_set<const ScriptObject*> Active;
        return Value::String(Protocol::EncodeJson(Encode(Frame.Argument(0), Active), static_cast<unsigned>(Indent)));
    });
}
} // namespace

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModuleV3() {
    static const Feather::NativeModuleDescriptor Descriptor{{{0x9e,0xdd,0xf7,0x88,0x11,0x67,0x49,0xb3,0xa1,0x89,0xd4,0x9c,0x76,0xba,0x09,0xa3}}, "json", nullptr};
    return &Descriptor;
}

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypesV3(Feather::NativeRegistry& Registry) { Export(Registry); }
