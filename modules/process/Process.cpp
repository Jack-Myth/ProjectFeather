#include <Feather/NativeModule.h>
#include "Process.hpp"
#include "../SystemStrings.hpp"

namespace {
using namespace Feather;
using T = NativeValueType;
const ScriptObject& Fields(const Value& Input) {
    if (!Input.IsScriptObject() || Input.AsScriptObject()->IsArray())
        throw std::invalid_argument("expected an options or environment object");
    return *Input.AsScriptObject();
}

Value Run(NativeCallFrame& Frame) {
    Process::Command Command;
    Command.Arguments.push_back(SystemStrings::Checked(Frame.Argument(0).AsString()));
    if (Command.Arguments.front().empty()) return Value::Error("empty executable");
    const auto& Args = Frame.ArgumentOrDefault(1);
    if (Args.GetType() != ValueType::Null) {
        if (!Args.IsScriptObject() || !Args.AsScriptObject()->IsArray())
            return Value::Error("args must be an array of strings");
        for (const auto& Item : Args.AsScriptObject()->ExportArrayElements())
            Command.Arguments.push_back(SystemStrings::Checked(Item.AsString()));
    }
    const auto& Options = Frame.ArgumentOrDefault(2);
    if (Options.GetType() != ValueType::Null) {
        for (const auto& [Key, Item] : Fields(Options).GetOwnEntries()) {
            if (Key.AsString() == "Cwd") Command.Cwd = SystemStrings::Checked(Item.AsString());
            else if (Key.AsString() == "Env") {
                for (const auto& [Name, Text] : Fields(Item).GetOwnEntries())
                    Command.Env.emplace(SystemStrings::EnvName(Name.AsString()), SystemStrings::Checked(Text.AsString()));
            } else return Value::Error("unknown process.Run option");
        }
    }
    auto Result = Process::Execute(Command);
    auto* Object = Frame.Machine().CreateScriptObject();
    Object->SetRaw(Value::String("ExitCode"), Value::Number(Result.ExitCode));
    Object->SetRaw(Value::String("Stdout"), Value::String(std::move(Result.Stdout)));
    Object->SetRaw(Value::String("Stderr"), Value::String(std::move(Result.Stderr)));
    return Value::FromScript(Object);
}

void Export(NativeRegistry& Module) {
    Module.Function("Run", {T::Unspecified, {{"executable", T::String}, {"args", T::Dynamic, Value{}},
        {"options", T::Dynamic, Value{}}}}, Run);
}
} // namespace

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModuleV2() {
    static const Feather::NativeModuleDescriptor Descriptor{{{0x20,0xd2,0x51,0x63,0xf8,0xc7,0x43,0x0d,0xbb,0xf7,0x69,0x1d,0x20,0x6e,0x77,0xb3}}, "process", nullptr};
    return &Descriptor;
}

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypesV2(Feather::NativeRegistry& Registry) { Export(Registry); }
