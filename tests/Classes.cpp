#include <Feather/Compiler.h>
#include <Feather/Import.h>
#include <algorithm>
#include <array>
#include <iostream>
#include <stdexcept>

using namespace Feather;

namespace
{
void CheckClassStores()
{
    auto Program = Compile(R"(
        import vm;
        import type;
        class Numeric { var x: number = 0; var y: number = 0; }
        class Flag { var x: bool = false; }
        class Text { var x: string = ""; }
        class Octet { var x: byte = byte(0); }
        class Box { var x: dynamic = null; }
        class Link { var x: Numeric = null; }
        class Empty {}
        var num = Numeric(); var flag = Flag(); var text = Text(); var octet = Octet();
        var box = Box(); var link = Link(); var empty = Empty();
        def Store(obj: dynamic, value: dynamic): dynamic { return vm.RawSet(obj, "x", value); }
        def Chain(obj: dynamic, value: dynamic): dynamic { var a: dynamic = null; a = vm.RawSet(obj, "x", value); return a; }
        def Indexed(obj: dynamic, key: string, value: dynamic) { vm.RawSet(obj, key, value); }
        def Raw(obj: dynamic, key: string, value: dynamic): dynamic { return vm.RawSet(obj, key, value); }
        def Reflected(obj: dynamic, key: string, value: dynamic): dynamic { return type.From(Numeric).GetField(key).Set(obj, value); }
    )");
    Vm Machine(Program.Program);
    RegisterModuleImport(Machine, [&](auto, auto Name)
                         { return Name == "type" ? Machine.GetTypeModule() : Machine.GetVmModule(); });
    if (Program.Initialize(Machine).IsError())
        throw std::runtime_error("class store initialization failed");
    const auto X = Value::String("x");
    const auto Num = Machine.GetGlobal("num");
    const auto OrdinaryError = Value::FromObject(std::make_shared<ErrorObject>("ordinary"));
    for (auto Setter : {"Store", "Chain"})
    {
        auto Write = [&](const Value& Target, const Value& Input)
        {
            return Machine.Run(Program.Functions.at(Setter), {Target, Input});
        };
        auto Check = [&](const Value& Target, const Value& Input)
        {
            auto Result = Write(Target, Input);
            auto Stored = Target.AsScriptObject()->GetRaw(X);
            if (Result.IsError() || Result.GetType() != Input.GetType() || !Result.Equals(Input) || !Stored ||
                Stored->GetType() != Input.GetType() || !Stored->Equals(Input))
                throw std::runtime_error("incorrect class field or assignment result");
        };
        auto Reject = [&](const Value& Target, const Value& Input, const char* Message)
        {
            auto Before = Target.AsScriptObject()->GetRaw(X);
            auto Result = Write(Target, Input);
            auto After = Target.AsScriptObject()->GetRaw(X);
            if (!Result.IsError() || static_cast<ErrorObject*>(Result.AsObject())->GetMessage() != Message ||
                Before.has_value() != After.has_value() || (Before && !Before->Equals(*After)))
                throw std::runtime_error("incorrect class store error or field modified");
        };
        Check(Num, Value::Number(1));
        Check(Num, Value::Number(2));
        Reject(Num, Value::Byte(2), "expected number");
        Reject(Num, Value{}, "expected number");
        auto Octet = Machine.GetGlobal("octet");
        Check(Octet, Value::Byte(1));
        Check(Octet, Value::Byte(2));
        Reject(Octet, Value::Number(3), "expected byte");
        auto Flag = Machine.GetGlobal("flag");
        Check(Flag, Value::Bool(true));
        Check(Flag, Value::Bool(false));
        auto Text = Machine.GetGlobal("text");
        Check(Text, Value::String("first"));
        Check(Text, Value::String("second"));
        auto Box = Machine.GetGlobal("box");
        Check(Box, Value{});
        Check(Box, OrdinaryError);
        Reject(Box, Value::Error("raised"), "raised");
        auto Link = Machine.GetGlobal("link");
        Check(Link, Num);
        Check(Link, Value{});
        Reject(Link, Box, "expected Numeric");
        Reject(Machine.GetGlobal("empty"), Value::Number(1), "undeclared class field");
    }
    auto* Box = Machine.GetGlobal("box").AsScriptObject();
    auto Raised = Value::Error("host failure");
    if (!Box->SetRaw(X, Raised).Equals(Raised) || !Box->GetRaw(X)->Equals(OrdinaryError))
        throw std::runtime_error("host stored a raised error in a dynamic class field");
    auto Missing = Value::String("missing");
    for (auto Path : {"SetRaw", "Indexed", "Raw", "Reflected"})
    {
        auto Write = [&](const Value& Key, const Value& Input)
        {
            if (std::string_view(Path) == "SetRaw")
                return Num.AsScriptObject()->SetRaw(Key, Input);
            return Machine.Run(Program.Functions.at(Path), {Num, Key, Input});
        };
        if (Write(X, Value::Number(17)).IsError())
            throw std::runtime_error(Path);
        for (auto Bad : {Value::Byte(17), Value{}, Value::String("bad")})
        {
            if (!Write(X, Bad).IsError() || Num.AsScriptObject()->GetRaw(X)->AsNumber() != 17)
                throw std::runtime_error(Path);
        }
        if (!Write(Missing, Value::Number(1)).IsError() || Num.AsScriptObject()->GetRaw(Missing))
            throw std::runtime_error(Path);
    }
    auto Indexed = Program.Functions.at("Indexed");
    auto Y = Value::String("y");
    if (Machine.Run(Indexed, {Num, X, Value::Number(3)}).IsError() ||
        Machine.Run(Indexed, {Num, Y, Value::Number(4)}).IsError() ||
        !Machine.Run(Indexed, {Num, Value::String("missing"), Value::Number(5)}).IsError() ||
        !Machine.Run(Indexed, {Num, Value::Number(0), Value::Number(5)}).IsError() ||
        Num.AsScriptObject()->GetRaw(X)->AsNumber() != 3 || Num.AsScriptObject()->GetRaw(Y)->AsNumber() != 4)
        throw std::runtime_error("computed class key reused a different field's slot");
}

void CheckFieldImages()
{
    auto Program = Compile("class Packet { var payload: number = 11; } def make() { return Packet(); }");
    Vm Receiver(Program.Program);
    auto& Field = Program.Program->Classes.front().Fields.front();
    auto Make = Program.Functions.at("make");
    auto Payload = Value::String("payload");
    auto Before = Receiver.AddToRoot(Receiver.Run(Make));

    auto Reject = [](auto Action, std::string_view Diagnostic)
    {
        try
        {
            Action();
        }
        catch (const std::invalid_argument& Error)
        {
            if (std::string_view(Error.what()).find(Diagnostic) != std::string_view::npos)
                return;
            throw;
        }
        throw std::runtime_error("accepted invalid field image");
    };
    for (auto Bad : {Value::Byte(1), Value{}, Value::String("wrong"), Value::Bool(true)})
    {
        Field.Default = Bad;
        Reject([&] { Program.Program->Validate(); }, "Packet.payload");
        Reject([&] { Vm Invalid(Program.Program); }, "Packet.payload");
    }
    Field.Type = "string";
    Field.Contract = Program.Program->AddType(Field.Type);
    Field.Default = Value::String("wrong");
    auto Wire = SerializeProgram(Program);
    constexpr std::string_view OldType = "string", NewType = "number";
    auto At = std::ranges::search(Wire, OldType);
    if (At.empty())
        throw std::runtime_error("missing serialized field declaration");
    std::ranges::copy(NewType, At.begin());
    Reject([&] { DeserializeProgram(Wire); }, "Packet.payload");

    // A sender with the same archive identity supplies well-formed values of the wrong type.
    Field.Type = "dynamic";
    Field.Contract = Program.Program->AddType(Field.Type);
    Vm Sender(Program.Program);
    auto Item = Sender.AddToRoot(Sender.Run(Make));
    auto Archive = [&]
    {
        return Sender.SerializeArguments(std::array{Item.Get()});
    };
    Item.Get().AsScriptObject()->SetRaw(Payload, Value::Number(23));
    if (Receiver.DeserializeArguments(Archive()).front().AsScriptObject()->GetRaw(Payload)->AsNumber() != 23)
        throw std::runtime_error("lost valid message field");
    for (auto Bad : {Value::Byte(23), Value{}, Value::String("bad")})
    {
        Item.Get().AsScriptObject()->SetRaw(Payload, Bad);
        Reject([&] { Receiver.DeserializeArguments(Archive()); }, "expected number");
    }
    Field.Name = "extra";
    Vm Renamed(Program.Program);
    auto Extra = Renamed.AddToRoot(Renamed.Run(Make));
    Reject([&] { Receiver.DeserializeArguments(Renamed.SerializeArguments(std::array{Extra.Get()})); },
           "undeclared class field");
    if (Before.Get().AsScriptObject()->GetRaw(Payload)->AsNumber() != 11 ||
        Receiver.Run(Make).AsScriptObject()->GetRaw(Payload)->AsNumber() != 11)
        throw std::runtime_error("builder changed the published field layout");

    // Declaration validation can run before an imported enum has a runtime identity.
    auto& State = Program.Program->Enums.emplace_back();
    State.Name = "external.State";
    State.Entries = {{"Ready", 7}};
    State.ImportAlias = "external";
    State.ImportName = "State";
    Field.Type = State.Name;
    Field.Contract = Program.Program->AddType(Field.Type);
    Field.Default = Value::Number(9);
    Reject([&] { Program.Program->Validate(); }, "Packet.extra");
    Field.Default = Value::Number(7);
    Vm Unlinked(Program.Program);
    const auto Count = Unlinked.GetScriptObjectCount();
    Reject([&] { Unlinked.Run(Make); }, "Packet.extra");
    if (Unlinked.GetScriptObjectCount() != Count)
        throw std::runtime_error("allocated before binding field defaults");
}

void CheckRestArguments()
{
    auto Program = Compile("def rest(n: number = 7) { return n; }");
    auto Index = Program.Functions.at("rest");
    Program.Program->Constants[Index].EditFunction().RestType = "number";
    Vm Machine(Program.Program);
    if (Machine.Run(Index).AsNumber() != 7 ||
        Machine.Run(Index, {Value::Number(3), Value::Number(4)}).AsNumber() != 3 ||
        !Machine.Run(Index, {Value::Number(3), Value::Byte(4)}).IsError())
        throw std::runtime_error("default or rest argument contract");
}

void CheckMethodCache()
{
    auto Program = Compile(R"(
        import type;
        interface Reader { def Read(): number; }
        class Base implement Reader { def Read(): number { return 11; } }
        class Child extend Base { override def Read(): number { return 22; } }
        var baseItem = Base(); var childItem = Child();
        def throughInterface(p: Reader) { return p.Read(); }
        def asReader(p: dynamic) { return p as Reader; }
        def asBase(p: dynamic) { return p as Base; }
        def typed(p: Base) { return p.Read(); }
        def indexed(a: Array): number {
            var target: dynamic = a[0];
            if (target is Reader) { return (target as Reader).Read(); }
            if (target is object) { return ((target as object).Read as ()->number)(); }
            return type.Of(target).GetMethod("Read").Invoke(target, []) as number;
        }
        def plain() { return 33; }
        def makePlain() { var p = object(); p.Read = plain; return p; }
    )");
    Vm Machine(Program.Program);
    RegisterModuleImport(Machine, [&](auto, auto) { return Machine.GetTypeModule(); });
    if (Program.Initialize(Machine).IsError())
        throw std::runtime_error("method cache initializer");
    auto* Array = Machine.CreateArray();
    auto Root = Machine.AddToRoot(Value::FromScript(Array));
    Array->AppendArray(Value{});
    auto Indexed = [&](const Value& Target)
    {
        Array->SetRaw(Value::Number(0), Target);
        return Machine.Run(Program.Functions.at("indexed"), {Value::FromScript(Array)});
    };
    for (auto Name : {"baseItem", "baseItem", "childItem", "childItem", "baseItem"})
    {
        auto Target = Machine.GetGlobal(Name);
        for (auto Cast : {"asReader", "asBase"})
            if (!Machine.Run(Program.Functions.at(Cast), {Target}).Equals(Target))
                throw std::runtime_error("local interface or base cast failed");
        auto Expected = std::string_view(Name) == "baseItem" ? 11 : 22;
        if (Machine.Run(Program.Functions.at("typed"), {Target}).AsNumber() != Expected ||
            Machine.Run(Program.Functions.at("throughInterface"), {Target}).AsNumber() != Expected ||
            Indexed(Target).AsNumber() != Expected)
            throw std::runtime_error("method cache lost virtual override");
    }
    if (Indexed(Machine.Run(Program.Functions.at("makePlain"))).AsNumber() != 33 ||
        Indexed(Machine.GetGlobal("childItem")).AsNumber() != 22)
        throw std::runtime_error("method cache lost callable field or receiver");
    auto Error = Value::Error("receiver");
    auto Result = Array->SetRaw(Value::Number(0), Error);
    if (!Result.Equals(Error) || !Array->GetArrayElement(0).Equals(Machine.GetGlobal("childItem")))
        throw std::runtime_error("array store swallowed a raised value or changed the receiver");
    auto Other = Compile(R"(
        interface Reader { def Read(): number; }
        class Base implement Reader { def Read(): number { return 44; } }
        var item = Base();
    )");
    Other.LoadInto(Machine, "other");
    if (Other.InitializeModule(Machine, "other").IsError() || Indexed(Machine.GetGlobal("baseItem")).AsNumber() != 11 ||
        Indexed(Machine.GetModuleGlobal("other", "item")).AsNumber() != 44 ||
        Indexed(Machine.GetModuleGlobal("other", "item")).AsNumber() != 44 ||
        Indexed(Machine.GetGlobal("baseItem")).AsNumber() != 11)
        throw std::runtime_error("method cache confused class indices across modules");
    for (auto Cast : {"asReader", "asBase"})
    {
        auto Foreign = Machine.GetModuleGlobal("other", "item");
        if (!Machine.Run(Program.Functions.at(Cast), {Foreign}).IsError() ||
            !Machine.Run(Program.Functions.at(Cast), {Value::FromScript(Array)}).IsError())
            throw std::runtime_error("warmed cast accepted a foreign class or an unshaped array");
    }
}

void CheckClassDefaultsAfterGc()
{
    auto Program = Compile(R"(
        class Small { var text: string = "inline default"; }
        class Large extend Small {
            var a: number; var b: number; var c: number; var d: number;
            var e: number; var f: number; var last: string = "overflow default";
        }
        def small() { return Small(); }
        def large() { return Large(); }
    )");
    Vm Machine(Program.Program);
    Program.Initialize(Machine);
    for (auto Name : {"small", "large"})
    {
        const auto Make = Program.Functions.at(Name);
        const bool Overflow = std::string_view(Name) == "large";
        const auto Key = Value::String(Overflow ? "last" : "text");
        auto First = Machine.Run(Make);
        First.AsScriptObject()->SetRaw(Key, Value::String("changed"));
        Machine.CollectGarbage();
        auto Fresh = Machine.Run(Make);
        if (Fresh.AsScriptObject()->GetRaw(Key)->AsString() != (Overflow ? "overflow default" : "inline default"))
            throw std::runtime_error("class layout lost its default across GC");
    }
}

} // namespace

