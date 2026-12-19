#include <Feather/Compiler.h>
#include <Feather/Import.h>

#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>

using namespace Feather;

namespace
{
void Check(bool Good, const char* Message)
{
    if (!Good)
        throw std::runtime_error(Message);
}

} // namespace

int RunMultimoduleTests(int, char**)
{
    try
    {
        auto Library = DeserializeProgram(SerializeProgram(Compile(R"(
            export class Outer {
                private enum Secret { A }
                class Box<T> {
                    protected var item:T;
                    public def Box(x:T) { this.item=x; }
                    public def Read():T { return this.item; }
                    private static def Hidden() {}
                }
            }
        )")));
        DeclarationResolver Contracts = [&](std::string_view)
        {
            return Library;
        };
        auto Client = Compile(R"(
            import m;
            class Derived : m.Outer.Box<number> {
                def Derived() { super(4); }
                override def Read():number { return super.Read() + this.item; }
            }
            def main():number { return Derived().Read() + m.Outer.Box<number>(7).Read(); }
        )",
                              Contracts);
        Vm Linked(Client.Program);
        Library.LoadInto(Linked, "m");
        RegisterModuleImport(Linked,
                             [&](std::string_view, std::string_view)
                             {
                                 Library.InitializeModule(Linked, "m");
                                 return Linked.GetModuleNamespace("m");
                             });
        Check(!Client.Initialize(Linked).IsError(), "class import failed");
        Check(Linked.Run(Client.Functions.at("main")).Equals(Value::Number(15)),
              "imported constructor or super dispatch failed");

        // Transitive imports: leaf imports shared types under a different alias and overrides base methods.
        auto SharedTypes = DeserializeProgram(SerializeProgram(Compile(R"(
            export enum Mode { Fast, Exact }
            export class Size {
                var W: number = 0;
                def Size(w: number) { this.W = w; }
            }
        )")));
        DeclarationResolver ResolveShared = [&](std::string_view Name) -> std::optional<CompiledProgram>
        {
            if (Name == "shared")
                return SharedTypes;
            return {};
        };
        auto BaseMod = DeserializeProgram(SerializeProgram(Compile(R"(
            import shared;
            export class Widget {
                def Measure(mode: shared.Mode): shared.Size { return shared.Size(1); }
            }
            export class Holder<T> {
                def Echo(v: T): T { return v; }
            }
        )",
                                                                   ResolveShared)));
        DeclarationResolver ResolveTransitive = [&](std::string_view Name) -> std::optional<CompiledProgram>
        {
            if (Name == "shared")
                return SharedTypes;
            if (Name == "base")
                return BaseMod;
            return {};
        };
        auto LeafMod = DeserializeProgram(SerializeProgram(Compile(R"(
            import t from "shared";
            import base;
            class Panel extend base.Widget {
                override def Measure(mode: t.Mode): t.Size {
                    if (mode == t.Mode.Exact) { return t.Size(42); }
                    return super.Measure(mode);
                }
            }
            class SizeHolder extend base.Holder<t.Size> {
                override def Echo(v: t.Size): t.Size { return t.Size(v.W + 1); }
            }
            def main(): number {
                var w: base.Widget = Panel();
                var h: base.Holder<t.Size> = SizeHolder();
                return h.Echo(w.Measure(t.Mode.Exact)).W;
            }
        )",
                                                                   ResolveTransitive)));
        Vm TransitiveVm(LeafMod.Program);
        SharedTypes.LoadInto(TransitiveVm, "shared");
        BaseMod.LoadInto(TransitiveVm, "base");
        RegisterModuleImport(TransitiveVm,
                             [&](std::string_view, std::string_view Name) -> Value
                             {
                                 if (Name == "shared")
                                 {
                                     SharedTypes.InitializeModule(TransitiveVm, "shared");
                                     return TransitiveVm.GetModuleNamespace("shared");
                                 }
                                 if (Name == "base")
                                 {
                                     BaseMod.InitializeModule(TransitiveVm, "base");
                                     return TransitiveVm.GetModuleNamespace("base");
                                 }
                                 return Value::Error("unknown module");
                             });
        Check(!LeafMod.Initialize(TransitiveVm).IsError(), "transitive override init failed");
        Check(TransitiveVm.Run(LeafMod.Functions.at("main")).Equals(Value::Number(43)),
              "transitive override dispatch failed");
        for (const char* Source : {"var x=m.Outer.Box<number>(false);", "var x=m.Outer.Box<number>(1).item;",
                                   "var x=m.Outer.Box.Hidden();", "var x:m.Outer.Secret;"})
        {
            try
            {
                Compile(std::string("import m; ") + Source, Contracts);
            }
            catch (const std::runtime_error&)
            {
                continue;
            }
            throw std::runtime_error(std::string("accepted invalid bytecode import: ") + Source);
        }
        auto Types = Compile("export class Outer { class Inner {} } class Hidden { enum Kind { A } }");
        DeclarationResolver Resolve = [&](std::string_view)
        {
            return Types;
        };
        for (const char* Bad : {"var x:m.Outer.Missing;", "var x=m.Outer.Missing();", "var x:m.Hidden.Kind;",
                                "var x=m.Hidden.Kind.A;", "var x:m.Outer.Inner.Missing;"})
        {
            try
            {
                Compile(std::string("import m; ") + Bad, Resolve);
            }
            catch (const std::runtime_error&)
            {
                continue;
            }
            throw std::runtime_error(std::string("accepted invalid nested import: ") + Bad);
        }
        auto Math = Compile("export var base = 6; var hidden = 99; "
                            "export def sum(x:number) { return base + x; } "
                            "export def make() { var x = object(); x.value = base; return x; } "
                            "export def read(x:object) { return x.value as number; } "
                            "export def bad() { return byte(-1); }");
        auto Other = Compile("export var base = 40; export def sum(x:number) { return base + x; }");
        DeclarationResolver ResolveMath = [&](std::string_view)
        {
            return Math;
        };
        auto Root = Compile("import math; def main() { return math.sum(7); } "
                            "def fault() { return math.bad(); }",
                            ResolveMath);
        auto Consumer = Compile("import math; var base = 100; "
                                "export def share() { return math.read(math.make()) + base; }",
                                ResolveMath);
        Vm Machine(Root.Program);
        Math.LoadInto(Machine, "math");
        Other.LoadInto(Machine, "other");
        Consumer.LoadInto(Machine, "consumer");
        Check(Machine.IsModuleBuiltFrom("math", Math.Program, SerializeProgram(Math)), "module content identity lost");
        Math.LoadInto(Machine, "math"); // Reuse the same module instance.
        try
        {
            Other.LoadInto(Machine, "math");
            throw std::runtime_error("duplicate ID accepted a different program");
        }
        catch (const std::invalid_argument&)
        {
        }

        std::vector<std::string> Callers;
        RegisterModuleImport(Machine,
                             [&](std::string_view Caller, std::string_view Specifier) -> Value
                             {
                                 Callers.emplace_back(Caller);
                                 Check(Specifier == "math", "import specifier changed");
                                 Check(!Math.InitializeModule(Machine, "math").IsError(), "math initializer failed");
                                 return Machine.GetModuleNamespace("math");
                             });
        Check(!Root.Initialize(Machine).IsError(), "root initializer failed");
        Check(!Consumer.InitializeModule(Machine, "consumer").IsError(), "consumer initializer failed");
        Check(Callers == std::vector<std::string>{"", "consumer"}, "incorrect import caller IDs");
        Check(!Other.InitializeModule(Machine, "other").IsError(), "other initializer failed");
        Check(Machine.Run(Root.Functions.at("main")).AsNumber() == 13,
              "cross-module function used the caller's globals or constants");
        Check(Machine.RunModule("consumer", Consumer.Functions.at("share")).AsNumber() == 106,
              "same-VM ScriptObject did not cross module function calls");
        auto CrossError = Machine.Run(Root.Functions.at("fault"));
        auto CrossOrigin = Machine.GetErrorLocation(CrossError);
        Check(CrossError.IsError() && CrossOrigin && CrossOrigin->ModuleId == "math",
              "cross-module Error was attributed to the caller");
        Check(Machine.GetModuleGlobal("math", "base").AsNumber() == 6 &&
                  Machine.GetModuleGlobal("other", "base").AsNumber() == 40 && Machine.GetGlobal("base").IsError(),
              "module globals leaked into another module");
        auto Namespace = Machine.GetModuleNamespace("math");
        auto NativeNamespace = std::dynamic_pointer_cast<NativeObject>(Namespace.AsNativeObject());
        Check(NativeNamespace && NativeNamespace->GetMember(Value::String("hidden")).IsError(),
              "unexported global was visible");
        Machine.SetModuleGlobal("math", "base", Value::Number(8));
        auto MathReloaded = DeserializeProgram(SerializeProgram(Math));
        MathReloaded.LoadInto(Machine, "math");
        Check(MathReloaded.InitializeModule(Machine, "math").GetType() == ValueType::Null &&
                  Machine.GetModuleGlobal("math", "base").AsNumber() == 8,
              "deserialized equivalent module did not reuse the existing instance");
        Check(NativeNamespace->GetMember(Value::String("base")).AsNumber() == 8 &&
                  Machine.Run(Root.Functions.at("main")).AsNumber() == 15,
              "module namespace was not a live view of its globals");
        Check(Math.InitializeModule(Machine, "math").GetType() == ValueType::Null &&
                  Machine.GetModuleGlobal("math", "base").AsNumber() == 8,
              "repeated initialization reran top-level side effects");

        auto A = Compile("import b from \"B\"; export def x() { return 1; }");
        auto B = Compile("import a from \"A\"; export def y() { return 2; }");
        Vm Cyclic(A.Program);
        A.LoadInto(Cyclic, "A");
        B.LoadInto(Cyclic, "B");
        RegisterModuleImport(Cyclic,
                             [&](std::string_view, std::string_view Specifier) -> Value
                             {
                                 const auto& Target = Specifier == "B" ? B : A;
                                 (void)Target.InitializeModule(Cyclic, Specifier);
                                 return Cyclic.GetModuleNamespace(Specifier);
                             });
        try
        {
            (void)A.InitializeModule(Cyclic, "A");
            throw std::runtime_error("initialization cycle was accepted");
        }
        catch (const std::runtime_error& Failure)
        {
            Check(std::string_view(Failure.what()) == "circular module initialization",
                  "initialization cycle had the wrong fault");
        }

        std::cout << "Multimodule tests passed\n";
        return 0;
    }
    catch (const std::exception& Failure)
    {
        std::cerr << "Multimodule tests failed: " << Failure.what() << '\n';
        return 1;
    }
}
