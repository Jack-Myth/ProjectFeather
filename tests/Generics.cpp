#include <Feather/Compiler.h>
#include <Feather/Config.h>
#if FEATHER_ENABLE_AOT
#include <Feather/Aot.h>
#endif
#include <Feather/Import.h>
#include "GenericFixture.hpp"
#include <fstream>
#include <iostream>

using namespace Feather;
static void Reject(const char* Source, std::string_view Diagnostic, const DeclarationResolver& Resolve = {}) {
    try { Compile(Source, Resolve); }
    catch (const std::exception& E) {
        if (std::string_view(E.what()).find(Diagnostic) != std::string_view::npos) return;
        throw;
    }
    throw std::runtime_error(std::string("missing diagnostic for ") + Source);
}

int main(int Count, char** Args) {
    try {
        Reject("class B<T>{var v:T;} var b=B<number>(); b.v=true;", "expected number");
        Reject("class B<T>{} var b=B<string,number>();", "type argument count");
        Reject("class B<T>{} var b=B<number>(); var x=b is B<number>;", "erased generic");
        Reject("class B<T>{} var b:B<string>=B<number>();", "expected B<string>");
        Reject("interface I<T>{def F(x:T):T;} class C:I<number>{def F(x:string):string{return x;}}", "missing interface method");
        Reject("class B<T>{def F(x:T):T{return x;}} class C:B<string>{override def F(x:number):number{return x;}}", "override signature");
        Reject("var a:Array<number>=array(); a.Add(true);", "expected number");
        Reject("var a:Array<string>=array(); a[0]=42;", "expected string");
        Reject("var a:Array<string>=array(); var x:number=a[0];", "expected number");
        Reject("var a:Array<string,number>=array();", "type argument count");
        auto Library = Compile(R"(
            export interface Reader<T> { def Read(): T; }
            export class Holder<U> : Reader<U> {
                var Item: U;
                def Read(): U { return this.Item; }
            }
            export class Numbers : Holder<number> {}
            export def Make(): Holder<string> { return Holder<string>(); }
        )");
        DeclarationResolver Script = [&](std::string_view) { return Library; };
        Compile(R"(import lib from "./lib"; var x:lib.Reader<number>=lib.Numbers();
                    var b=lib.Holder<string>(); b.Item="ok"; var s:string=lib.Make().Item;)", Script);
        Reject(R"(import lib from "./lib"; var b=lib.Make(); b.Item=1;)", "expected string", Script);
        NativeRegistry Registry({{0x39}}, "exportonly");
        RegisterGenericFixture(Registry);
        if (Count < 2) throw std::runtime_error("missing exported declaration");
        std::ifstream Input(Args[1]);
        std::string Text{std::istreambuf_iterator<char>(Input), {}};
        if (Text.find("class Map<K, V>") == Text.npos) throw std::runtime_error("missing generic export");
        auto Schema = CompileNativeDeclarations(Text);
        DeclarationResolver Resolve = [&](std::string_view) { return Schema; };
        Reject(R"(import m from "exportonly"; var b=m.Map<string,number>.Create(); b[5]=1;)", "expected string", Resolve);
        Reject(R"(import m from "exportonly"; var b=m.Map<string,number>.Create(); b["k"]=false;)", "expected number", Resolve);
        Reject(R"(import m from "exportonly"; var keys=m.Map<string,number>.Create().Keys(); keys.Add(1);)", "expected string", Resolve);
        Reject(R"(import m from "exportonly"; var value:string=m.Map<string,number>.Create().Value;)", "expected string", Resolve);
        Reject(R"(import m from "exportonly"; var h=m.IO.Handle("wrong");)", "expected number", Resolve);
        Reject(R"(import m from "exportonly"; var x=m.IO.Resource();)", "no constructor", Resolve);
        auto P = Compile(R"(
            import type;
            import m from "exportonly";
            class Enemy { var HP: number = 17; }
            class Seed<T> {
                protected var value: T;
                protected def Seed(v:T) { this.value = v; }
                protected def Read():T { return this.value; }
            }
            class Middle : Seed<number> {
                def Middle(byref n:number, step:number=2) { super(n); n += step; }
                public override def Read():number { return super.Read() + 1; }
            }
            class Leaf : Middle {
                def Leaf(byref n:number) { super(byref n); }
                override def Read():number { return super.Read() + 10; }
            }
            class Outer {
                class Inner {
                    var x:number;
                    def Inner(n:number) { this.x = n; return; }
                }
            }
            class Factory {
                private def Factory() {}
                public static def Make():Factory { return Factory(); }
            }
            class DefaultBase {
                var x:number;
                def DefaultBase(n:number=6) { this.x = n; }
            }
            class Implicit : DefaultBase {}
            class Explicit : Implicit { def Explicit() { this.x += 1; } }
            def main(): number {
                var n = 7;
                var child = Leaf(byref n);
                if (n != 9 || child.Read() != 18 || Outer.Inner(3).x != 3 ||
                    !(Factory.Make() is Factory) || Explicit().x != 7) { throw Error("constructor chain"); }
                var h: m.IO.Handle = m.IO.Handle(6);
                var opened = m.IO.Handle.Open(4);
                var resource: m.IO.Resource = m.IO.Acquire();
                if (!(resource is m.IO.Resource)) { throw Error("nested native resource"); }
                var state: m.IO.State = m.IO.StateOf(opened);
                if (type.From(m.IO.Handle) != type.Of(h) || type.From(m.IO.State).Name != "IO.State" ||
                    type.Of(h).GetField("State").Type != type.From(m.IO.State) || h.State != state) {
                    throw Error("nested native reflection");
                }
                if (!(h is m.IO.Handle) || (h as m.IO.Handle).Read() != 6 || opened.Read() != 4 ||
                    !(3 is m.IO.State) || (3 as m.IO.State) != state || state != m.IO.State.Open) {
                    throw Error("nested native declaration or binding");
                }
                var lookup = m.Map<string, Enemy>.Create();
                lookup["boss"] = Enemy();
                var enemy: Enemy = lookup["boss"];
                var slot: m.Map<string, number> = m.Map<string, number>.Create();
                slot["key"] = enemy.HP;
                slot["key"] += 1;
                return slot["key"] - 1;
            }
            class Box<T> { var Item: T; def Get(): T { return this.Item; } }
            def badEnum(): m.IO.State { return m.IO.BadState(); }
            def badMethod(): number {
                var box = Box<string>();
                box.Item = "wrong";
                return (box as Box<number>).Get();
            }
            def corrupted(): number {
                var xs:Array<string>=array();
                xs.Add("invalid");
                return (xs as Array<number>)[0];
            }
        )", Resolve);
        auto Bytes = SerializeProgram(P);
        std::string_view Mode = Count > 2 ? Args[2] : "";
        if (Mode == "--emit" && Count == 4) {
            std::ofstream Output(Args[3], std::ios::binary);
            Output.write(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
            Output.close();
            return Output ? 0 : 1;
        }
        auto Image = DeserializeProgram(Bytes);
#if FEATHER_ENABLE_AOT
        auto Native = Mode == "--aot" && Count == 4 ? Aot::NativeImage::Load(Args[3]) : nullptr;
        if (Native) Image = Native->Program;
#endif
        Vm Machine(Image.Program);
        Machine.SetJitMode(Mode == "--jit" ? JitMode::Eager : JitMode::Off);
#if FEATHER_ENABLE_AOT
        if (Native) Native->Bind(Machine);
#endif
        auto Module = Registry.Install(Machine);
        RegisterModuleImport(Machine, [&](std::string_view, std::string_view Name) {
            return Name == "type" ? Machine.GetTypeModule() : Module;
        });
        auto Init = Image.Initialize(Machine);
        auto Result = Init.IsError() ? Init : Machine.Run(Image.Functions.at("main"), {});
        if (Result.IsError()) throw std::runtime_error(static_cast<ErrorObject*>(Result.AsObject())->GetMessage());
        if (!Result.Equals(Value::Number(17))) throw std::runtime_error("generic native index round trip failed");
        if (!Machine.Run(Image.Functions.at("badEnum"), {}).IsError())
            throw std::runtime_error("invalid native enum result accepted");
        if (!Machine.Run(Image.Functions.at("badMethod"), {}).IsError())
            throw std::runtime_error("unchecked erased method result");
        if (!Machine.Run(Image.Functions.at("corrupted"), {}).IsError())
            throw std::runtime_error("unchecked erased array read");
        return 0;
    } catch (const std::exception& E) { std::cerr << E.what() << '\n'; return 1; }
}
