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

class FunctionProxy final : public NativeObject
{
public:
    FunctionProxy(std::shared_ptr<Vm> Child, std::uint32_t Entry) : Child(std::move(Child)), Entry(Entry)
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    bool IsCallable() const override
    {
        return true;
    }

    Value Call(std::span<const Value> Arguments) override
    {
        if (Arguments.size() != 1 || Arguments[0].GetType() != ValueType::Number)
            return Value::Error("proxy expects one number");
        auto Result = Child->Run(Entry, {Arguments.begin(), Arguments.end()});
        if (Result.GetType() == ValueType::Object)
            return Value::Error("proxy cannot transfer child VM objects");
        return Result;
    }

private:
    std::shared_ptr<Vm> Child;
    std::uint32_t Entry;
};

class ModuleProxy final : public NativeObject
{
public:
    explicit ModuleProxy(std::shared_ptr<FunctionProxy> Multiply) : Multiply(std::move(Multiply))
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    Value GetMember(const Value& Key) override
    {
        if (Key.GetType() == ValueType::String && Key.AsString() == "multiply")
            return Value::FromObject(Multiply);
        return Value::Error("unknown export");
    }

private:
    std::shared_ptr<FunctionProxy> Multiply;
};

class ReturnValue final : public NativeObject
{
public:
    ReturnValue(Vm& Owner, Value Result) : Owner(Owner), Result(std::move(Result))
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    bool IsCallable() const override
    {
        return true;
    }

    Value Call(std::span<const Value>) override
    {
        Owner.ValidateOwnedValue(Result);
        return Result;
    }

private:
    Vm& Owner;
    Value Result;
};

} // namespace

