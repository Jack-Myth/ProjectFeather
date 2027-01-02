// os 原生模块：导出命令行参数、环境变量、工作目录、平台/架构标识及进程退出码读写接口。
#include <Feather/NativeModule.h>
#include "../SystemStrings.hpp"
#include <cmath>
#include <cstdlib>
#include <limits>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#endif

namespace
{
using namespace Feather;
using T = NativeValueType;
using namespace SystemStrings;

// 读取环境变量或仅检测其是否存在（Win32 使用动态扩容缓冲以支持任意长度宽字符串）。
Value ReadEnv(NativeCallFrame& Frame, bool PresenceOnly)
{
    const auto& Name = EnvName(Frame.Argument(0).AsString());
#ifdef _WIN32
    auto Key = Wide(Name);
    std::wstring Buffer(128, L'\0');
    for (;;)
    {
        SetLastError(ERROR_SUCCESS);
        DWORD Count = GetEnvironmentVariableW(Key.c_str(), Buffer.data(), static_cast<DWORD>(Buffer.size()));
        if (!Count)
        {
            auto Error = GetLastError();
            if (Error == ERROR_ENVVAR_NOT_FOUND)
                return PresenceOnly ? Value::Bool(false) : Value::String("");
            if (Error != ERROR_SUCCESS)
                return Value::Error("cannot read environment variable");
        }
        if (PresenceOnly)
            return Value::Bool(true);
        if (Count < Buffer.size())
        {
            Buffer.resize(Count);
            return Value::String(Utf8(Buffer));
        }
        Buffer.resize(Count);
    }
#else
    auto* Text = std::getenv(Name.c_str());
    if (PresenceOnly)
        return Value::Bool(Text != nullptr);
    return Value::String(Text ? Text : "");
#endif
}

// 设置或删除环境变量（双参为 SetEnv，单参为 UnsetEnv）。
Value ChangeEnv(NativeCallFrame& Frame)
{
    const auto& Name = EnvName(Frame.Argument(0).AsString());
    const auto* Text = Frame.Arguments().size() == 2 ? &Checked(Frame.Argument(1).AsString()) : nullptr;
#ifdef _WIN32
    auto WideText = Text ? Wide(*Text) : std::wstring{};
    bool Ok = SetEnvironmentVariableW(Wide(Name).c_str(), Text ? WideText.c_str() : nullptr) ||
              (!Text && GetLastError() == ERROR_ENVVAR_NOT_FOUND);
#else
    bool Ok = (Text ? setenv(Name.c_str(), Text->c_str(), 1) : unsetenv(Name.c_str())) == 0;
#endif
    return Ok ? Value::Bool(true) : Value::Error("cannot change environment variable");
}

// 注册 os 模块的全部系统环境与进程信息绑定函数。
void Export(NativeRegistry& Module)
{
    Module.Function("Args", {T::Generic(Module.Declaration().Id, "Array<string>"), {}},
                    [](NativeCallFrame& Frame)
                    {
                        auto* Args =
                            Frame.Machine().CreateArray(Frame.Machine().PrimitiveDescriptor(ValueType::String));
                        for (const auto& Text : Frame.Machine().GetScriptArgs())
                            Args->AppendArray(Value::String(Text));
                        return Value::FromScript(Args);
                    });
    Module.Function("GetEnv", {T::String, {{"name", T::String}}},
                    [](NativeCallFrame& Frame) { return ReadEnv(Frame, false); });
    Module.Function("HasEnv", {T::Bool, {{"name", T::String}}},
                    [](NativeCallFrame& Frame) { return ReadEnv(Frame, true); });
    Module.Function("SetEnv", {T::Bool, {{"name", T::String}, {"value", T::String}}}, ChangeEnv);
    Module.Function("UnsetEnv", {T::Bool, {{"name", T::String}}}, ChangeEnv);
    Module.Function("Cwd", {T::String, {}}, [](NativeCallFrame&)
                    { return Value::String(FileModulePath::ToUtf8(std::filesystem::current_path())); });
    Module.Function("SetCwd", {T::Bool, {{"path", T::String}}},
                    [](NativeCallFrame& Frame)
                    {
                        std::filesystem::current_path(FileModulePath::FromUtf8(Checked(Frame.Argument(0).AsString())));
                        return Value::Bool(true);
                    });
    Module.Function("Platform", {T::String, {}},
                    [](NativeCallFrame&)
                    {
#ifdef _WIN32
                        return Value::String("windows");
#elif defined(__EMSCRIPTEN__)
        return Value::String("web");
#elif defined(__APPLE__)
        return Value::String("macos");
#elif defined(__linux__)
        return Value::String("linux");
#else
        return Value::String("unknown");
#endif
                    });
    Module.Function("Arch", {T::String, {}},
                    [](NativeCallFrame&)
                    {
#if defined(__EMSCRIPTEN__)
                        return Value::String("wasm32");
#elif defined(_M_X64) || defined(__x86_64__)
                        return Value::String("x64");
#elif defined(_M_ARM64) || defined(__aarch64__)
        return Value::String("arm64");
#elif defined(_M_IX86) || defined(__i386__)
        return Value::String("x86");
#elif defined(__arm__) || defined(_M_ARM)
        return Value::String("arm");
#else
        return Value::String("unknown");
#endif
                    });
    Module.Function("SetExitCode", {T::Bool, {{"code", T::Number}}},
                    [](NativeCallFrame& Frame)
                    {
                        double Code = Frame.Argument(0).AsNumber();
                        if (Code != std::trunc(Code) || Code < std::numeric_limits<int>::min() ||
                            Code > std::numeric_limits<int>::max())
                            return Value::Error("exit code must be a signed integer");
                        Frame.Machine().SetExitCode(static_cast<int>(Code));
                        return Value::Bool(true);
                    });
    Module.Function("GetExitCode", {T::Number, {}},
                    [](NativeCallFrame& Frame) { return Value::Number(Frame.Machine().GetExitCode()); });
}
} // namespace

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModule()
{
    static const Feather::NativeModuleDescriptor Descriptor{
        {{0xb2, 0x75, 0x2c, 0x84, 0xe3, 0x45, 0x40, 0x27, 0x82, 0x90, 0xb2, 0x55, 0x6d, 0xa9, 0x26, 0xfe}},
        "os",
        nullptr};
    return &Descriptor;
}

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypes(Feather::NativeRegistry& Registry)
{
    Export(Registry);
}
