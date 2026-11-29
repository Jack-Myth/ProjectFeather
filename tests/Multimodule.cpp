#include <Feather/Compiler.hpp>
#include <Feather/Import.hpp>

#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>

using namespace Feather;

namespace {
void Check(bool Good, const char* Message) {
    if (!Good) throw std::runtime_error(Message);
}

} // namespace

int main() {
    try {
        auto Root = Compile("import math; def main() { return math.sum(7); } "
                            "def fault() { return math.bad(); }");
        auto Math = Compile(
            "export var base = 6; var hidden = 99; "
            "export def sum(x) { return base + x; } "
            "export def make() { var x = object(); x.value = base; return x; } "
            "export def read(x) { return x.value; } "
            "export def bad() { return 1 + \"x\"; }");
        auto Other = Compile("export var base = 40; export def sum(x) { return base + x; }");
        auto Consumer = Compile(
            "import math; var base = 100; "
            "export def share() { return math.read(math.make()) + base; }");
        Vm Machine(Root.Program);
        Math.LoadInto(Machine, "math");
        Other.LoadInto(Machine, "other");
        Consumer.LoadInto(Machine, "consumer");
        Check(Machine.IsModuleBuiltFrom("math", Math.Program, SerializeProgram(Math)),
              "module content identity lost");
        Math.LoadInto(Machine, "math"); // Reuse the same module instance.
        try { Other.LoadInto(Machine, "math");
              throw std::runtime_error("duplicate ID accepted a different program"); }
        catch (const std::invalid_argument&) {}

        std::vector<std::string> Callers;
        RegisterModuleImport(Machine, [&](std::string_view Caller, std::string_view Specifier) -> Value {
            Callers.emplace_back(Caller);
            Check(Specifier == "math", "import specifier changed");
            Check(!Math.InitializeModule(Machine, "math").IsError(), "math initializer failed");
            return Machine.GetModuleNamespace("math");
        });
        Check(!Root.Initialize(Machine).IsError(), "root initializer failed");
        Check(!Consumer.InitializeModule(Machine, "consumer").IsError(),
              "consumer initializer failed");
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
              Machine.GetModuleGlobal("other", "base").AsNumber() == 40 &&
              Machine.GetGlobal("base").IsError(), "module globals leaked into another module");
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
        A.LoadInto(Cyclic, "A"); B.LoadInto(Cyclic, "B");
        RegisterModuleImport(Cyclic, [&](std::string_view, std::string_view Specifier) -> Value {
            const auto& Target = Specifier == "B" ? B : A;
            (void)Target.InitializeModule(Cyclic, Specifier);
            return Cyclic.GetModuleNamespace(Specifier);
        });
        try { (void)A.InitializeModule(Cyclic, "A");
              throw std::runtime_error("initialization cycle was accepted"); }
        catch (const std::runtime_error& Failure) {
            Check(std::string_view(Failure.what()) == "circular module initialization",
                  "initialization cycle had the wrong fault");
        }

        std::cout << "Multimodule tests passed\n";
        return 0;
    } catch (const std::exception& Failure) {
        std::cerr << "Multimodule tests failed: " << Failure.what() << '\n';
        return 1;
    }
}