int RunImportTests(int, char**)
{
    try
    {
        GlobalDeclarations Globals{{"scale", "(number)->number"}, {"factor", "number"}};
        auto Declared = Compile("def main(): number { return scale(factor); }", {}, Globals);
        for (auto Program : {Declared, DeserializeProgram(SerializeProgram(Declared))})
        {
            Vm Machine(Program.Program);
            Machine.SetGlobal("factor", Value::Number(7));
            Machine.RegisterNativeFunction("scale", std::make_shared<ReturnValue>(Machine, Value::Number(14)));
            Program.Initialize(Machine);
            Check(Machine.Run(Program.Functions.at("main")).AsNumber() == 14, "declared host global failed");
        }
        for (auto Bad : {"def main() { scael(2); }", "def main() { scale(true); }",
                         "def main(): string { return scale(2); }", "var factor = 4;"})
        {
            bool Rejected = false;
            try
            {
                Compile(Bad, {}, Globals);
            }
            catch (const std::runtime_error&)
            {
                Rejected = true;
            }
            Check(Rejected, "host declaration was ignored");
        }
        auto ChildProgram = Compile("var factor = 6; def multiply(x: number) { return factor * x; }");
        auto Child = std::make_shared<Vm>(ChildProgram.Program);
        (void)ChildProgram.Initialize(*Child);
        auto Proxy = std::make_shared<ModuleProxy>(
            std::make_shared<FunctionProxy>(Child, ChildProgram.Functions.at("multiply")));

        auto ParentProgram = Compile(
            "import math; def main() { return math.multiply(7); }",
            [](std::string_view)
            {
                return CompileNativeDeclarations(
                    "// Feather native 00000000000000000000000000000000\nexport def multiply(x:number):number {}");
            });
        Vm Parent(ParentProgram.Program);
        int Calls = 0;
        RegisterModuleImport(Parent,
                             [&](std::string_view, std::string_view Specifier) -> Value
                             {
                                 ++Calls;
                                 if (Specifier == "math")
                                     return Value::FromObject(Proxy);
                                 return Value::Error("unknown module");
                             });
        (void)ParentProgram.Initialize(Parent);
        Check(Calls == 1 && Parent.Run(ParentProgram.Functions.at("main")).AsNumber() == 42,
              "host Feather module proxy failed");

        for (auto Bad : {"var f = import;", "var m = import(7);", "import X from spec;", "import X; import X;",
                         "def #() {}", "Import(\"chosen\");"})
        {
            bool Rejected = false;
            try
            {
                Compile(Bad);
            }
            catch (const std::runtime_error&)
            {
                Rejected = true;
            }
            Check(Rejected, "invalid import compiled");
        }
        auto Custom = Compile("import OtherVm from \"vm\"; import regular; def Import(x: number): number { return x + "
                              "1; } def direct(): number { return Import(41); }");
        Vm CustomVm(Custom.Program);
        Check(CustomVm.GetGlobal("#").AsNativeObject()->IsCallable(), "missing internal import function");
        std::vector<std::string> Paths;
        RegisterModuleImport(CustomVm,
                             [&](std::string_view, std::string_view Path)
                             {
                                 Paths.emplace_back(Path);
                                 return Value::Number(1);
                             });
        Check(!Custom.Initialize(CustomVm).IsError() && Paths == std::vector<std::string>{"vm", "regular"} &&
                  CustomVm.GetGlobal("OtherVm").AsNumber() == 1 && CustomVm.GetGlobal("regular").AsNumber() == 1,
              "host import policy or source order changed");

        auto DirectResult = CustomVm.Run(Custom.Functions.at("direct"));
        Check(DirectResult.AsNumber() == 42 && Paths.size() == 2, "user-defined Import collided with module import");
        auto Exports = Compile("export def twice(x: number): number { return x + x; }");
        int Resolutions = 0;
        auto Resolve = [&](std::string_view Path) -> std::optional<CompiledProgram>
        {
            Check(Path == "host/math", "declaration resolver received the alias");
            ++Resolutions;
            return Exports;
        };
        auto Consumer = Compile("import M from \"host/math\"; def use(): number { return M.twice(3); }", Resolve);
        Check(Resolutions == 1, "compiler did not resolve module declarations");
        bool WrongArgument = false;
        try
        {
            Compile("import M from \"host/math\"; def use() { return M.twice(false); }", Resolve);
        }
        catch (const std::runtime_error&)
        {
            WrongArgument = true;
        }
        Check(WrongArgument, "imported function signature was ignored");
        // A plain object may provide a statically imported def through a typed
        // host binding. Only the host boundary validates its actual result.
        auto Adapter = Compile(R"(
            import M from "host/math";
            def use():number { return M.twice(3) + 1; }
            def overwrite(o:object):dynamic { o["twice"] = scale; return null; }
        )",
                               Resolve, Globals);
        for (auto Mode : {JitMode::Off, JitMode::Eager})
        {
            for (auto Good : {false, true})
            {
                Vm V(Adapter.Program);
                if (Mode == JitMode::Eager && V.GetJitMode() == JitMode::Off)
                    continue;
                V.SetJitMode(Mode);
                V.RegisterNativeFunction("scale",
                                         std::make_shared<ReturnValue>(V, Good ? Value::Number(6) : Value::Bool(true)));
                auto O = V.AddToRoot(Value::FromScript(V.CreateScriptObject()));
                O.Get().AsScriptObject()->SetRaw(Value::String("twice"), V.GetGlobal("scale"));
                RegisterModuleImport(V, [&](auto, auto) { return O.Get(); });
                Check(!Adapter.Initialize(V).IsError(), "typed host module rejected");
                Check(V.Run(Adapter.Functions.at("overwrite"), {O.Get()}).IsError(),
                      "script overwrote a fixed function");
                auto Result = V.Run(Adapter.Functions.at("use"));
                Check(Good ? Result.AsNumber() == 7 : Result.IsError(), "typed host import result");
            }
        }
        auto Bytecode = DeserializeProgram(SerializeProgram(Consumer));
        Vm Unbound(Bytecode.Program);
        Check(Bytecode.Initialize(Unbound).IsError(), "import succeeded without a host implementation");

        auto Missing = Compile("import App from \"missing/module\";");
        Vm MissingVm(Missing.Program);
        RegisterModuleImport(MissingVm,
                             [](std::string_view Caller, std::string_view Path)
                             {
                                 Check(Caller.empty() && Path == "missing/module", "import specifier changed");
                                 return Value::Error("module unavailable");
                             });
        Check(Missing.Initialize(MissingVm).IsError(), "failed import did not stop initialization");
        auto ForeignProgram = Compile("import other; def probe() { return other; }");
        Vm Foreign(ForeignProgram.Program);
        (void)ForeignProgram.Initialize(Foreign);
        auto ForeignScript = Foreign.CreateScriptObject();
        Vm Guarded(ForeignProgram.Program);
        RegisterModuleImport(Guarded,
                             [&](std::string_view, std::string_view) -> Value
                             {
                                 auto Result = Value::FromScript(ForeignScript);
                                 return Result;
                             });
        bool ForeignRejected = false;
        try
        {
            Guarded.ValidateOwnedValue(Foreign.GetGlobal("probe"));
        }
        catch (const std::invalid_argument&)
        {
            ForeignRejected = true;
        }
        Check(ForeignRejected, "host validation accepted a foreign function");

        auto NativeProgram = Compile("def probe(): dynamic { return foreign(); }", {}, {{"foreign", "()->dynamic"}});
        Vm NativeGuarded(NativeProgram.Program);
        NativeGuarded.RegisterNativeFunction(
            "foreign", std::make_shared<ReturnValue>(NativeGuarded, Value::FromScript(ForeignScript)));
        (void)NativeProgram.Initialize(NativeGuarded);
        bool NativeReturnRejected = false;
        try
        {
            (void)NativeGuarded.Run(NativeProgram.Functions.at("probe"));
        }
        catch (const std::invalid_argument&)
        {
            NativeReturnRejected = true;
        }
        Check(NativeReturnRejected, "foreign native return entered another VM");
        try
        {
            (void)ForeignProgram.Initialize(Guarded);
        }
        catch (const std::invalid_argument&)
        {
            std::cout << "Import tests passed\n";
            return 0;
        }
        throw std::runtime_error("foreign script object accepted from import callback");
    }
    catch (const std::exception& Failure)
    {
        std::cerr << "Import tests failed: " << Failure.what() << '\n';
        return 1;
    }
}