int RunClassesTests(int, char**)
{
    try
    {
        CheckFieldImages();
        CheckRestArguments();
        CheckClassDefaultsAfterGc();
        CheckClassStores();
        CheckMethodCache();
        auto Source = Compile(R"(
            import vm;
            def Indirect(f:(number)->number, v:number): number { return f(v); }
            def Invoke(f:dynamic, v:dynamic):dynamic { return vm.Invoke(f, [v]); }
            class Map { var next: Map; def Size(): number { return 7; } }
            interface Damageable { def Hit(n: number): number; }
            class Enemy implement Damageable {
                var health: number = 20;
                var attributes: Map = null;
                def Hit(n: number): number { this.health = this.health - n; return this.health; }
                static def Start(): number { return 42; }
            }
            class Boss extend Enemy {
                override def Hit(n:number) { this.health = this.health - n - n; return this.health; }
            }
            def Apply(target: Damageable): number { return target.Hit(3); }
            def Make() { return Boss(); }
            def Ignore(n: number): number { return 42; }
            def Read(target: Enemy): number { return target.health; }
            def MapRoundtrip() {
                var m = Map();
                m.next = m;
                return m;
            }
            def main() {
                var boss = Boss();
                var hit = Enemy.Hit;
                var x: dynamic = boss;
                var t = x as Damageable;
                var other = Boss();
                var m = Map();
                if (m.Size() != 7) { return 0; }
                var start = Enemy.Start;
                if (start() != 42) { return 0; }
                if (Apply(t) != 14) { return 0; }
                if (hit.Invoke(boss, 5) != 4) { return 0; }
                if (other.health != 20) { return 0; }
                return Enemy.Start();
            }
        )");
        for (auto Program : {Source, DeserializeProgram(SerializeProgram(Source))})
        {
            Vm Machine(Program.Program);
            RegisterModuleImport(Machine, [&](auto, auto) { return Machine.GetVmModule(); });
            if (Program.Initialize(Machine).IsError() || Machine.Run(Program.Functions.at("main")).AsNumber() != 42)
                throw std::runtime_error("incorrect virtual dispatch or field state");
            Vm Worker(Program.Program);
            RegisterModuleImport(Worker, [&](auto, auto) { return Worker.GetVmModule(); });
            Program.Initialize(Worker);
            auto Boss = Machine.Run(Program.Functions.at("Make"));
            auto Map = Machine.Run(Program.Functions.at("MapRoundtrip"));
            std::vector<Value> Values{Boss, Boss, Map};
            auto Copy = Worker.DeserializeArguments(Machine.SerializeArguments(Values));
            if (Copy[0].AsObject() != Copy[1].AsObject() ||
                Worker.Run(Program.Functions.at("Apply"), {Copy[0]}).AsNumber() != 14 ||
                Copy[2].AsScriptObject()->GetRaw(Value::String("next"))->AsObject() != Copy[2].AsObject())
                throw std::runtime_error("class or map lost identity during message transfer");
            const auto Ignore = Worker.GetGlobal("Ignore");
            for (auto Bad : {Value::Byte(1), Value{}, Value::String("bad host argument")})
            {
                if (!Worker.Run(Program.Functions.at("Ignore"), {Bad}).IsError() ||
                    !Worker.Call(Ignore, {Bad}).IsError() ||
                    !Worker.Call(Worker.GetGlobal("Indirect"), {Ignore, Bad}).IsError() ||
                    !Worker.Call(Worker.GetGlobal("Invoke"), {Ignore, Bad}).IsError())
                    throw std::runtime_error("unchecked argument to Ignore");
            }
            if (!Copy[0].AsScriptObject()->SetRaw(Value::String("health"), Value::Bool(true)).IsError())
                throw std::runtime_error("missing runtime type check");
        }
        auto Refs = Compile(R"(
            interface Edit { def Change(byref a: number, byref b: number): number; }
            class Base implement Edit {
                def Change(byref a: number, byref b: number): number { return 0; }
            }
            class Derived extend Base {
                override def Change(byref a: number, byref b: number): number {
                    a = a + 4;
                    return b;
                }
            }
            def Grow(depth: number, byref value: number): void {
                if (depth == 0) { value = value + 1; return; }
                Grow(depth - 1, byref value);
            }
            def Forward(target: Edit, byref x: number): number {
                return target.Change(byref x, byref x);
            }
            def main() {
                var n = 1;
                var target = Derived();
                Grow(300, byref n);
                if (n != 2) { return 0; }
                if (Forward(target, byref n) != 6) { return 0; }
                var method = Base.Change;
                if (method.Invoke(target, byref n, byref n) != 10) { return 0; }
                return n;
            }
        )");
        for (auto Program : {Refs, DeserializeProgram(SerializeProgram(Refs))})
        {
            Vm Machine(Program.Program);
            Program.Initialize(Machine);
            if (Machine.Run(Program.Functions.at("main")).AsNumber() != 10)
                throw std::runtime_error("byref alias or virtual forwarding failed");
        }
        auto Callables = Compile(R"(
            typedef Apply = (transform: Transform, number) -> number;
            typedef Transform = (number) -> number;
            typedef Write = (byref output: number) -> void;
            class Slot { var fn: dynamic; }
            def Twice(x: number) { return x + x; }
            def Run(f: Transform, x: number): number { return f(x); }
            def Make(): Transform { return Twice; }
            def Increment(byref n: number): void { n = n + 1; }
            def main() {
                var f: Transform = @(x) { return x + x; };
                var holder = Slot();
                holder.fn = Make();
                var apply: Apply = Run;
                var n = apply(f, 3);
                var write: Write = Increment;
                write(byref n);
                return (holder.fn as Transform)(n);
            }
        )");
        for (auto Program : {Callables, DeserializeProgram(SerializeProgram(Callables))})
        {
            Vm Machine(Program.Program);
            Program.Initialize(Machine);
            if (Machine.Run(Program.Functions.at("main")).AsNumber() != 14)
                throw std::runtime_error("function type or alias mismatch");
        }
        auto Access = Compile(R"(
            class Base {
                private var value:number = 3;
                private def Read():number { return this.value; }
                def Both():number { var f=Base.Read; return this.Read() + f.Invoke(this); }
                protected static def Offset():number { return 2; }
                private class Secret {}
                class Inner {
                    static def Inspect(b:Base):number { var s=Secret(); return b.value; }
                }
            }
            class Derived:Base {
                def Read():number { return 100; }
                static def Sum(b:Base):number { return b.Both() + Base.Offset() + Base.Inner.Inspect(b); }
            }
            def main():number { return Derived.Sum(Derived()); }
        )");
        Vm AccessVm(Access.Program);
        Access.Initialize(AccessVm);
        if (!AccessVm.Run(Access.Functions.at("main")).Equals(Value::Number(11)))
            throw std::runtime_error("private dispatch or lexical access mismatch");
        for (auto Bad : {"class O { class C {} enum C { A } }",
                         "class O { class C {} var C:number; }",
                         "class O { static def C(){} interface C {} }",
                         "class O { def C(){} class C {} }",
                         "class O<T> { class C { var item:T; } }",
                         "class O { class C {} } var x:O.Missing;",
                         "class O { class C {} } var x=C();",
                         "class O { enum E { A } } var v=O.E.Missing;",
                         "class O { enum E { A,B } } def F(x:O.E){ return select(x){case O.E.A: 0;}; }",
                         "def First(x:number):string { return Later(x); } def Later(x:number) { return x + x; }",
                         "def Bad():string { return Later(); } def Later() { return 12; }",
                         "def F(x=12) { return x; } def Bad(){F(true);}",
                         "var unknown = null;",
                         "class X { def X() {} def X(a) {} }",
                         "class X { def X(): void {} }",
                         "class X { static def X() {} }",
                         "class X { override def X() {} }",
                         "interface X { def X(); }",
                         "class X { def X() { return 1; } }",
                         "class X { def X(a:number) {} } var x=X();",
                         "class X<T> { def X(a:T) {} } var x=X<number>(false);",
                         "class A { def A(n:number) {} } class B:A {}",
                         "class A { def A(n:number) {} } class B:A {def B(){}}",
                         "class A {} class B:A {def B(){ var x=1; super(); }}",
                         "class A {} class B:A {def B(){ super(); super(); }}",
                         "class A { def A(){ super(); } }",
                         "def F(){ super(); }",
                         "class A {} class B:A {static def F(){super.F();}}",
                         "class A {} class B:A {def F(){super();}}",
                         "class A {def F(){}} class B:A {def G(){var f=@(){super.F();};}}",
                         "class A {private def A(){}} class B:A {def B(){super();}}",
                         "class A {private def A(){}} var x=A();",
                         "class A {protected def A(){}} var x=A();",
                         "class A {private def F(){}} class B:A {def G(){super.F();}}",
                         "class A {private def F(){}} class B:A {override def F(){}}",
                         "class A {def F(){}} class B:A {protected override def F(){}}",
                         "class A {protected def F(){}} class B:A {private override def F(){}}",
                         "interface I {protected def F();}",
                         "interface I {private def F();}",
                         "interface I {def F();} class A:I {protected def F(){}}",
                         "class A {private var x:number;} var n=A().x;",
                         "class A {protected var x:number;} def F(a:A){a.x=1;}",
                         "class A {protected static def F(){}} var n=A.F();",
                         "class A {private class X{}} var n=A.X();",
                         "class A {protected interface I{}} var n:A.I;",
                         "class A {private enum E{X}} var n=A.E.X;",
                         "class A { private def meta:call():number{return 1;} } var a=A(); var x=a();",
                         "class A { protected def meta:index(k:string):number{return 1;} } var x=A().foo;",
                         "class Unknown { var field; }",
                         "typedef F=(number)->string; var cb:F=@(x){return x;};",
                         "typedef F=number; def main(){return F;}",
#ifdef FEATHER_ENABLE_FFI
                         "declare def C(int32):int32; declare def Bind(C):void from \"x.dll\"; def "
                         "F(n:string):number{return 0;} def main(){Bind(F);}",
                         "declare def C(byref int32):int32; def F(n:number):number{return n;} var f=F as C;",
                         "declare def A(int32):int32; declare def B(float32):float32; def F(n:number):number{return "
                         "n;} var f=(F as A) as B;",
#endif
                         "typedef F=(unknown)->number;",
                         "typedef A=(B)->void; typedef B=A;",
                         "def Twice(x:number):number{return x+x;} def main(){var f=Twice; f(1,2);}",
                         "def Twice(x:number):number{return x+x;} def main(){var f=Twice; f(\"oops\");}",
                         "typedef F=(number)->string; def G(x:number):number{return x;} var f:F=G;",
                         "typedef F=(byref number)->void; def G(x:number):void{} var f:F=G;",
                         "def F(byref n: number) {} def G(){var n=1; F(n);}",
                         "def F(n: number) {} def G(){var n=1; F(byref n);}",
                         "def F(byref n: number) {} var n=1; def G(){F(byref n);}",
                         "def F(byref n: number=1) {}",
                         "class A {} class B extend A {} def F(byref a:A) {} def G(){var b=B(); F(byref b);}",
                         "class A {def F(byref n:number) {}} class B extend A {override def F(n:number) {}}",
                         "class A { def meta:add(x) {} }",
                         "class A { static def meta:call() {} }",
                         "class A { def meta:index() {} }",
                         "class A { def meta:index_set(key, value): number { return 1; } }",
                         "class A { def meta:index(k: string): number { return 0; } } var a=A(); a.any=1;",
                         "class A { def meta:index_set(k: string,v: number) {} } var a=A(); a.any=\"bad\";",
                         "class A { def meta:call(x: number) {} } var a=A(); a(true);",
                         "class A { def meta:index(k: string): number { return 0; } } var a=A(); var s:string=a.any;",
                         "class A { override def Missing() {} }",
                         "class A { def F() {} def F(x: number) {} }",
                         "class A { def F() {} } class B extend A { def F() {} }",
                         "class A { def F(x: number) {} } class B extend A { override def F(x: string) {} }",
                         "interface I { def F(); } class A implement I {}",
                         "class A extend B {} class B extend A {}",
                         "class A { def F() {} } var a = A(); var f = a.F;",
                         "def Bad(x: dynamic) { x.F(); }",
                         "class A { def F() {} } class B {} var f = A.F; f.Invoke(B());",
                         "class Bad { var x: number = \"wrong\"; }",
                         "class Bad { var x: number = byte(1); }",
                         "class Bad { var x: number = null; }",
                         "class Bad { var x: number = {}; }",
                         "class Bad { var x: object = 7; }",
                         "class A {} class Bad { var x: object = A(); }",
                         "class A {} class Bad { var x: A = {}; }",
                         "class A { private def A() {} } class Bad { var x: A = A(); }",
                         "class A { def A(n: number) {} } class Bad { var x: A = A(false); }",
                         "class A { var x = A(); }",
                         "class A { var x = B(); } class B { var y = A(); }",
                         "class A { var x = { child: B() }; } class B : A {}",
                         "class Bad { var x: Array; }",
                         "class Bad { var cb: (number)->number; }",
                         "def Bad(x: Map) {}",
                         "class Map {} var m = Map(); m[0] = 1;",
                         "def Bad(x: Typo) {}",
                         "typedef A=B; typedef B=C; typedef C=A;",
                         "typedef number=string;",
                         "typedef bool=number;",
                         "typedef string=number;",
                         "typedef void=number;",
                         "typedef pointer=number;",
                         "export typedef Score=number;",
                         "enum E { A=2147483648 }",
                         "enum E { A=true }",
                         "enum E { A } var e:E=byte(0);",
                         "type Score = number;",
                         "def Bad(){ return get_type(1); }",
                         "enum Empty {}",
                         "enum E : byte { A }",
                         "enum E { A, A }",
                         "enum E { A = 0.5 }",
                         "enum E { A = -2147483649 }",
                         "enum E { A = 2147483647, B }",
                         "enum E { A } var e: E = 0;",
                         "enum E { A } var n: number = E.A;",
                         "enum E { A } var b: byte = E.A;",
                         "enum E { A } enum F { A } var e: E = F.A;",
                         "enum E { A } var b = E.A == 0;",
                         "enum E { A } var b = E.A + 1;",
                         "enum E { A } class C { var e: E = 9; }",
                         "enum E { A } E.A = 2;",
                         "def F(): dynamic { return 3; } def Bad(): number { return F(); }",
                         "def F(x) { return x; } def Bad(): number { return F(3); }",
                         "def Bad(): number {}",
                         "def Bad(x: bool): number { if (x) { return 3; } }",
                         "def Bad(path) { var plugin = import(path); plugin.Go(); }",
                         "def Get(): dynamic { return 1; } def Bad() { Get()(); }"})
        {
            try
            {
                Compile(Bad);
            }
            catch (const std::exception&)
            {
                continue;
            }
            throw std::runtime_error(std::string("accepted invalid program: ") + Bad);
        }
        return 0;
    }
    catch (const std::exception& Error)
    {
        std::cerr << Error.what() << '\n';
        return 1;
    }
}
