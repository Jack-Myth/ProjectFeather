#include <Feather/Compiler.h>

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

class SharedErrorCall final : public NativeObject
{
public:
    explicit SharedErrorCall(Value Result) : Result(std::move(Result))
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
        return Result;
    }

private:
    Value Result;
};

#if FEATHER_ENABLE_DEBUGGER
class EditErrorLocal final : public VmDebugController
{
public:
    void OnSafePoint(const VmDebugContext&) override
    {
    }

    void OnExecutionFinished(bool) override
    {
    }

    void OnError(const VmDebugContext& Context, const Value& Error, DebugErrorOrigin) override
    {
        Context.SetLocal(0, 0, Value::Number(7));
        Edited = Error.IsError();
    }

    bool Edited = false;
};
#endif
class ThrowCall final : public NativeObject
{
public:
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
        throw std::runtime_error("native failure");
    }
};

class NestedFaultCall final : public NativeObject
{
public:
    NestedFaultCall(Vm& Machine, std::uint32_t Entry, bool Replace) : Machine(Machine), Entry(Entry), Replace(Replace)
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
        if (!Replace)
        {
            try
            {
                return Machine.Run(Entry);
            }
            catch (...)
            {
                auto Source = Machine.GetFaultLocation();
                ObservedLine = Source ? Source->Line : 0;
                throw;
            }
        }
        try
        {
            return Machine.Run(Entry);
        }
        catch (const std::runtime_error&)
        {
            throw std::runtime_error("native replacement");
        }
    }

    std::size_t ObservedLine = 0;

private:
    Vm& Machine;
    std::uint32_t Entry;
    bool Replace;
};
} // namespace

