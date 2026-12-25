// json 原生模块：向脚本导出 JSON 解析（Parse）、安全字段读取（GetOrDefault）与序列化（Stringify）。
#include <Feather/NativeModule.h>
#include <Feather/Protocol/Json.h>
#include <cmath>
#include <limits>

namespace
{
using namespace Feather;
using T = NativeValueType;

// 注册 json 模块的 Parse、GetOrDefault 与 Stringify 绑定函数。
void Export(NativeRegistry& Module)
{
    Module.Function("Parse", {T::Dynamic, {{"text", T::String}}}, [](NativeCallFrame& Frame)
                    { return Protocol::ParseJsonToScript(Frame.Machine(), Frame.Argument(0).AsString()); });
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
                        return Value::String(
                            Protocol::EncodeScriptToJson(Frame.Argument(0), static_cast<unsigned>(Indent)));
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
