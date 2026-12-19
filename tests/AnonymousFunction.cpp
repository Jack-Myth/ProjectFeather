#include <Feather/Import.h>
#include <Feather/Compiler.h>
#include <iostream>
#include <stdexcept>
using namespace Feather;

namespace
{
void Check(bool good, const char* message)
{
    if (!good)
        throw std::runtime_error(message);
}

template <class F> void Reject(F action)
{
    try
    {
        action();
    }
    catch (const std::exception&)
    {
        return;
    }
    throw std::runtime_error("invalid source accepted");
}

void Exercise(CompiledProgram program)
{
    Vm machine(program.Program);
    Check(!program.Initialize(machine).IsError(), "initialize");
    Check(machine.GetGlobal("total").AsNumber() == 0, "literal executed while created");
    auto result = machine.Run(program.Functions.at("main"));
    Check(!result.IsError() && result.AsNumber() == 42, "execution/context/global scope/repeated evaluation");
    Check(machine.GetGlobal("total").AsNumber() == 2, "global assignments not preserved");
}
} // namespace

int RunAnonymousFunctionTests(int, char**)
{
    try
    {
        auto program = Compile(R"(
            var total = 0;
            var code = @(context: object) { total = total + 1; var local = 20; context.value = (context.value as number) + 1; return local + (context.value as number); };
            def main() {
                var state = object(); state.value = 20;
                code(state);
                return code(state);
            }
        )");
        Exercise(program);
        Exercise(DeserializeProgram(SerializeProgram(program)));
        auto quick = Compile("var code = @{\n>deferred\n};");
        Check(quick.UsesQuickOperators, "anonymous function shortcut missing host requirement");
        Vm quickVm(quick.Program);
        Check(!quick.Initialize(quickVm).IsError(), "shortcut ran during initialization");
        auto scope = Compile("var x = 42; def main(){ var x = 7; return @{ return x; }(); }");
        Vm scopeVm(scope.Program);
        scope.Initialize(scopeVm);
        Check(scopeVm.Run(scope.Functions.at("main")).AsNumber() == 42, "anonymous function captured caller local");
        auto nested = Compile(R"(
            def main() {
                var outer = @() { return @(a: number, b = 1) { return a + b; }; };
                var inner = outer();
                return inner(41, 1);
            }
        )");
        Vm nestedVm(nested.Program);
        nested.Initialize(nestedVm);
        Check(nestedVm.Run(nested.Functions.at("main")).AsNumber() == 42, "nested/returned functions");
        auto root = Compile("def main():void {}");
        auto module = Compile(R"(
            var value = 40;
            export var code = @{ value = value + 1; return value; };
        )");
        Vm moduleVm(root.Program);
        module.LoadInto(moduleVm, "file:test");
        module.InitializeModule(moduleVm, "file:test");
        moduleVm.SetGlobal("value", Value::Number(900));
        Check(moduleVm.Call(moduleVm.GetModuleGlobal("file:test", "code")).AsNumber() == 41, "module globals");
        Check(moduleVm.GetModuleGlobal("file:test", "value").AsNumber() == 41, "module writeback");
        auto gc = Compile(R"(
            def main() {
                var kept = array();
                var value:dynamic = object(); (value as object).answer = 42;
                kept.Add(value);
                value = null;
                var other = array();
                other.Add(42);
                var remove = other.Remove;
                other = array();
                var code = @{ var i = 0; while(i < 200) { var temp = object(); i = i + 1; } };
                code();
                if (remove(42) != true) { throw Error("bound remove failed"); }
                return (kept[0] as object).answer as number;
            }
        )");
        Vm gcVm(gc.Program, 20);
        gc.Initialize(gcVm);
        Check(gcVm.Run(gc.Functions.at("main")).AsNumber() == 42, "caller roots lost during GC");
        auto argsGc = Compile(R"(
            import vm;
            def make() {
                var value = object(); value.answer = 42;
                return value;
            }
            def check(a: dynamic, extra: object): number {
                a = null;
                var i = 0;
                while (i < 200) { var temp = object(); i = i + 1; }
                if (((vm.GetArgument(0) as object).answer as number) != 42) { throw Error("lost argument"); }
                var contextValue = @(value: number): number {
                    var i = 0;
                    while (i < 200) { var temp = object(); i = i + 1; }
                    if (vm.GetArgumentCount() != 1) { throw Error("argument count"); }
                    return vm.GetArgument(0) as number;
                }(42);
                if (contextValue != 42) { throw Error("lost context"); }
                if (((vm.GetArgument(0) as object).answer as number) != 42) { throw Error("lost argument"); }
                return (vm.GetArgument(1) as object).answer as number;
            }
            def descend(depth: number): number {
                if (depth == 0) { return check(make(), make()); }
                return 1 + descend(depth - 1);
            }
            def main() {
                if (descend(48) != 90) { throw Error("recursion"); }
                return descend(0);
            }
        )");
        Vm argsGcVm(argsGc.Program, 20);
        RegisterModuleImport(argsGcVm, [&](std::string_view, std::string_view) { return argsGcVm.GetVmModule(); });
        argsGc.Initialize(argsGcVm);
        Check(argsGcVm.Run(argsGc.Functions.at("main")).AsNumber() == 42,
              "original arguments lost during GC or nested call");
        auto captures = Compile(R"(
            import vm;
            def make() {
                var objects = [{answer: 40}];
                var read = @[objects]{ return objects[0].answer as number; };
                return @[read](n: number = 2) {
                    if (vm.GetArgumentCount() == 0) { return read() + n; }
                    return read() + (vm.GetArgument(0) as number);
                };
            }
            def invoke(fn: dynamic) { return vm.Invoke(fn, [2]) as number; }
            def fromRef(byref src: number): () -> number { return @[src]{ return src; }; }
            def snapshotRef() { var n = 42; var read = fromRef(byref n); n = 0; return read(); }
            def empty() { return @[]{}; }
        )");
        for (auto image : {captures, DeserializeProgram(SerializeProgram(captures))})
        {
            Vm vm(image.Program);
            RegisterModuleImport(vm, [&](std::string_view, std::string_view) { return vm.GetVmModule(); });
            image.Initialize(vm);
            Check(vm.Run(image.Functions.at("snapshotRef")).AsNumber() == 42,
                  "captured a reference instead of its value");
            auto fn = vm.Run(image.Functions.at("make"));
            vm.CollectGarbage();
            Check(vm.Call(fn).AsNumber() == 42, "host-held closure lost captures or default");
            Check(vm.Run(image.Functions.at("invoke"), {fn}).AsNumber() == 42, "Invoke exposed hidden captures");
            auto empty = image.Functions.at("empty");
            Check(vm.Run(empty).AsObject() == vm.Run(empty).AsObject(), "empty capture allocated a closure");
        }
        auto malformed = Compile("def f(x:number){ return @[x]{ return x; }; }");
        auto& maker = malformed.Program->Constants[malformed.Functions.at("f")].EditFunction();
        for (auto& instruction : maker.Code)
        {
            if (instruction.Code != Op::MakeClosure)
                continue;
            auto base = instruction.BC.C;
            instruction.BC.C = static_cast<uint16_t>(maker.MaxRegisters);
            Reject([&] { malformed.Program->Validate(); });
            instruction.BC.C = base;
            auto& body = malformed.Program->Constants[instruction.BC.B].EditFunction();
            body.CaptureCount = UINT32_MAX;
            Reject([&] { malformed.Program->Validate(); });
            break;
        }
        auto budget = Compile("def main(){ return @{ while(true) {} }(); }");
        Vm budgetVm(budget.Program, 100, 1000);
        budget.Initialize(budgetVm);
        Reject([&] { budgetVm.Run(budget.Functions.at("main")); });
        Reject([] { Compile("var code = @(x, x) {};"); });
        Reject([] { Compile("var code = @(x = 1, y) {};"); });
        Reject([] { Compile("var code = @{ var x = ; };"); });
        Reject([] { Compile("while(true) { var code = @{ break; }; }"); });
        Reject([] { Compile("var code = @{ def f() {} };"); });
        std::cout << "Anonymous function tests passed\n";
    }
    catch (const std::exception& failure)
    {
        std::cerr << failure.what() << '\n';
        return 1;
    }
    return 0;
}
