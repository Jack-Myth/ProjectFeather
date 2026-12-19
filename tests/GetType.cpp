#include <Feather/Compiler.h>
#include <Feather/Import.h>
#include <iostream>
#include <stdexcept>
using namespace Feather;

namespace
{
void Check(bool Good, const char* Message)
{
    if (!Good)
        throw std::runtime_error(Message);
}

void CheckReflectedModules()
{
    auto Model = Compile(R"(
        export enum State { Idle = -7, Running, Done = 10, Alias = 10, }
        typedef Local = State;
        export enum Limits { Zero, One, Min = -2147483648, Next, Max = 2147483647, }
        export interface Marker {}
        export interface Work { def Next(n: number): number; }
        export class Base { var state: State; }
        export class Worker extend Base implement Work, Marker {
            var initial: State = State.Running;
            def Next(n: number): number { return n + 1; }
            static def Answer(): number { return 42; }
        }
        export def Echo(s: Local): Local { return s; }
        export def Idle(): State { return State.Idle; }
    )");
    const auto& Folded = Model.Program->Constants[Model.Functions.at("Idle")].Function->Code;
    Check(Folded.size() == 2 && Folded[0].Code == Op::LoadConst && Folded[1].Code == Op::Return,
          "enum member did not compile to a constant");
    auto Resolve = [&](std::string_view Spec) -> std::optional<CompiledProgram>
    {
        if (Spec == "model")
            return Model;
        return {};
    };
    try
    {
        Compile("import model; def Echo(v:model.Local):model.Local {return v;}", Resolve);
        throw std::logic_error("imported a module-local alias");
    }
    catch (const std::runtime_error&)
    {
    }
    auto Mirror = Compile(R"(
        import type;
        import model;
        export def WorkerType() { return type.From(model.Worker); }
        export def StateType() { return type.From(model.State); }
        export def WorkType() { return type.From(model.Work); }
        export def NumberType() { return type.Number; }
    )",
                          Resolve);
    auto Root = Compile(R"(
        import type;
        import a from "model";
        import b from "model";
        import mirror;
        typedef Local = a.Worker;
        typedef Callback = (a.State)->a.State;
        typedef Update = UpdateAlias;
        typedef UpdateAlias = (Local, byref a.State)->a.State;
        def Change(worker: Local, byref state: a.State): a.State {
            state = worker.initial;
            return state;
        }
        class Parent { def Amount(n: number = 3): number { return n; } }
        class Child extend Parent { override def Amount(n: number = 3): number { return n + 10; } }
        def CheckBuiltin(value:dynamic, descriptor:dynamic) {
            if (type.Of(value) != type.From(descriptor)) { throw Error("type.Of builtin identity"); }
            if (type.From(descriptor) != type.From(descriptor)) { throw Error("type.From builtin identity"); }
        }
        def main() {
            var s: b.State = a.State.Running;
            if (s != b.State.Running) { return 1; }
            if ((s as number) != -6) { return 2; }
            if ((10 as a.State) != a.State.Done) { return 3; }
            try { 99 as a.State; return 4; } catch (err) {}
            if (null is a.State) { return 5; }
            if (null is a.Worker) { return 6; }
            if (null is a.Work) { return 7; }
            if (null is ByteBuffer) { return 8; }
            if ((null is null) == false) { return 9; }
            if ((a.Echo is Callback) == false) { return 10; }
            var e = type.From(a.State);
            if (e != type.From(b.State)) { return 11; }
            if ((e.GetEnumValue("Running") as number) != -6) { return 12; }
            if ((e.GetEnumName(10) as string) != "Done") { return 13; }
            var entries = e.GetEnumEntries();
            var first = entries[0];
            entries.RemoveAt(0);
            if (first != e.GetEnumEntries()[0]) { return 14; }
            if (first.Value != -7) { return 15; }
            var t = type.From(a.Worker);
            var obj = t.CreateInstance() as a.Worker;
            if (type.Of(obj) != type.From(b.Worker)) { return 16; }
            if (t.Base != type.From(a.Base)) { return 17; }
            var interfaces = t.GetInterfaces();
            if (interfaces.Length != 2) { return 18; }
            if (interfaces.Remove(type.From(a.Work)) == false) { return 18; }
            if (interfaces.Remove(type.From(a.Marker)) == false) { return 18; }
            if (t.GetInterfaces().Length != 2) { return 18; }
            if (type.Is(obj, a.Work) == false) { return 19; }
            if (type.Is(null, a.Base)) { return 20; }
            var f = t.GetField("state");
            if (f.Type != e) { return 21; }
            if ((f.Get(obj) as number) != -7) { return 22; }
            try { f.Set(obj, 9); return 23; } catch (err) {}
            f.Set(obj, 10);
            if ((f.Get(obj) as number) != 10) { return 24; }
            if ((t.GetField("initial").Get(obj) as number) != -6) { return 25; }
            var m = t.GetMethod("Next");
            if (m != t.GetMethods()[0]) { return 26; }
            var args = array(); args.Add(8);
            if ((m.Invoke(obj, args) as number) != 9) { return 27; }
            if (m.ParameterTypeNames[0] != "number") { return 28; }
            if ((t.GetStaticMethods()[0].Invoke(null, array()) as number) != 42) { return 29; }
            if (type.From(t) != t) { return 30; }
            if (type.Of(s) != type.Number) { return 31; }
            if (t.IsAssignableTo(a.Work) == false) { return 32; }
            if ((true is bool) == false) { return 33; }
            if ((byte(0) is byte) == false) { return 34; }
            if (byte(0) is number) { return 35; }
            if ((3 is number) == false) { return 36; }
            if (("x" is string) == false) { return 37; }
            if ((array() is Array) == false) { return 38; }
            if ((ByteBuffer(1) is ByteBuffer) == false) { return 39; }
            if ((a.Echo is Function) == false) { return 40; }
            if (a.Echo is (number)->number) { return 41; }
            if ((Error("x") is Error) == false) { return 42; }
            if ((10 is a.State) == false) { return 43; }
            if (9 is a.State) { return 44; }
            if (byte(10) is a.State) { return 45; }
            if (type.Is(null, type.Null) == false) { return 46; }
            if (!(e.GetEnumName(99) is null)) { return 47; }
            var entryName: string = first.Name;
            if (entryName != "Idle") { return 48; }
            try { type.From(1); return 49; } catch (err) {}
            try { e.CreateInstance(); return 50; } catch (err) {}
            try { f.Get(array()); return 51; } catch (err) {}
            var indirect: number = mirror.NumberType().Parse("17");
            if (indirect != 17) { return 120; }
            if (mirror.WorkerType() != t) { return 52; }
            if (mirror.StateType() != e) { return 53; }
            if (mirror.WorkType() != type.From(b.Work)) { return 54; }
            var limits = type.From(a.Limits);
            if ((limits.GetEnumValue("Zero") as number) != 0) { return 55; }
            if ((limits.GetEnumValue("One") as number) != 1) { return 56; }
            if ((limits.GetEnumValue("Min") as number) != -2147483648) { return 57; }
            if ((limits.GetEnumValue("Next") as number) != -2147483647) { return 58; }
            if ((limits.GetEnumName(2147483647) as string) != "Max") { return 59; }
            if (!(limits.GetEnumValue("missing") is null)) { return 60; }
            if ((a.State.Alias == a.State.Done) == false) { return 61; }
            if (a.State.Alias != a.State.Done) { return 62; }
            var update: Update = Change;
            var state = a.State.Idle;
            if (update(obj as Local, byref state) != a.State.Running) { return 63; }
            if (state != a.State.Running) { return 64; }
            if (obj is Local == false) { return 65; }
            if (obj is a.Base != true) { return 66; }
            if (obj is a.Marker == false) { return 67; }
            if (obj is a.Work == false) { return 68; }
            try { 1 <= 2 is number; return 69; } catch (err) {}
            try { 1 >= 2 is number; return 97; } catch (err) {}
            if (type.From(a.Base).IsAssignableTo(a.Worker)) { return 70; }
            var fields = t.GetFields();
            if (fields.Remove(f) == false) { return 71; }
            if (t.GetFields().Length != 2) { return 72; }
            if (t.GetField("missing") != null) { return 73; }
            if (t.GetMethod("missing") != null) { return 74; }
            try { f.Set(obj, "10"); return 75; } catch (err) {}
            if ((f.Get(obj) as number) != 10) { return 76; }
            var methods = t.GetMethods();
            if (methods.Remove(m) == false) { return 94; }
            if (t.GetMethods()[0] != m) { return 95; }
            var statics = t.GetStaticMethods();
            var answer = statics[0];
            statics.RemoveAt(0);
            if (t.GetStaticMethods()[0] != answer) { return 96; }
            var amount = type.From(Parent).GetMethod("Amount");
            var child = Child();
            if ((amount.Invoke(child, array()) as number) != 13) { return 77; }
            if ((amount.Invoke(child, args) as number) != 18) { return 78; }
            args.Add(0);
            try { amount.Invoke(child, args); return 79; } catch (err) {}
            args.RemoveAt(1);
            args[0] = "3";
            try { amount.Invoke(child, args); return 80; } catch (err) {}
            try { m.Invoke(obj, array()); return 81; } catch (err) {}
            try { amount.Invoke(obj, array()); return 82; } catch (err) {}
            var parameterCount: number = m.ParameterCount;
            if (parameterCount != 1) { return 119; }
            if (type.Number.Parse("+1.25e2") != 125) { return 101; }
            if (type.Number.ParseInt("-0b101", 0) != -5) { return 102; }
            if (type.Number.ParseInt("010") != 10) { return 103; }
            if (type.Number.ParseInt("z", 36) != 35) { return 104; }
            if (type.Bool.Parse("true") != true) { return 105; }
            if (type.Bool.Parse("false") != false) { return 105; }
            if (type.Of(type.Byte.Parse("ff", 16)) != type.Byte) { return 106; }
            if (type.Byte.Parse("255") != byte(255)) { return 106; }
            try { type.Number.Parse(""); return 107; } catch (err) {}
            try { type.Number.Parse(" 1"); return 108; } catch (err) {}
            try { type.Number.Parse("1x"); return 109; } catch (err) {}
            try { type.Number.Parse("inf"); return 110; } catch (err) {}
            try { type.Number.Parse("1e999"); return 111; } catch (err) {}
            try { type.Number.ParseInt("9007199254740993"); return 112; } catch (err) {}
            try { type.Number.ParseInt("1", 1); return 113; } catch (err) {}
            var number: number = type.Number.Parse("1.5");
            var octet: byte = type.Byte.Parse("ff", 16);
            var truth: bool = type.Bool.Parse("true");
            if (number != 1.5 || octet != byte(255) || !truth) { return 121; }
            var ok: bool = type.Number.TryParse("3.5", byref number);
            if (!ok || number != 3.5) { return 122; }
            if (type.Number.TryParse("1e999", byref number) || number != 0) { return 123; }
            if (!type.Number.TryParseInt("-10", byref number) || number != -10) { return 124; }
            if (!type.Number.TryParseInt("ff", byref number, 16) || number != 255) { return 125; }
            if (type.Number.TryParseInt("9007199254740992", byref number) || number != 0) { return 126; }
            if (!type.Byte.TryParse("10", byref octet) || octet != byte(10)) { return 127; }
            if (!type.Byte.TryParse("0xff", byref octet, 0) || octet != byte(255)) { return 128; }
            if (type.Byte.TryParse("256", byref octet) || type.Of(octet) != type.Byte || octet != byte(0)) { return 129; }
            if (!type.Bool.TryParse("false", byref truth) || truth) { return 130; }
            truth = true;
            if (type.Bool.TryParse("True", byref truth) || truth) { return 131; }
            try { type.Byte.TryParse("bad", byref octet, 1); return 132; } catch (err) {}
            try { type.Number.TryParseInt("bad", byref number, 99); return 133; } catch (err) {}
            var words: Array<string> = array();
            words.Add(type.String.FromCodePoint(128512));
            words.Add("x");
            var joined: string = type.String.Join(words, "/");
            if (joined != "😀/x" || type.String.IsEmpty(joined) || !type.String.IsEmpty("")) { return 114; }
            try { type.String.FromCodePoint(55296); return 118; } catch (err) {}
            try { type.String.FromCodePoint(1114112); return 118; } catch (err) {}
            try { type.String.FromCodePoint(1.5); return 118; } catch (err) {}
            try { type.Bool.Parse("True"); return 115; } catch (err) {}
            try { type.Byte.Parse("256"); return 116; } catch (err) {}
            try { type.Byte.Parse("-1"); return 117; } catch (err) {}
            CheckBuiltin(null, type.Null);
            CheckBuiltin(false, type.Bool);
            CheckBuiltin(byte(0), type.Byte);
            CheckBuiltin(1, type.Number);
            CheckBuiltin("x", type.String);
            CheckBuiltin(array(), type.Array);
            CheckBuiltin(object(), type.Object);
            CheckBuiltin(a.Echo, type.Function);
            CheckBuiltin(Error("x"), type.Error);
            CheckBuiltin(ByteBuffer(0), type.ByteBuffer);
            CheckBuiltin(type.Of, type.NativeObject);
            return 0;
        }
    )",
                        [&](std::string_view Spec) -> std::optional<CompiledProgram>
                        {
                            if (Spec == "mirror")
                                return Mirror;
                            return Resolve(Spec);
                        });
    Root = DeserializeProgram(SerializeProgram(Root));
    const auto Image = SerializeProgram(Model);
    Check(Image.at(8) == 35 && Image.at(9) == 0, "enum image version");
    Model = DeserializeProgram(Image);
    Check(SerializeProgram(Model) == Image, "enum image round-trip");
    Vm Machine(Root.Program);
    Model.LoadInto(Machine, "model");
    Mirror.LoadInto(Machine, "mirror");
    RegisterModuleImport(Machine, [&](auto, auto Spec)
                         { return Spec == "type" ? Machine.GetTypeModule() : Machine.GetModuleNamespace(Spec); });
    Check(!Model.InitializeModule(Machine, "model").IsError(), "model initializer failed");
    Check(!Mirror.InitializeModule(Machine, "mirror").IsError(), "mirror initializer failed");
    Check(!Root.Initialize(Machine).IsError(), "reflection import failed");
    auto Result = Machine.Run(Root.Functions.at("main"));
    if (Result.IsError())
        throw std::runtime_error(Result.AsNativeObject()->GetMember(Value::String("message")).AsString());
    if (Result.AsNumber() != 0)
        throw std::runtime_error("reflection check " + std::to_string(Result.AsNumber()));
}

} // namespace

