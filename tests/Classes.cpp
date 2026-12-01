#include <Feather/Compiler.hpp>
#include <iostream>
#include <stdexcept>

using namespace Feather;

int main() {
    try {
        auto Source = Compile(R"(
            class Map { var next: Map; def Size(): number { return 7; } }
            interface Damageable { def Hit(n: number): number; }
            class Enemy implement Damageable {
                var health: number = 20;
                var attributes: Map = null;
                def Hit(n: number): number { this.health = this.health - n; return this.health; }
                static def Start(): number { return 42; }
            }
            class Boss extend Enemy {
                override def Hit(n) { this.health = this.health - n - n; return this.health; }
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
        for (auto Program : {Source, DeserializeProgram(SerializeProgram(Source))}) {
            Vm Machine(Program.Program);
            if (Program.Initialize(Machine).IsError() ||
                Machine.Run(Program.Functions.at("main")).AsNumber() != 42)
                throw std::runtime_error("incorrect virtual dispatch or field state");
            Vm Worker(Program.Program);
            Program.Initialize(Worker);
            auto Boss = Machine.Run(Program.Functions.at("Make"));
            auto Map = Machine.Run(Program.Functions.at("MapRoundtrip"));
            std::vector<Value> Values{Boss, Boss, Map};
            auto Copy = Worker.DeserializeArguments(Machine.SerializeArguments(Values));
            if (Copy[0].AsObject() != Copy[1].AsObject() ||
                Worker.Run(Program.Functions.at("Apply"), {Copy[0]}).AsNumber() != 14 ||
                Copy[2].AsScriptObject()->GetRaw(Value::String("next"))->AsObject() != Copy[2].AsObject())
                throw std::runtime_error("class or map lost identity during message transfer");
            auto Ignored = Worker.Run(Program.Functions.at("Ignore"), {Value::String("bad host argument")});
#ifdef FEATHER_TYPE_CONTRACTS
            if (!Ignored.IsError()) throw std::runtime_error("unchecked host argument in contract build");
#else
            if (Ignored.AsNumber() != 42) throw std::runtime_error("unexpected host argument check");
#endif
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
            def Forward(target: Edit, byref x: number): number {
                return target.Change(byref x, byref x);
            }
            def main() {
                var n = 2;
                var target = Derived();
                if (Forward(target, byref n) != 6) { return 0; }
                var method = Base.Change;
                if (method.Invoke(target, byref n, byref n) != 10) { return 0; }
                return n;
            }
        )");
        for (auto Program : {Refs, DeserializeProgram(SerializeProgram(Refs))}) {
            Vm Machine(Program.Program);
            Program.Initialize(Machine);
            if (Machine.Run(Program.Functions.at("main")).AsNumber() != 10)
                throw std::runtime_error("byref alias or virtual forwarding failed");
        }
        auto Callables = Compile(R"(
            type Apply = (transform: Transform, number) -> number;
            type Transform = (number) -> number;
            type Write = (byref output: number) -> void;
            class Slot { var fn: Transform; }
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
                return holder.fn(n);
            }
        )");
        for (auto Program : {Callables, DeserializeProgram(SerializeProgram(Callables))}) {
            Vm Machine(Program.Program);
            Program.Initialize(Machine);
            if (Machine.Run(Program.Functions.at("main")).AsNumber() != 14)
                throw std::runtime_error("function type or alias mismatch");
        }
        for (auto Bad : {
            "def First(x:number):string { return Later(x); } def Later(x:number) { return x + x; }",
            "def Bad():string { return Later(); } def Later() { return 12; }",
            "def F(x=12) { return x; } def Bad(){F(true);}",
            "var unknown = null;",
            "class Unknown { var field; }",
            "type F=(number)->string; var cb:F=@(x){return x;};",
            "type F=number; def main(){return F;}",
#ifdef FEATHER_ENABLE_FFI
            "declare def C(int32):int32; declare def Bind(C):void from \"x.dll\"; def F(n:string):number{return 0;} def main(){Bind(F);}",
            "declare def C(byref int32):int32; def F(n:number):number{return n;} var f=F as C;",
            "declare def A(int32):int32; declare def B(float32):float32; def F(n:number):number{return n;} var f=(F as A) as B;",
#endif
            "type F=(unknown)->number;",
            "type A=(B)->void; type B=A;",
            "def Twice(x:number):number{return x+x;} def main(){var f=Twice; f(1,2);}",
            "def Twice(x:number):number{return x+x;} def main(){var f=Twice; f(\"oops\");}",
            "type F=(number)->string; def G(x:number):number{return x;} var f:F=G;",
            "type F=(byref number)->void; def G(x:number):void{} var f:F=G;",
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
            "def Bad(x: Map) {}",
            "class Map {} var m = Map(); m[0] = 1;",
            "def Bad(x: Typo) {}",
            "def F(): dynamic { return 3; } def Bad(): number { return F(); }",
            "def F(x) { return x; } def Bad(): number { return F(3); }",
            "def Bad(): number {}",
            "def Bad(x: bool): number { if (x) { return 3; } }",
            "def Bad(path) { var plugin = import(path); plugin.Go(); }",
            "def Get(): dynamic { return 1; } def Bad() { Get()(); }"
        }) {
            try { Compile(Bad); } catch (const std::exception&) { continue; }
            throw std::runtime_error(std::string("accepted invalid program: ") + Bad);
        }
        return 0;
    } catch (const std::exception& Error) {
        std::cerr << Error.what() << '\n';
        return 1;
    }
}
