#include <Feather/Compiler.h>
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
        if (Count != 2) throw std::runtime_error("missing exported declaration");
        std::ifstream Input(Args[1]);
        std::string Text{std::istreambuf_iterator<char>(Input), {}};
        if (Text.find("class Map<K, V>") == Text.npos) throw std::runtime_error("missing generic export");
        auto Schema = CompileNativeDeclarations(Text);
        DeclarationResolver Resolve = [&](std::string_view) { return Schema; };
        Reject(R"(import m from "exportonly"; var b=m.Map<string,number>.Create(); b[5]=1;)", "expected string", Resolve);
        Reject(R"(import m from "exportonly"; var b=m.Map<string,number>.Create(); b["k"]=false;)", "expected number", Resolve);
        Reject(R"(import m from "exportonly"; var keys=m.Map<string,number>.Create().Keys(); keys.Add(1);)", "expected string", Resolve);
        Reject(R"(import m from "exportonly"; var value:string=m.Map<string,number>.Create().Value;)", "expected string", Resolve);
        auto P = Compile(R"(
            import m from "exportonly";
            class Enemy { var HP: number = 17; }
            def main(): number {
                var lookup = m.Map<string, Enemy>.Create();
                lookup["boss"] = Enemy();
                var enemy: Enemy = lookup["boss"];
                var slot: m.Map<string, number> = m.Map<string, number>.Create();
                slot["key"] = enemy.HP;
                return slot["key"];
            }
            class Box<T> { var Item: T; def Get(): T { return this.Item; } }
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
        auto Image = DeserializeProgram(SerializeProgram(P));
        Vm Machine(Image.Program);
        auto Module = Registry.Install(Machine);
        RegisterModuleImport(Machine, [&](std::string_view, std::string_view) { return Module; });
        auto Init = Image.Initialize(Machine);
        auto Result = Init.IsError() ? Init : Machine.Run(Image.Functions.at("main"), {});
        if (Result.IsError()) throw std::runtime_error(static_cast<ErrorObject*>(Result.AsObject())->GetMessage());
        if (!Result.Equals(Value::Number(17))) throw std::runtime_error("generic native index round trip failed");
        if (!Machine.Run(Image.Functions.at("badMethod"), {}).IsError())
            throw std::runtime_error("unchecked erased method result");
        if (!Machine.Run(Image.Functions.at("corrupted"), {}).IsError())
            throw std::runtime_error("unchecked erased array read");
        return 0;
    } catch (const std::exception& E) { std::cerr << E.what() << '\n'; return 1; }
}
