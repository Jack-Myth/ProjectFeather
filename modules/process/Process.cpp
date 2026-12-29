// process 原生模块入口：导出 ProcessResult、ChildProcess 类型以及 process.Run 与 process.Spawn 函数。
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

bool ParseCommand(NativeCallFrame& Frame, Process::Command& Command, Value& ErrorOut)
{
    Command.Arguments.push_back(SystemStrings::Checked(Frame.Argument(0).AsString()));
    if (Command.Arguments.front().empty())
    {
        ErrorOut = Value::Error("empty executable");
        return false;
    }
    const auto& Args = Frame.ArgumentOrDefault(1);
    if (Args.GetType() != ValueType::Null)
    {
        if (!Args.IsScriptObject() || !Args.AsScriptObject()->IsArray())
        {
            ErrorOut = Value::Error("args must be an array of strings");
            return false;
        }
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
            {
                ErrorOut = Value::Error("unknown process option");
                return false;
            }
        }
    }
    return true;
}

// 解析脚本传入的可执行路径、参数数组及选项（Cwd、HideWindow、Env）并调用平台 Execute。
Value Run(NativeCallFrame& Frame, NativeRegistry::ClassKey<Process::Result> Key)
{
    Process::Command Command;
    Value Error;
    if (!ParseCommand(Frame, Command, Error))
        return Error;
    return Key.In(Frame.Machine()).New(Process::Execute(Command));
}

Value SpawnProc(NativeCallFrame& Frame, NativeRegistry::ClassKey<std::shared_ptr<Process::ChildProcess>> Key)
{
    Process::Command Command;
    Value Error;
    if (!ParseCommand(Frame, Command, Error))
        return Error;
    return Key.In(Frame.Machine()).New(Process::Spawn(Command));
}

// 注册 ProcessResult、ChildProcess 类型及 process.Run / process.Spawn 绑定函数。
void Export(NativeRegistry& Module)
{
    auto Result = Module.Class<Process::Result>("ProcessResult");
    Result.Property("ExitCode", T::Number, [](const auto& R) { return Value::Number(R.ExitCode); });
    Result.Property("Stdout", T::String, [](const auto& R) { return Value::String(R.Stdout); });
    Result.Property("Stderr", T::String, [](const auto& R) { return Value::String(R.Stderr); });

    auto Child = Module.Class<std::shared_ptr<Process::ChildProcess>>("ChildProcess");
    auto ChildKey = Child.Key;
    Child.Property("Pid", T::Number, [](const auto& P) { return Value::Number(P->GetPid()); });
    Child.Method("IsRunning", {T::Bool, {}},
                 [ChildKey](NativeCallFrame& Frame)
                 { return Value::Bool(ChildKey.In(Frame.Machine()).Get(Frame.Receiver())->IsRunning()); });
    Child.Method("WriteStdin", {T::Number, {{"data", T::String}}},
                 [ChildKey](NativeCallFrame& Frame)
                 {
                     return Value::Number(ChildKey.In(Frame.Machine())
                                              .Get(Frame.Receiver())
                                              ->WriteStdin(Frame.Argument(0).AsString()));
                 });
    Child.Method("CloseStdin", {T::Void, {}},
                 [ChildKey](NativeCallFrame& Frame)
                 {
                     ChildKey.In(Frame.Machine()).Get(Frame.Receiver())->CloseStdin();
                     return Value{};
                 });
    Child.Method("ReadStdout", {T::String, {}},
                 [ChildKey](NativeCallFrame& Frame)
                 { return Value::String(ChildKey.In(Frame.Machine()).Get(Frame.Receiver())->ReadStdout()); });
    Child.Method("ReadStderr", {T::String, {}},
                 [ChildKey](NativeCallFrame& Frame)
                 { return Value::String(ChildKey.In(Frame.Machine()).Get(Frame.Receiver())->ReadStderr()); });
    Child.Method("Kill", {T::Bool, {}},
                 [ChildKey](NativeCallFrame& Frame)
                 { return Value::Bool(ChildKey.In(Frame.Machine()).Get(Frame.Receiver())->Kill()); });
    Child.Method("Wait", {Result.Key.Id, {}},
                 [ChildKey, ResKey = Result.Key](NativeCallFrame& Frame)
                 { return ResKey.In(Frame.Machine()).New(ChildKey.In(Frame.Machine()).Get(Frame.Receiver())->Wait()); });
    Child.Method("Dispose", {T::Void, {}},
                 [ChildKey](NativeCallFrame& Frame)
                 {
                     ChildKey.In(Frame.Machine()).Get(Frame.Receiver())->Dispose();
                     return Value{};
                 });
    Child.Method("IsDisposed", {T::Bool, {}},
                 [ChildKey](NativeCallFrame& Frame)
                 { return Value::Bool(ChildKey.In(Frame.Machine()).Get(Frame.Receiver())->IsDisposed()); });

    Module.Function("Run",
                    {Result.Key.Id,
                     {{"executable", T::String},
                      {"args", Result.Type("Array<string>"), Value{}},
                      {"options", T::Dynamic, Value{}}}},
                    [Key = Result.Key](NativeCallFrame& Frame) { return Run(Frame, Key); });

    Module.Function("Spawn",
                    {Child.Key.Id,
                     {{"executable", T::String},
                      {"args", Child.Type("Array<string>"), Value{}},
                      {"options", T::Dynamic, Value{}}}},
                    [Key = Child.Key](NativeCallFrame& Frame) { return SpawnProc(Frame, Key); });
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
