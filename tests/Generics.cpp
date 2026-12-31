#include <Feather/Compiler.h>
#include <Feather/Config.h>
#if FEATHER_ENABLE_AOT
#include <Feather/Aot.h>
#endif
#include <Feather/Import.h>
#include "GenericFixture.hpp"
#include <algorithm>
#include <fstream>
#include <iostream>

using namespace Feather;

namespace
{
void Reject(const char* Source, std::string_view Diagnostic, const DeclarationResolver& Resolve = {})
{
    try
    {
        Compile(Source, Resolve);
    }
    catch (const std::exception& E)
    {
        if (std::string_view(E.what()).find(Diagnostic) != std::string_view::npos)
            return;
        throw;
    }
    throw std::runtime_error(std::string("missing diagnostic for ") + Source);
}

} // namespace

int RunGenericsTests(int Count, char** Args)
{
    try
    {
        Reject("class B<T>{var v:T;} var b=B<number>(); b.v=true;", "expected number");
        Reject("class B<T>{} var b=B<string,number>();", "type argument count");
        Reject("class B<T>{} var b:B<string>=B<number>();", "expected B<string>");
        Reject("interface I<T>{def F(x:T):T;} class C:I<number>{def F(x:string):string{return x;}}",
               "missing interface method");
        Reject("class B<T>{def F(x:T):T{return x;}} class C:B<string>{override def F(x:number):number{return x;}}",
               "override signature");
        Reject("var a:Array<number>=array(); a.Add(true);", "expected number");
        Reject("var a:Array<number>=[]; a.SetLength(3,true);", "expected number");
        Reject("var a:Array<number>=[]; a.Reserve(false);", "expected number");
        Reject("var a:Array<number>=[]; a.SetLength();", "wrong argument count");
        Reject("var a:Array<string>=array(); a[0]=42;", "expected string");
        Reject("var a:Array<string>=array(); var x:number=a[0];", "expected number");
        Reject("var a:Array<string,number>=array();", "type argument count");
        Reject("class V<T>{def Each(f:(T)->void):void{}} "
               "var x=V<number>(); x.Each(@[](s:string):void{});",
               "expected (number)->void");
        Reject("class Bad {var values:Array<number>=[1];}", "field initializer requires a literal");
        auto Library = Compile(R"(
            export interface Reader<T> { def Read(): T; }
            export class Holder<U> : Reader<U> {
                var Item: U;
                def Read(): U { return this.Item; }
                static def Create():Holder<U> { return Holder<U>(); }
            }
            export class Numbers : Holder<number> {}
            export class Visitor<T> {
                var items: Array<T> = [];
                def Each(fn:(T)->void):void {
                    for (var i=0; i<this.items.Length; i+=1) { fn(this.items[i]); }
                }
            }
            export def Make(): Holder<string> { return Holder<string>(); }
        )");
        Library = DeserializeProgram(SerializeProgram(Library));
        DeclarationResolver Script = [&](std::string_view)
        {
            return Library;
        };
        auto Importer = Compile(R"(
            import lib from "./lib";
            def makeReader() { return lib.Numbers(); }
            def asReader(x:dynamic) { return x as lib.Reader<number>; }
            def verify() {
                var visitor = lib.Visitor<number>();
                visitor.items.Add(42);
                var seen:Array<number> = [];
                visitor.Each(@[seen](n:number):void { seen.Add(n); });
                if (seen.Length != 1 || seen[0] != 42 || lib.Visitor<number>().items.Length != 0) { return false; }
                var b = lib.Holder<string>.Create();
                var d = lib.Numbers();
                return b.Item == "" && b is lib.Reader<string> && !(b is lib.Holder<number>) &&
                    d.Item == 0 && d is lib.Holder<number> && d is lib.Reader<number>;
            }
        )",
                                Script);
        Vm Imported(Importer.Program);
        Library.LoadInto(Imported, "lib");
        std::string LinkedId = "lib";
        RegisterModuleImport(Imported, [&](auto, auto) { return Imported.GetModuleNamespace(LinkedId); });
        if (Library.InitializeModule(Imported, "lib").IsError() || Importer.Initialize(Imported).IsError() ||
            !Imported.Run(Importer.Functions.at("verify")).Equals(Value::Bool(true)))
            throw std::runtime_error("imported generic factory or supertype projection failed");
        auto OldReader = Imported.AddToRoot(Imported.Run(Importer.Functions.at("makeReader")));
        auto AsReader = Importer.Functions.at("asReader");
        if (!Imported.Run(AsReader, {OldReader.Get()}).Equals(OldReader.Get()))
            throw std::runtime_error("initial imported interface guard failed");
        LinkedId = "second";
        Library.LoadInto(Imported, LinkedId);
        if (Library.InitializeModule(Imported, LinkedId).IsError() || Importer.Initialize(Imported).IsError())
            throw std::runtime_error("second import binding failed");
        auto NewReader = Imported.AddToRoot(Imported.Run(Importer.Functions.at("makeReader")));
        if (!Imported.Run(AsReader, {OldReader.Get()}).IsError() ||
            !Imported.Run(AsReader, {NewReader.Get()}).Equals(NewReader.Get()))
            throw std::runtime_error("imported guard retained the previous declaration identity");
        Compile(R"(import lib from "./lib"; var x:lib.Reader<number>=lib.Numbers();
                    var b=lib.Holder<string>(); b.Item="ok"; var s:string=lib.Make().Item;)",
                Script);
        Reject(R"(import lib from "./lib"; var b=lib.Make(); b.Item=1;)", "expected string", Script);
        NativeRegistry Registry({{0x39}}, "exportonly");
        RegisterGenericFixture(Registry);
        if (Count < 2)
            throw std::runtime_error("missing exported declaration");
        std::ifstream Input(Args[1]);
        std::string Text{std::istreambuf_iterator<char>(Input), {}};
        if (Text.find("class Map<K, V>") == Text.npos)
            throw std::runtime_error("missing generic export");
        auto Schema = CompileNativeDeclarations(Text);
        DeclarationResolver Resolve = [&](std::string_view)
        {
            return Schema;
        };
        Reject(R"(import m from "exportonly"; var b=m.Map<string,number>.Create(); b[5]=1;)", "expected string",
               Resolve);
        Reject(R"(import m from "exportonly"; var b=m.Map<string,number>.Create(); b["k"]=false;)", "expected number",
               Resolve);
        Reject(R"(import m from "exportonly"; var keys=m.Map<string,number>.Create().Keys(); keys.Add(1);)",
               "expected string", Resolve);
        Reject(R"(import m from "exportonly"; var value:string=m.Map<string,number>.Create().Value;)",
               "expected string", Resolve);
        Reject(R"(import m from "exportonly"; var h=m.IO.Handle("wrong");)", "expected number", Resolve);
        Reject(R"(import m from "exportonly"; var x=m.IO.Resource();)", "no constructor", Resolve);
        auto P = Compile(R"(
            import type;
            import vm;
            import m from "exportonly";
            class Enemy { var HP: number = 17; }
            class RowsOf<T> {
                var items:Array<T> = [];
                var first:T;
                var second:T;
                def Add(x:T):void { this.items.Add(x); this.first=x; this.second=x; }
                def Each(f:(T)->void):void {
                    for (var i=0; i<this.items.Length; i+=1) { f(this.items[i]); }
                }
            }
            class Rec<T> {
                def Deeper(n:number):number {
                    if (n==0) { return 0; }
                    return 1+Rec<Array<T>>().Deeper(n-1);
                }
            }
            def badVisitor(x:string):void {}
            def bags():bool {
                var a=RowsOf<byte>(); var b=RowsOf<byte>();
                a.Add(byte(7));
                var seen:Array<byte> = [];
                a.Each(@[seen](x:byte):void { seen.Add(x); });
                var nested=RowsOf<RowsOf<byte>>();
                nested.Add(a);
                return seen.Length==1 && seen[0]==byte(7) && b.items.Length==0 && a.second==byte(7) &&
                    nested.items[0]==a && a is RowsOf<byte> && !(a is RowsOf<bool>) &&
                    (a as RowsOf<byte>)==a && type.Of(a)==type.Of(b) && type.Of(a)==type.Of(nested) && type.Of(a)==type.From(RowsOf);
            }
            def byteRows() { return RowsOf<byte>(); }
            def depth():number { return Rec<number>().Deeper(10); }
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
                if (!(slot is m.Map<string,number>) || slot is m.Map<string,Enemy> ||
                    !(lookup is m.Map<string,Enemy>)) { throw Error("native generic descriptor"); }
                if (!(slot.Keys() is Array<string>)) { throw Error("empty native array contract"); }
                var flags = m.Map<bool,number>.Create().Keys();
                flags.Add(true);
                if (!(flags is Array<bool>) || !flags[0]) { throw Error("native bool array contract"); }
                slot["key"] = enemy.HP;
                slot["key"] += 1;
                return slot["key"] - 1;
            }
            interface Reader<T> { def Get():T; }
            class Box<T> : Reader<T> {
                var Item:T;
                def Get():T { return this.Item; }
                static def Create():Box<T> {
                    if (vm.GetArgumentCount() != 0) { throw Error("hidden type counted as an argument"); }
                    return Box<T>();
                }
            }
            class IntBox : Box<number> {}
            def boxes() {
                var a = Box<number>.Create(); var b = Box<string>();
                var d = IntBox(); var outer = Box<Box<number>>();
                if (a.Item != 0 || d.Item != 0 || b.Item != "" || Box<bool>().Item != false ||
                    outer.Item != null || !(d is Reader<number>) || d is Reader<string> ||
                    !(d is Box<number>) || a is Box<string> || !(b is Box<string>)) { throw Error("generic identity or default"); }
                outer.Item = a;
                if (!(outer is Box<Box<number>>) || outer is Box<Box<string>>) { throw Error("nested identity"); }
                try { vm.RawSet(a, "Item", "wrong"); } catch (e) { return a; }
                throw Error("accepted raw write");
            }
            def write(b: Box, x: dynamic) { b.Item = x; }
            def fresh() { return Box<number>(); }
            def invalidDefault() {
                try { var bad = Box<Error>(); } catch (e) { return true; }
                return false;
            }
            def stringBox() { return Box<string>(); }
            def indexed(b: Box, key: string, x: dynamic) { vm.RawSet(b, key, x); }
            def reflected(b: Box): dynamic { return type.From(Box).GetField("Item").Set(b, "wrong"); }
            def consume(make:()->Box<number>) { return make(); }
            def boundFactory() { return consume(Box<number>.Create); }
            def interfaceCast(x:dynamic) { return x as Reader<number>; }
            def badCast() { var b = Box<string>(); return b as Box<number>; }
            def badEnum(): m.IO.State { return m.IO.BadState(); }
            def badMethod(): number {
                var box = Box<string>();
                box.Item = "wrong";
                return (box as Box<number>).Get();
            }
            def arrays() {
                var a: Array<Box<number>> = [];
                var d: Array<IntBox> = [];
                if (d is Array<Box<number>> || a is Array<IntBox>) { throw Error("array variance"); }
                a.Add(IntBox()); a.Add(null);
                var nest: Array<Array<Box<number>>> = [a];
                var raw: Array = a;
                var failed = 0;
                try { raw[0] = Box<string>(); } catch (e) { failed += 1; }
                try { vm.RawSet(raw, 0, true); } catch (e) { failed += 1; }
                var add = raw.Add;
                try { add(false); } catch (e) { failed += 1; }
                if (failed != 3 || !(a[0] is IntBox) || a[1] != null || a.Length != 2 ||
                    !(nest is Array<Array<Box<number>>>) || nest is Array<Array<Box<string>>>) { throw Error("array writes"); }
                var slice = a.Slice(0, 0);
                a.Clear();
                if (!(slice is Array<Box<number>>) || !(raw is Array<Box<number>>)) { throw Error("empty array type"); }
                return a;
            }
            class GuardField<T> {
                protected var stored:dynamic;
                def Put(x:dynamic):void { this.stored=x; }
                def Get():T { return this.stored as T; }
                def Getter():()->T { return @[this]():T { return this.Get(); }; }
            }
            class Rows : GuardField<Array<Array<Box<number>>>> {}
            def numberGetter(f:dynamic):()->number { return f as ()->number; }
            def guardSequence():bool {
                var row:Array<Box<number>> = [IntBox()];
                var rows:Array<Array<Box<number>>> = [row];
                var other:Array<Box<string>> = [];
                var wrong:Array<Array<Box<string>>> = [other];
                var field = Rows();
                field.Put(rows);
                if (field.Get()[0][0].Get() != 0) { return false; }
                var errors=0;
                field.Put(wrong);
                try { field.Get(); } catch(e) { errors+=1; }
                field.Put(null);
                if (field.Get() != null) { return false; }
                var nums=GuardField<number>();
                var words=GuardField<string>();
                nums.Put(null);
                try { nums.Get(); } catch(e) { errors+=1; }
                nums.Put(42); words.Put("word");
                var good=nums.Getter(); var bad=words.Getter();
                if (numberGetter(good)()!=42) { return false; }
                try { numberGetter(bad); } catch(e) { errors+=1; }
                return errors==3 && numberGetter(good)()==42 && words.Get()=="word";
            }
            def corrupted() {
                var xs:Array<string>=array();
                return xs as Array<number>;
            }
            interface Named { def Label(): string; }
            interface Tagged { def Tag(): number; }
            class EnemyBoss : Enemy, Named {
                var title: string = "boss";
                def Label(): string { return this.title; }
            }
            class NamedTag : Named {
                def Label(): string { return "tag"; }
            }
            class PolyBase<T> : Tagged {
                var storage: dynamic = null;
                def PolyBase() {
                    var arr: Array<T> = [];
                    this.storage = arr;
                }
                def Tag(): number { return 1; }
                def Push(x: T): void {
                    (this.storage as Array<T>).Add(x);
                }
                def StoreAt(idx: number, x: T): void {
                    (this.storage as Array<T>)[idx] = x;
                }
                def StoreRaw(idx: number, x: dynamic): void {
                    var raw: Array = this.storage as Array<T>;
                    raw[idx] = x;
                }
                def Peek(idx: number): T {
                    return (this.storage as Array<T>)[idx];
                }
            }
            class PolySub : PolyBase<Enemy> {
                override def Tag(): number { return 2; }
            }
            def callTagIface(b: Tagged): number { return b.Tag(); }
            def callTagEnemy(b: PolyBase<Enemy>): number { return b.Tag(); }
            def phaseAPolymorphicDispatch(): bool {
                var bn = PolyBase<number>();
                var bs = PolyBase<string>();
                var be = PolyBase<Enemy>();
                var sub = PolySub();
                var named = PolyBase<Named>();

                bn.Push(10);
                bs.Push("hi");
                be.Push(Enemy());
                sub.Push(Enemy());
                named.Push(EnemyBoss());

                // Polymorphic callsite mixing multiple generic instantiations + subclass override.
                var sum = 0;
                for (var i = 0; i < 20; i += 1) {
                    sum += callTagIface(bn) + callTagIface(bs) + callTagIface(be) + callTagIface(sub) + callTagIface(named);
                    sum += callTagEnemy(be) + callTagEnemy(sub);
                }
                if (sum != 20 * (1 + 1 + 1 + 2 + 1 + 1 + 2)) { return false; }

                // Inherited generic method on concrete subclass PolySub (this.InstanceType is PolySub, not Apply).
                sub.Push(EnemyBoss());
                sub.StoreAt(0, EnemyBoss());
                sub.StoreAt(1, null);
                if (!(sub.Peek(0) is EnemyBoss) || sub.Peek(1) != null) { return false; }

                // Exact-class, covariant subclass, null, interface, and invalid stores via CheckStore.
                be.StoreAt(0, Enemy());
                be.StoreAt(0, EnemyBoss());
                be.StoreAt(0, null);
                named.StoreAt(0, NamedTag());
                named.StoreAt(0, EnemyBoss());
                named.StoreAt(0, null);

                var errs = 0;
                try { be.StoreRaw(0, "bad"); } catch (e) { errs += 1; }
                try { sub.StoreRaw(0, Box<number>()); } catch (e) { errs += 1; }
                try { named.StoreRaw(0, Enemy()); } catch (e) { errs += 1; }
                try { bn.StoreRaw(0, "bad"); } catch (e) { errs += 1; }
                return errs == 4 && bn.Peek(0) == 10 && bs.Peek(0) == "hi";
            }

            class NullableBox<T> {
                var items: Array<T>;
                var raw: Array;
                var cb: (T)->number;
                var anyFn: Function;
                def Count(): number {
                    var data = this.items;
                    if (data == null) { return -1; }
                    return data.Length;
                }
                def Push(v: T): void {
                    if (this.items == null) { this.items = []; }
                    this.items.Add(v);
                }
                def CallCb(v: T): number {
                    var f = this.cb;
                    if (f == null) { return -1; }
                    return f(v);
                }
            }
            def acceptNullableArray(a: Array<number> = null): number {
                if (a == null) { return -1; }
                return a.Length;
            }
            def returnNullArray(): Array<number> { return null; }
            def acceptNullableFn(f: (number)->number = null): number {
                if (f == null) { return -1; }
                return f(7);
            }
            def returnNullFn(): (number)->number { return null; }
            def nullableArraysAndFunctions(): bool {
                var box = NullableBox<number>();
                if (box.items != null || box.raw != null || box.cb != null || box.anyFn != null) { return false; }
                if (box.Count() != -1 || box.CallCb(5) != -1) { return false; }
                var localArr: Array<number>;
                var localFn: (number)->number;
                var dynNull: dynamic = null;
                if (localArr != null || localFn != null) { return false; }
                if ((dynNull is Array<number>) || (dynNull is (number)->number)) { return false; }
                if ((dynNull as Array<number>) != null || (dynNull as (number)->number) != null) { return false; }
                if (acceptNullableArray() != -1 || acceptNullableArray(null) != -1 || returnNullArray() != null) { return false; }
                if (acceptNullableFn() != -1 || acceptNullableFn(null) != -1 || returnNullFn() != null) { return false; }

                box.Push(10);
                box.Push(20);
                box.cb = @[](x: number): number { return x * 2; };
                if (box.Count() != 2 || box.items[0] != 10 || box.items[1] != 20) { return false; }
                if (box.CallCb(5) != 10 || acceptNullableArray(box.items) != 2 || acceptNullableFn(box.cb) != 14) { return false; }

                // Re-assign null and verify safe runtime errors (no crash) across all array/fn ops.
                box.items = null;
                box.cb = null;
                var errs = 0;
                try { var n = box.items.Length; } catch (e) { errs += 1; }
                try { var v = box.items[0]; } catch (e) { errs += 1; }
                try { box.items[0] = 1; } catch (e) { errs += 1; }
                try { box.items.Add(1); } catch (e) { errs += 1; }
                try { box.items.Pop(); } catch (e) { errs += 1; }
                try { var f = box.cb; f(1); } catch (e) { errs += 1; }
                return errs == 6;
            }
        )",
                         Resolve);
        unsigned Instances = 0;
        bool ClosedMethod = false;
        for (const auto& K : P.Program->Constants)
        {
            if (!K.Function)
                continue;
            if (K.Function->DebugName.starts_with("Rec.Deeper ["))
                ++Instances;
            if (K.Function->DebugName == "RowsOf.Add [RowsOf<byte>]")
            {
                ClosedMethod = K.Function->DeclaredType && P.Program->IsClosedType(*K.Function->DeclaredType) &&
                               K.Function->ParameterTypes.at(1) == "byte";
            }
        }
        if (!ClosedMethod || Instances == 0 || Instances > 8)
            throw std::runtime_error("missing closed method or unbounded specialization");
        auto Bytes = SerializeProgram(P);
        std::string_view Mode = Count > 2 ? Args[2] : "";
        if (Mode == "--emit" && Count == 4)
        {
            std::ofstream Output(Args[3], std::ios::binary);
            Output.write(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
            Output.close();
            return Output ? 0 : 1;
        }
        auto Image = DeserializeProgram(Bytes);
#if FEATHER_ENABLE_AOT
        auto Native = Mode == "--aot" && Count == 4 ? Aot::NativeImage::Load(Args[3]) : nullptr;
        if (Native)
            Image = Native->Program;
#endif
        Vm Machine(Image.Program);
        Machine.SetJitMode(Mode == "--jit" ? JitMode::Eager : JitMode::Off);
#if FEATHER_ENABLE_AOT
        if (Native)
            Native->Bind(Machine);
#endif
        auto Module = Registry.Install(Machine);
        RegisterModuleImport(
            Machine, [&](std::string_view, std::string_view Name)
            { return Name == "type" ? Machine.GetTypeModule()
                     : Name == "vm" ? Machine.GetVmModule()
                                    : Module; });
        auto Init = Image.Initialize(Machine);
        auto Result = Init.IsError() ? Init : Machine.Run(Image.Functions.at("main"), {});
        if (Result.IsError())
            throw std::runtime_error(static_cast<ErrorObject*>(Result.AsObject())->GetMessage());
        if (!Result.Equals(Value::Number(17)))
            throw std::runtime_error("generic native index round trip failed");
        if (!Machine.Run(Image.Functions.at("bags")).Equals(Value::Bool(true)) ||
            !Machine.Run(Image.Functions.at("depth")).Equals(Value::Number(10)))
            throw std::runtime_error("closed array field, closure or recursive fallback failed");
        auto Bag = Machine.AddToRoot(Machine.Run(Image.Functions.at("byteRows")));
        const auto& Rows = *std::ranges::find(Image.Program->Classes, "RowsOf", &ClassLayout::Name);
        if (!Machine.Run(Rows.Methods.at("Each"), {Bag.Get(), Machine.GetGlobal("badVisitor")}).IsError())
            throw std::runtime_error("shared generic method accepted mismatched callback");
        auto Box = Machine.AddToRoot(Machine.Run(Image.Functions.at("boxes")));
        if (Box.Get().IsError())
            throw std::runtime_error(static_cast<ErrorObject*>(Box.Get().AsObject())->GetMessage());
        auto Key = Value::String("Item"), Bad = Value::String("bad");
        auto Object = Box.Get().AsScriptObject();
        auto StringBox = Machine.AddToRoot(Machine.Run(Image.Functions.at("stringBox")));
        if (Machine.Run(Image.Functions.at("write"), {StringBox.Get(), Bad}).IsError())
            throw std::runtime_error("valid string store failed");
        if (!Object->SetRaw(Key, Bad).IsError() ||
            !Machine.Run(Image.Functions.at("write"), {Box.Get(), Bad}).IsError() ||
            !Machine.Run(Image.Functions.at("indexed"), {Box.Get(), Key, Bad}).IsError() ||
            !Machine.Run(Image.Functions.at("reflected"), {Box.Get()}).IsError() ||
            !Machine.Run(Image.Functions.at("interfaceCast"), {Box.Get()}).Equals(Box.Get()) ||
            !Machine.Run(Image.Functions.at("interfaceCast"), {StringBox.Get()}).IsError() ||
            !Object->GetRaw(Key)->Equals(Value::Number(0)) || !Machine.Run(Image.Functions.at("badCast"), {}).IsError())
            throw std::runtime_error("instantiated field or cast contract failed");
        if (!Machine.Run(Image.Functions.at("invalidDefault")).Equals(Value::Bool(true)))
            throw std::runtime_error("accepted an invalid instantiated field default");
        for (int I = 0; I < 3; ++I)
        {
            auto Guards = Machine.Run(Image.Functions.at("guardSequence"));
            if (Guards.IsError())
                throw std::runtime_error(static_cast<ErrorObject*>(Guards.AsObject())->GetMessage());
            if (!Guards.Equals(Value::Bool(true)))
                throw std::runtime_error("type guard reused an incompatible proof");
        }
        auto Fresh = Machine.AddToRoot(Machine.Run(Image.Functions.at("fresh")));
        auto FactoryResult = Machine.Run(Image.Functions.at("boundFactory"));
        if (FactoryResult.IsError() ||
            FactoryResult.AsScriptObject()->GetTypeDescriptor() != Object->GetTypeDescriptor() ||
            Fresh.Get().AsScriptObject()->GetTypeDescriptor() != Object->GetTypeDescriptor())
            throw std::runtime_error("type descriptor was not interned");
        auto Array = Machine.AddToRoot(Machine.Run(Image.Functions.at("arrays")));
        if (Array.Get().IsError())
            throw std::runtime_error(static_cast<ErrorObject*>(Array.Get().AsObject())->GetMessage());
        auto* Typed = Array.Get().AsScriptObject();
        Typed->AppendArray(Value{});
        if (!Typed->SetRaw(Value::Number(0), Bad).IsError() || Typed->GetArrayElement(0).GetType() != ValueType::Null)
            throw std::runtime_error("host write violated element contract");
        bool Refused = false;
        try
        {
            Typed->AppendArray(Bad);
        }
        catch (const std::invalid_argument&)
        {
            Refused = true;
        }
        if (!Refused || Typed->GetArrayLength() != 1)
            throw std::runtime_error("invalid host append");
        auto Archive = Machine.SerializeArguments(std::array{Box.Get()});
        Vm Worker(Image.Program);
        auto Copy = Worker.DeserializeArguments(Archive).front();
        const auto& Base = Copy.AsScriptObject()->GetTypeDescriptor()->Base();
        if (Base.Owner != Copy.AsScriptObject()->GetClassModule() || Base.Owner == Object->GetClassModule() ||
            Base.ClassIndex != Copy.AsScriptObject()->GetClassIndex() || Base.ClassIndex != Object->GetClassIndex())
            throw std::runtime_error("message lost resolved class identity");
        if (!Copy.AsScriptObject()->SetRaw(Key, Bad).IsError() ||
            !Copy.AsScriptObject()->GetRaw(Key)->Equals(Value::Number(0)))
            throw std::runtime_error("message lost field contract");
        if (!Machine.Run(Image.Functions.at("badEnum"), {}).IsError())
            throw std::runtime_error("invalid native enum result accepted");
        if (!Machine.Run(Image.Functions.at("badMethod"), {}).IsError())
            throw std::runtime_error("unchecked erased method result");
        if (!Machine.Run(Image.Functions.at("corrupted"), {}).IsError())
            throw std::runtime_error("invalid empty array cast");
        auto PhaseA = Machine.Run(Image.Functions.at("phaseAPolymorphicDispatch"), {});
        if (PhaseA.IsError() || !PhaseA.Equals(Value::Bool(true)))
            throw std::runtime_error("phase A polymorphic generic dispatch or CheckStore contract failed");
        for (int I = 0; I < 3; ++I)
        {
            auto Nullable = Machine.Run(Image.Functions.at("nullableArraysAndFunctions"), {});
            if (Nullable.IsError() || !Nullable.Equals(Value::Bool(true)))
                throw std::runtime_error("nullable Array<T> or Function contract failed");
        }
        return 0;
    }
    catch (const std::exception& E)
    {
        std::cerr << E.what() << '\n';
        return 1;
    }
}
