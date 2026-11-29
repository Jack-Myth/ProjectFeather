#include <Feather/Compiler.hpp>
#include <iostream>
#include <stdexcept>
using namespace Feather;
void Check(bool Good, const char* Message) {
    if (!Good) throw std::runtime_error(Message);
}
int main() {
    try {
        auto Program = Compile(R"(
            var alias = get_type;
            def f() { return null; }
            def inspect(v) { return alias(v); }
            def main() {
                var r = object();
                r[0] = get_type(null); r[1] = get_type(false);
                r[2] = get_type(byte(255)); r[3] = get_type(255);
                r[4] = get_type("hello"); r[5] = get_type(object());
                r[6] = get_type(f); try { byte(256); } catch (err) { r[7] = get_type(err); }
                r[8] = get_type(get_type); try { get_type(); } catch (err) { r[9] = get_type(err); }
                try { get_type(1, 2); } catch (err) { r[10] = get_type(err); }
                r[11] = get_type(byte(1) + byte(2));
                return r;
            }
        )");
        Vm Machine(Program.Program);
        Program.Initialize(Machine);
        auto Result = Machine.Run(Program.Functions.at("main"));
        auto Root = Machine.AddToRoot(Result);
        const char* Expected[] = {"null", "bool", "byte", "number", "string",
            "ScriptObject", "Function", "Error", "NativeObject", "Error", "Error", "number"};
        for (int I = 0; I < 12; ++I) {
            auto Item = Result.AsScriptObject()->GetRaw(Value::Number(I));
            Check(Item && Item->AsString() == Expected[I], "type name mismatch");
        }
        Machine.SetGlobal("get_type", Value::Number(7));
        Check(Machine.Run(Program.Functions.at("inspect"), {Value::Byte(0)}).AsString() == "byte",
              "first-class builtin alias");
        auto Child = Compile("export def inspect() { return get_type(byte(1)); }");
        Child.LoadInto(Machine, "child");
        Child.InitializeModule(Machine, "child");
        auto Fn = Machine.GetModuleGlobal("child", "inspect");
        auto* ScriptFn = Fn.AsObject();
        auto* Builtin = Machine.GetGlobal("alias").AsObject();
        auto FunctionBit = Object::Flag::ScriptFunction;
        Check(ScriptFn->HasFlag(FunctionBit), "script function flag");
        Check(!Builtin->HasFlag(FunctionBit) && !Result.AsObject()->HasFlag(FunctionBit),
              "native callable and script object have no script function flag");
        *Builtin = *ScriptFn;
        *ScriptFn = *Builtin;
        Check(ScriptFn->HasFlag(FunctionBit) && !Builtin->HasFlag(FunctionBit),
              "base assignment preserves the concrete object's flags");
        Check(Machine.Call(Fn, {}).AsString() == "byte", "module builtin isolated from root shadow");
        auto Loaded = DeserializeProgram(SerializeProgram(Program));
        Vm BytecodeMachine(Loaded.Program);
        Loaded.Initialize(BytecodeMachine);
        Check(!BytecodeMachine.Run(Loaded.Functions.at("main")).IsError(), "bytecode builtin");
        std::cout << "get_type passed\n";
        return 0;
    } catch (const std::exception& Error) {
        std::cerr << Error.what() << '\n'; return 1;
    }
}