int RunDiagnosticsTests(int, char**)
{
    try
    {
        const std::pair<std::string_view, std::string_view> InvalidControlFlow[] = {
            {"import vm; def f(){ vm.GC.Collect(1); }", "wrong argument count"},
            {"import alias from \"vm\"; def f(){ alias.GC.RunSuppressed(); }", "wrong argument count"},
            {"import vm; def f(){ vm.GC.Collect = 0; }", "cannot assign to a method"},
            {"import vm; def f(){ vm.GC = 0; }", "cannot assign to a read-only member"},
            {"def f(x:number){ return @[byref x]{}; }", "byref capture is not supported"},
            {"def f(x:number){ return @[x,x=1]{}; }", "duplicate capture"},
            {"def f(x:number){ return @[x](x){}; }", "collides with parameter"},
            {"var x=1; def f(){ return @[x]{}; }", "enclosing local"},
            {"def f(){ return @[missing]{}; }", "enclosing local"},
            {"def f(){ return @[this]{}; }", "requires an instance method"},
            {"class A { static def F(){ return @[this]{}; } }", "requires an instance method"},
            {"def f(x:number){ return @[x]{ x=2; }; }", "read-only"},
            {"def f(x:number){ return @[x]{ x+=1; }; }", "read-only"},
            {"def g(byref n:number){} def f(x:number){ return @[x]{ g(byref x); }; }", "read-only"},
            {"class A {def A(){return null;}}", "constructor cannot return a value"},
            {"class A {def A(x:number){}} class B:A {}", "must begin with super"},
            {"class A {def F(){}} class B:A {def G(){var f=@(){super.F();};}}", "super requires"},
            {"class A {private def F(){}} class B:A {def G(){super.F();}}", "private member access"},
            {"class A {protected class I{}} var x:A.I;", "protected member access"},
            {"try {}", "expected catch or finally"},
            {"def f() { try {} finally { return; } }", "cannot leave finally"},
            {"while (true) { try {} finally { break; } }", "cannot leave finally"},
            {"while (true) { try {} finally { continue; } }", "cannot leave finally"},
            {"outer: for (;;) { try {} finally { while (true) { break outer; } } }", "outside finally"},
            {"select (0) { default: try {} finally { out; } }", "cannot leave finally"},
            {"var finally = 1;", "expected variable name"},
            {"var a = { A: 1, \"A\": 2 };", "duplicate object key"},
            {"var a: Array<number> = [1, false];", "expected number"},
            {"var a = [[1], [2]]; a[0].Insert(0, false);", "expected number"},
            {"var a = [1]; a.Contains(false);", "expected number"},
            {"var a = [1]; a.IndexOf(false);", "expected number"},
            {"var a = [1]; a.Pop(1);", "wrong argument count"},
            {"var a = [1]; a.Clear(1);", "wrong argument count"},
            {"var a = [1]; a.Slice();", "wrong argument count"},
            {"out 1;", "out outside select"},
            {"var a = select (0) { default: out; };", "requires out with a value"},
            {"select (0) { default: out 1; }", "requires bare out"},
            {"var a = select (true) { case true: 1; };", "requires default"},
            {"enum E { A, B } var a = select (E.A) { case E.A: 1; };", "exhaustive enum"},
            {"enum E { A, B } var b = E.B; var a = select (E.A) { case E.A: case b: 1; };", "exhaustive enum"},
            {"var a = select (0) { default: if (aFlag()) { out 1; } }; def aFlag(): bool { return true; }",
             "branch may end"},
            {"var a = select (0) { default: var x = 1; };", "branch may end"},
            {"var a = select (0) { default: { 1; } };", "branch may end"},
            {"var a = select (0) { default: select (1) { default: out; } };", "branch may end"},
            {"var a = select (0) { default: while (true) { break; } };", "branch may end"},
            {"select (0) { default: break; }", "break outside loop"},
            {"for (;;) { break missing; }", "unknown loop label"},
            {"outer: while (true) {} continue outer;", "unknown loop label"},
            {"outer: while (true) { outer: for (;;) {} }", "duplicate active loop label"},
            {"outer: if (true) {}", "label requires for or while"},
            {"outer: while (true) { var f = @ { continue outer; }; }", "unknown loop label"},
            {"outer: while (true) {} def f() { break outer; }", "unknown loop label"},
            {"while (true) { var f = @ { break; }; }", "break outside loop"},
            {"select (0) { default: var f = @ { out; }; }", "out outside select"},
            {"while (true) { break 2; }", "expected ';'"},
            {"var a: number = select (0) { default: \"bad\"; };", "expected number"},
        };
        for (const auto& [Source, Expected] : InvalidControlFlow)
        {
            try
            {
                (void)Compile(Source);
            }
            catch (const std::runtime_error& E)
            {
                if (std::string_view(E.what()).find(Expected) != std::string_view::npos)
                    continue;
                throw;
            }
            throw std::runtime_error("unexpectedly compiled: " + std::string(Source));
        }

        constexpr std::string_view Commented = "def f(x:number) { /* first\r\nsecond */\r  return byte(x); }";
        auto WithComment = Compile(Commented);
        Vm CommentVm(WithComment.Program);
        auto BadOperand = CommentVm.Run(WithComment.Functions.at("f"), {Value::Number(-1)});
        auto Position = CommentVm.GetErrorLocation(BadOperand);
        Check(BadOperand.IsError() && Position && Position->ByteOffset == Commented.find("byte(") &&
                  Position->Line == 3 && Position->Column == 10,
              "operator location after multiline comment");

        constexpr std::string_view Text =
            "def helper(x:number=0) {\n  return byte(x-1);\n}\ndef main() { return helper(); }\n";
        auto Source = Compile(Text);
        Vm Machine(Source.Program);
        Check(!Source.Initialize(Machine).IsError(), "initializer failed");
        auto Error = Machine.Run(Source.Functions.at("main"));
        Check(Error.IsError(), "expected language Error");
        auto Origin = Machine.GetErrorLocation(Error);
        Check(Origin && Origin->ByteOffset == Text.find("byte(") && Origin->Line == 2 && Origin->Column == 10,
              "cross-function Error lost its operator location");

#if FEATHER_ENABLE_DEBUGGER
        auto Editor = std::make_shared<EditErrorLocal>();
        Machine.SetDebugController(Editor);
        Check(Machine.Run(Source.Functions.at("main")).IsError() && Editor->Edited,
              "editing the debugger local changed the pending exception");
        Machine.SetDebugController({});
#endif

        auto Loaded = DeserializeProgram(SerializeProgram(Source));
        Vm LoadedMachine(Loaded.Program);
        Check(!Loaded.Initialize(LoadedMachine).IsError(), "bytecode initializer failed");
        auto LoadedError = LoadedMachine.Run(Loaded.Functions.at("main"));
        Check(LoadedError.IsError() && !LoadedMachine.GetErrorLocation(LoadedError),
              "bare bytecode should use the no-location fallback");

        auto Symbols = SerializeSymbols(Source);
        Check(Symbols == SerializeSymbols(Source), "symbol artifact is not deterministic");
        auto WithSymbols = DeserializeProgram(SerializeProgram(Source));
        AttachSymbols(WithSymbols, Symbols);
        Vm SymbolMachine(WithSymbols.Program);
        Check(!WithSymbols.Initialize(SymbolMachine).IsError(), "symbol initializer failed");
        auto SymbolError = SymbolMachine.Run(WithSymbols.Functions.at("main"));
        auto SymbolOrigin = SymbolMachine.GetErrorLocation(SymbolError);
        Check(SymbolOrigin && SymbolOrigin->ByteOffset == Origin->ByteOffset && SymbolOrigin->Line == Origin->Line &&
                  SymbolOrigin->Column == Origin->Column,
              "symbol artifact did not restore cross-function location");
        Check(WithSymbols.Program->Constants.at(WithSymbols.Functions.at("main")).Function->DebugName == "main",
              "symbol artifact did not restore function names");

        auto Named = Compile("def inspect(arg:number) { var local = arg; return local; }");
        auto NamedBytes = SerializeProgram(Named);
        auto NamedLoaded = DeserializeProgram(NamedBytes);
        Check(SerializeProgram(NamedLoaded) == NamedBytes, "debug names changed the bytecode artifact");
        Check(NamedLoaded.Program->Constants.at(NamedLoaded.Functions.at("inspect")).Function->LocalVariables.empty(),
              "bytecode unexpectedly retained debug locals");
        AttachSymbols(NamedLoaded, SerializeSymbols(Named));
        const auto& NamedBody = *NamedLoaded.Program->Constants.at(NamedLoaded.Functions.at("inspect")).Function;
        Check(NamedBody.DebugName == "inspect" && NamedBody.LocalVariables.size() == 2 &&
                  NamedBody.LocalVariables[0].Name == "arg" && NamedBody.LocalVariables[0].StartPc == 0 &&
                  NamedBody.LocalVariables[0].EndPc == NamedBody.Code.size() &&
                  NamedBody.LocalVariables[1].Name == "local" &&
                  NamedBody.LocalVariables[1].StartPc < NamedBody.LocalVariables[1].EndPc,
              "symbol artifact did not restore local variable scopes");

        auto Wrong = DeserializeProgram(SerializeProgram(Compile("def main() { return 2; }")));
        try
        {
            AttachSymbols(Wrong, Symbols);
            throw std::runtime_error("mismatched symbols accepted");
        }
        catch (const std::invalid_argument&)
        {
        }
        Check(Wrong.Program->Constants[Wrong.Functions.at("main")].Function->Locations.empty(),
              "mismatched symbols mutated the program");
        auto Damaged = Symbols;
        Damaged[Damaged.size() - 1] ^= 1;
        try
        {
            AttachSymbols(Loaded, Damaged);
            throw std::runtime_error("damaged symbols accepted");
        }
        catch (const std::invalid_argument&)
        {
        }
        Check(Loaded.Program->Constants[Loaded.Functions.at("main")].Function->Locations.empty(),
              "damaged symbols mutated the program");

        constexpr std::string_view NativeText = "def main():dynamic { return fail(); } def okay() { return 1; }";
        auto NativeProgram = Compile(NativeText, {}, {{"fail", "()->dynamic"}});
        Vm NativeVm(NativeProgram.Program);
        NativeVm.RegisterNativeFunction("fail", std::make_shared<ThrowCall>());
        NativeProgram.Initialize(NativeVm);
        try
        {
            (void)NativeVm.Run(NativeProgram.Functions.at("main"));
            throw std::runtime_error("native fault did not propagate");
        }
        catch (const std::runtime_error& Failure)
        {
            Check(std::string_view(Failure.what()) == "native failure", "native exception type or message changed");
        }
        auto NativeFault = NativeVm.GetFaultLocation();
        Check(NativeFault && NativeFault->ByteOffset == NativeText.find("fail(") + 4 && NativeFault->Line == 1,
              "native fault did not identify its call site");
        Check(NativeVm.Run(NativeProgram.Functions.at("okay")).AsNumber() == 1 && !NativeVm.GetFaultLocation(),
              "successful outer Run retained a stale fault");

        auto BareNative = DeserializeProgram(SerializeProgram(NativeProgram));
        Vm BareVm(BareNative.Program);
        BareVm.RegisterNativeFunction("fail", std::make_shared<ThrowCall>());
        BareNative.Initialize(BareVm);
        try
        {
            (void)BareVm.Run(BareNative.Functions.at("main"));
        }
        catch (const std::runtime_error&)
        {
        }
        Check(!BareVm.GetFaultLocation(), "bare bytecode unexpectedly had fault symbols");

        constexpr std::string_view NestedText = "def inner() {\n  while (true) { }\n}\n"
                                                "def main():dynamic { return trigger(); }\n";
        auto Nested = Compile(NestedText, {}, {{"trigger", "()->dynamic"}});
        for (bool Replace : {false, true})
        {
            Vm NestedVm(Nested.Program, 100, 20);
            auto Native = std::make_shared<NestedFaultCall>(NestedVm, Nested.Functions.at("inner"), Replace);
            NestedVm.RegisterNativeFunction("trigger", Native);
            Nested.Initialize(NestedVm);
            try
            {
                (void)NestedVm.Run(Nested.Functions.at("main"));
                throw std::runtime_error("nested fault did not propagate");
            }
            catch (const std::runtime_error& Failure)
            {
                Check(std::string_view(Failure.what()) ==
                          (Replace ? "native replacement" : "VM instruction budget exceeded"),
                      "unexpected nested fault message");
            }
            auto Fault = NestedVm.GetFaultLocation();
            if (!Fault || Fault->Line != (Replace ? 4u : 2u))
                throw std::runtime_error("nested fault was attributed to line " +
                                         (Fault ? std::to_string(Fault->Line) : std::string("none")) +
                                         " (inner observed " + std::to_string(Native->ObservedLine) + ")" +
                                         (Replace ? " after replacement" : " after propagation"));
        }

        auto Allocation = Compile("def main() { var x = object(); return x; }");
        Vm AllocationVm(Allocation.Program, 1);
        Allocation.Initialize(AllocationVm);
        auto Occupied = AllocationVm.AddToRoot(Value::FromScript(AllocationVm.CreateScriptObject()));
        try
        {
            (void)AllocationVm.Run(Allocation.Functions.at("main"));
            throw std::runtime_error("allocation limit did not propagate");
        }
        catch (const std::bad_alloc&)
        {
        }
        Check(AllocationVm.GetFaultLocation().has_value(), "allocation fault did not retain its opcode location");

        auto Shared = Value::Error("host failure");
        auto First = Compile("def main():dynamic {\n  return fail();\n}\n", {}, {{"fail", "()->dynamic"}});
        auto Second = Compile("\n\ndef main():dynamic {\n  return fail();\n}\n", {}, {{"fail", "()->dynamic"}});
        Vm FirstVm(First.Program), SecondVm(Second.Program);
        auto Native = std::make_shared<SharedErrorCall>(Shared);
        FirstVm.RegisterNativeFunction("fail", Native);
        SecondVm.RegisterNativeFunction("fail", Native);
        First.Initialize(FirstVm);
        Second.Initialize(SecondVm);
        auto FirstError = FirstVm.Run(First.Functions.at("main"));
        auto SecondError = SecondVm.Run(Second.Functions.at("main"));
        auto FirstOrigin = FirstVm.GetErrorLocation(FirstError);
        auto SecondOrigin = SecondVm.GetErrorLocation(SecondError);
        Check(FirstOrigin && FirstOrigin->Line == 2 && FirstOrigin->Column == 14 && SecondOrigin &&
                  SecondOrigin->Line == 4 && SecondOrigin->Column == 14,
              "shared native Error origins leaked across VMs");

        auto& Body = Source.Program->Constants.at(Source.Functions.at("helper")).EditFunction();
        Body.Locations.front().Pc += 1;
        try
        {
            Source.Program->Validate();
            throw std::runtime_error("bad debug PC accepted");
        }
        catch (const std::invalid_argument&)
        {
        }

        auto InvalidLocals = Compile("def bad(arg:number) { return arg; }");
        auto& BadBody = InvalidLocals.Program->Constants.at(InvalidLocals.Functions.at("bad")).EditFunction();
        BadBody.LocalVariables.front().EndPc = 0;
        try
        {
            InvalidLocals.Program->Validate();
            throw std::runtime_error("bad debug local range accepted");
        }
        catch (const std::invalid_argument&)
        {
        }

        std::cout << "Runtime diagnostics tests passed\n";
        return 0;
    }
    catch (const std::exception& Failure)
    {
        std::cerr << "Runtime diagnostics tests failed: " << Failure.what() << '\n';
        return 1;
    }
}