int RunGetTypeTests(int, char**)
{
    try
    {
        CheckReflectedModules();
        for (auto Expr : {"type.From(1).GetEnumEntries()[0].Name = \"changed\"", "type.Of()", "type.Of(1, 2)",
                          "type.Number.Parse(1)", "type.Byte.Parse(\"1\", true)", "type.Bool.Parse(false)",
                          "type.Number.ParseInt(\"1\", 10, 1)", "type.String.Join(1, \"\")",
                          "var n: number = 0; type.Number.TryParse(\"1\", n)",
                          "var s: string = \"\"; type.Number.TryParse(\"1\", byref s)",
                          "var b: byte = byte(0); type.Number.TryParseInt(\"1\", byref b)",
                          "var n: number = 0; type.Byte.TryParse(\"1\", byref n)",
                          "var b: bool = false; type.Bool.TryParse(\"true\", b)", "type.String.IsEmpty(3)",
                          "type.String.FromCodePoint(\"3\")"})
        {
            bool Rejected = false;
            try
            {
                Compile(std::string("import type; def f() { ") + Expr + "; }");
            }
            catch (const std::exception&)
            {
                Rejected = true;
            }
            Check(Rejected, "invalid descriptor call compiled");
        }
        auto Program = Compile(R"(
            import type;
            var alias = type.Of;
            def f(): dynamic { return null; }
            def inspect(v:dynamic) { return alias(v).Name; }
            def main() {
                var r = object();
                r[0] = type.Of(null).Name; r[1] = type.Of(false).Name;
                r[2] = type.Of(byte(255)).Name; r[3] = type.Of(255).Name;
                r[4] = type.Of("hello").Name; r[5] = type.Of(object()).Name;
                r[6] = type.Of(f).Name; try { byte(256); } catch (err) { r[7] = type.Of(err).Name; }
                r[8] = type.Of(type.Of).Name;
                r[9] = type.Of(byte(1) + byte(2)).Name;
                return r;
            }
        )");
        Vm Machine(Program.Program);
        RegisterModuleImport(Machine, [&](auto, auto) { return Machine.GetTypeModule(); });
        Program.Initialize(Machine);
        auto Result = Machine.Run(Program.Functions.at("main"));
        auto Root = Machine.AddToRoot(Result);
        const char* Expected[] = {"null",         "bool",     "byte",  "number",       "string",
                                  "ScriptObject", "Function", "Error", "NativeObject", "number"};
        for (int I = 0; I < 10; ++I)
        {
            auto Item = Result.AsScriptObject()->GetRaw(Value::Number(I));
            Check(Item && Item->AsString() == Expected[I], "type name mismatch");
        }
        auto NumberDescriptor = Machine.GetTypeModule().AsNativeObject()->GetMember(Value::String("Number"));
        auto TryParse = NumberDescriptor.AsNativeObject()->GetMember(Value::String("TryParse"));
        Check(Machine.Call(TryParse, {Value::String("1"), Value::Number(0)}).IsError(),
              "TryParse requires a live result reference");
        auto Alias = Machine.GetGlobal("alias");
        Check(Machine.Call(Alias, {}).IsError() && Machine.Call(Alias, {Value{}, Value{}}).IsError(),
              "host reflection arity check");
        try
        {
            Machine.SetGlobal("type", Value::Number(7));
            throw std::runtime_error("host replaced an import");
        }
        catch (const std::invalid_argument&)
        {
        }
        Check(Machine.Run(Program.Functions.at("inspect"), {Value::Byte(0)}).AsString() == "byte",
              "first-class builtin alias");
        auto Child = Compile("import type; export def inspect() { return type.Of(byte(1)).Name; }");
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
        Check(Machine.Call(Fn, {}).AsString() == "byte", "module builtin binding");
        auto Loaded = DeserializeProgram(SerializeProgram(Program));
        Vm BytecodeMachine(Loaded.Program);
        RegisterModuleImport(BytecodeMachine, [&](auto, auto) { return BytecodeMachine.GetTypeModule(); });
        Loaded.Initialize(BytecodeMachine);
        Check(!BytecodeMachine.Run(Loaded.Functions.at("main")).IsError(), "bytecode builtin");
        std::cout << "type module passed\n";
        return 0;
    }
    catch (const std::exception& Error)
    {
        std::cerr << Error.what() << '\n';
        return 1;
    }
}
