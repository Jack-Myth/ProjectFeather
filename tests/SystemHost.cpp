#include "../src/Cli/NativeModules.h"
#include <Feather/Compiler.h>
#include <Feather/ByteBuffer.h>
#include <iostream>
#include <limits>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#undef GetMessage
#endif
#include <stdexcept>

using namespace Feather;

namespace
{
void Check(bool Ok, const char* Message)
{
    if (!Ok)
        throw std::runtime_error(Message);
}

Value Call(const Value& Module, const char* Name, const std::vector<Value>& Args = {})
{
    auto Member = Module.AsNativeObject()->GetMember(Value::String(Name));
    return Member.AsNativeObject()->Call(Args);
}
} // namespace

int main(int Count, char** Args)
{
    try
    {
#ifdef _WIN32
        if (Count == 2 && std::string_view(Args[1]) == "--check-hidden-console")
            return GetConsoleWindow() == nullptr ? 0 : 1;
#endif
        Check(Count == 2, "expected native module directory");
        Cli::NativeModules Modules(std::cin, std::cout);
        Vm Machine(Compile("").Program);
        const std::vector<std::filesystem::path> Paths{Args[1]};
        auto Resolve = [&](std::string_view Name) -> std::optional<CompiledProgram>
        {
            auto Decl = Modules.Export(Name, Modules.LibraryPath(Paths.front(), Name));
            if (!Decl)
                return {};
            return CompileNativeDeclarations(*Decl);
        };
        for (auto Source : {
                 "import os; def f(): number { return os.Args()[0]; }",
                 "import stdio; def f(): string { return stdio.IO.Stat(\".\").Size; }",
                 "import process; def f(a: Array<number>) { process.Run(\"cli\", a); }",
                 "import time; def f(): bool { return time.ToUtc(0).Year; }",
                 "import network; def f(s: network.Socket): string { return network.LocalAddress(s).Port; }",
                 "import type; def f(a: Array<number>) { type.String.Join(a, \"\"); }",
             })
        {
            bool Rejected = false;
            try
            {
                Compile(Source, Resolve);
            }
            catch (const std::exception& E)
            {
                Rejected = std::string_view(E.what()).find("expected ") != std::string_view::npos;
            }
            Check(Rejected, Source);
        }
        auto Os = Modules.Resolve(Machine, "os", Paths).value();
        auto Process = Modules.Resolve(Machine, "process", Paths).value();
#ifdef _WIN32
        auto* ProbeArgs = Machine.CreateArray();
        ProbeArgs->AppendArray(Value::String("--check-hidden-console"));
        auto* Options = Machine.CreateScriptObject();
        Options->SetRaw(Value::String("HideWindow"), Value::Bool(true));
        auto Probe =
            Call(Process, "Run", {Value::String(Args[0]), Value::FromScript(ProbeArgs), Value::FromScript(Options)});
        Check(Probe.AsNativeObject()->GetMember(Value::String("ExitCode")).AsNumber() == 0,
              "hidden child owns a console window");
#endif
        auto* BadArgs = Machine.CreateArray();
        BadArgs->AppendArray(Value::Bool(false));
        auto BadArgument = Call(Process, "Run", {Value::String("unused"), Value::FromScript(BadArgs)});
        Check(BadArgument.IsError() &&
                  static_cast<ErrorObject*>(BadArgument.AsObject())->GetMessage().find("string") != std::string::npos,
              "host call did not reject the non-string process argument");
        auto Json = Modules.Resolve(Machine, "json", Paths).value();
#ifdef _WIN32
        Check(Call(Os, "Platform").AsString() == "windows", "Windows platform identifier");
#elif defined(__APPLE__)
        Check(Call(Os, "Platform").AsString() == "macos", "macOS platform identifier");
#elif defined(__linux__)
        Check(Call(Os, "Platform").AsString() == "linux", "Linux platform identifier");
#endif
#if defined(_M_X64) || defined(__x86_64__)
        Check(Call(Os, "Arch").AsString() == "x64", "x64 architecture identifier");
#elif defined(_M_ARM64) || defined(__aarch64__)
        Check(Call(Os, "Arch").AsString() == "arm64", "arm64 architecture identifier");
#endif
        Machine.SetScriptArgs({"宿主", ""});
        auto ScriptArgs = Call(Os, "Args");
        Check(ScriptArgs.AsScriptObject()->GetArrayLength() == 2, "host argument count");
        Check(ScriptArgs.AsScriptObject()->GetArrayElement(0).AsString() == "宿主", "host argument bytes");
        ScriptArgs.AsScriptObject()->RemoveArrayAt(0);
        Check(Machine.GetScriptArgs().size() == 2, "os.Args must return a copy");
        Machine.SetExitCode(81);
        Check(Call(Os, "GetExitCode").AsNumber() == 81, "host exit code");
        Check(Call(Os, "SetExitCode", {Value::Number(-3)}).AsBool() && Machine.GetExitCode() == -3,
              "module exit code did not reach host");
        for (double Bad : {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity()})
        {
            Check(Call(Json, "Stringify", {Value::Number(Bad)}).IsError(), "non-finite JSON number");
            Check(Call(Os, "SetExitCode", {Value::Number(Bad)}).IsError(), "non-finite exit code");
        }
        Check(Machine.GetExitCode() == -3, "invalid exit code changed host state");
        auto EmptyObject = Call(Json, "Parse", {Value::String("{}")});
        auto EmptyArray = Call(Json, "Parse", {Value::String("[]")});
        Check(!EmptyObject.AsScriptObject()->IsArray() && EmptyArray.AsScriptObject()->IsArray(), "container identity");
        Check(Call(Json, "Stringify", {Os}).IsError(), "native module encoded as JSON");
        auto* Mixed = Machine.CreateScriptObject();
        Mixed->SetRaw(Value::Number(0), Value{});
        Check(Call(Json, "Stringify", {Value::FromScript(Mixed)}).IsError(), "numeric object key");
        auto Math = Modules.Resolve(Machine, "math", Paths).value();
        auto Random = Math.AsNativeObject()->GetMember(Value::String("Random"));
        Check(!Call(Random, "Seed", {Value::Number(1)}).IsError(), "seed default generator");
        auto Bytes = Call(Random, "Bytes", {Value::Number(9)});
        Check(ByteBufferData(Bytes) && *ByteBufferData(Bytes) == std::string("\xc5\x10\xc7\x0f\x6d\xaf\xf2\xb3\xea", 9),
              "xoshiro256** little-endian reference bytes");
        Cli::NativeModules OtherModules(std::cin, std::cout);
        auto OtherProgram = Compile("");
        Vm Other(OtherProgram.Program);
        auto OtherMath = OtherModules.Resolve(Other, "math", Paths).value();
        auto OtherRandom = OtherMath.AsNativeObject()->GetMember(Value::String("Random"));
        Call(OtherRandom, "Seed", {Value::Number(1)});
        Check(Call(OtherRandom, "NextFloat").AsNumber() == 0.7029218331588505, "second VM seed");
        Check(Call(Random, "NextFloat").AsNumber() == 0.5741057000197225, "default generator leaked across VMs");
        OtherModules.ReleaseRoots();
        Modules.ReleaseRoots();
        return 0;
    }
    catch (const std::exception& Failure)
    {
        std::cerr << Failure.what() << '\n';
        return 1;
    }
}
