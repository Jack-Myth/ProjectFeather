// process 原生模块入口：导出 ProcessResult 类型与同步子进程执行函数 process.Run。
#include <Feather/NativeModule.h>
#include "Process.hpp"
#include "../SystemStrings.hpp"

namespace
{
using namespace Feather;
using T = NativeValueType;

const ScriptObject& Fields(const Value& Input)
{
    if (!Input.IsScriptObject() || Input.AsScriptObject()->IsArray())
        throw std::invalid_argument("expected an options or environment object");
    return *Input.AsScriptObject();
}

// 解析脚本传入的可执行路径、参数数组及选项（Cwd、HideWindow、Env）并调用平台 Execute。
Value Run(NativeCallFrame& Frame, NativeRegistry::ClassKey<Process::Result> Key)
{
    Process::Command Command;
    Command.Arguments.push_back(SystemStrings::Checked(Frame.Argument(0).AsString()));
    if (Command.Arguments.front().empty())
        return Value::Error("empty executable");
    const auto& Args = Frame.ArgumentOrDefault(1);
    if (Args.GetType() != ValueType::Null)
    {
        if (!Args.IsScriptObject() || !Args.AsScriptObject()->IsArray())
            return Value::Error("args must be an array of strings");
        for (const auto& Item : Args.AsScriptObject()->ExportArrayElements())
            Command.Arguments.push_back(SystemStrings::Checked(Item.AsString()));
    }
    const auto& Options = Frame.ArgumentOrDefault(2);
    if (Options.GetType() != ValueType::Null)
    {
        for (const auto& [Key, Item] : Fields(Options).GetOwnEntries())
        {
            if (Key.AsString() == "Cwd")
                Command.Cwd = SystemStrings::Checked(Item.AsString());
            else if (Key.AsString() == "HideWindow")
                Command.HideWindow = Item.AsBool();
            else if (Key.AsString() == "Env")
            {
                for (const auto& [Name, Text] : Fields(Item).GetOwnEntries())
                    Command.Env.emplace(SystemStrings::EnvName(Name.AsString()),
                                        SystemStrings::Checked(Text.AsString()));
            }
            else
                return Value::Error("unknown process.Run option");
        }
    }
    return Key.In(Frame.Machine()).New(Process::Execute(Command));
}

// 注册 ProcessResult 类型及 process.Run 绑定函数。
void Export(NativeRegistry& Module)
{
    auto Result = Module.Class<Process::Result>("ProcessResult");
    Result.Property("ExitCode", T::Number, [](const auto& R) { return Value::Number(R.ExitCode); });
    Result.Property("Stdout", T::String, [](const auto& R) { return Value::String(R.Stdout); });
    Result.Property("Stderr", T::String, [](const auto& R) { return Value::String(R.Stderr); });
    Module.Function("Run",
                    {Result.Key.Id,
                     {{"executable", T::String},
                      {"args", Result.Type("Array<string>"), Value{}},
                      {"options", T::Dynamic, Value{}}}},
                    [Key = Result.Key](NativeCallFrame& Frame) { return Run(Frame, Key); });
}
} // namespace

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModule()
{
    static const Feather::NativeModuleDescriptor Descriptor{
        {{0x20, 0xd2, 0x51, 0x63, 0xf8, 0xc7, 0x43, 0x0d, 0xbb, 0xf7, 0x69, 0x1d, 0x20, 0x6e, 0x77, 0xb3}},
        "process",
        nullptr};
    return &Descriptor;
}

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypes(Feather::NativeRegistry& Registry)
{
    Export(Registry);
}
