#include <Feather/Import.h>
#include <Feather/Compiler.h>

#include <iostream>
#include <stdexcept>
#include <string>

using namespace Feather;

namespace
{
void Check(bool Condition, const char* Message)
{
    if (!Condition)
        throw std::runtime_error(Message);
}

void Reject(std::string_view Source, const char* Message, std::string_view Diagnostic = {})
{
    try
    {
        (void)Compile(Source);
    }
    catch (const std::runtime_error& Error)
    {
        Check(std::string(Error.what()).find("source byte ") != std::string::npos, "source error lacks position");
        Check(std::string_view(Error.what()).ends_with(Diagnostic), "unexpected compiler diagnostic");
        return;
    }
    throw std::runtime_error(Message);
}

void CheckStringMethodLifetime()
{
    auto Program = Compile(R"(
        def Bind(s: string) { return s.Split; }
        def Slice(b: ByteBuffer) { return b.Slice; }
        def Convert(s: string): (number)->string { return s.Substring; }
        def Pop(a: Array<number>): ()->number { return a.Pop; }
        def RawSlice(a: Array) { return a.Slice; }
        def RawPop(a: Array) { return a.Pop; }
        def RawAdd(a: Array) { return a.Add; }
        def CheckMethods(): bool {
            var b = ByteBuffer(5);
            var slice = Slice(b);
            var sub = Convert("abc");
            var a: Array<number> = [7];
            var pop = Pop(a);
            var copy = RawSlice(a);
            var part = copy(0);
            var take = RawPop(part);
            var add = RawAdd(part);
            try { add("wrong"); } catch (err) {
                return part.Length == 1 && (take() as number) == 7 &&
                       slice(2).Length == 3 && sub(1) == "bc" && pop() == 7;
            }
            return false;
        }
        def Wrong(fn: (number)->Array): void {}
    )");
    Value Split;
    {
        Vm Machine(Program.Program);
        Check(!Program.Initialize(Machine).IsError(), "bound method program initialization");
        Check(Machine.Run(Program.Functions.at("CheckMethods")).AsBool(), "bound builtin signatures");
        Machine.CollectGarbage();
        auto Live = Machine.GetScriptObjectCount();
        Split = Machine.Run(Program.Functions.at("Bind"), {Value::String(std::string("a\0b", 3))});
        Check(!Split.IsError(), "bound string signature");
        Check(Machine.Run(Program.Functions.at("Wrong"), {Split}).IsError(), "wrong bound signature accepted");
        Machine.CollectGarbage();
        {
            auto Result = Machine.Call(Split, {Value::String(std::string(1, '\0'))});
            auto* Parts = Result.AsScriptObject();
            Check(Parts->GetArrayLength() == 2 && Parts->GetArrayElement(0).AsString() == "a" &&
                      Parts->GetArrayElement(1).AsString() == "b",
                  "bound Split lost its bytes across GC");
        }
        Machine.CollectGarbage();
        Check(Machine.GetScriptObjectCount() == Live, "Split result survived without a root");
    }
    std::array Comma{Value::String(",")};
    Check(Split.AsNativeObject()->Call(Comma).IsError(), "bound Split used an expired VM");
}

#if FEATHER_ENABLE_DEBUGGER
class EditParameter final : public VmDebugController
{
public:
    void OnSafePoint(const VmDebugContext& Context) override
    {
        if (!Edited)
        {
            Context.SetLocal(0, 0, Value::Number(99));
            Edited = true;
        }
    }

    void OnError(const VmDebugContext&, const Value&, DebugErrorOrigin) override
    {
    }

    void OnExecutionFinished(bool) override
    {
    }

private:
    bool Edited = false;
};
#endif
class DoubleNative final : public NativeObject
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

    Value Call(std::span<const Value> Arguments) override
    {
        return Value::Number(Arguments[0].AsNumber() * 2);
    }
};

class UpdateArrayNative final : public NativeObject
{
public:
    explicit UpdateArrayNative(Vm& Machine) : Machine(Machine)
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
        if (Arguments.empty())
        {
            auto* Array = Machine.CreateArray();
            Array->AppendArray(Value::Number(10));
            Array->AppendArray(Value::Number(20));
            return Value::FromScript(Array);
        }
        Check(Arguments.size() == 1 && Arguments.front().IsScriptObject(), "native array argument");
        auto* Array = Arguments.front().AsScriptObject();
        Check(Array->IsArray() && Array->GetArrayLength() == 2, "native array type and length");
        Check(Array->GetArrayElement(0).AsNumber() == 20 && Array->GetArrayElement(1).AsNumber() == 30,
              "native array element order");
        Check(!Array->RemoveArrayAt(2) && Array->GetArrayLength() == 2, "native invalid removal leaves array intact");
        Check(Array->RemoveArrayAt(0), "native RemoveArrayAt");
        Array->AppendArray(Value::Number(40));
        return Arguments.front();
    }

private:
    Vm& Machine;
};
} // namespace

int RunM4Tests(int, char**)
{
    try
    {
        auto Inferred = Compile(R"(
            class Box<T> { def Identity(value: T) { return value; } }
            class Numbers : Box<number> {}
            def answer() { return Numbers().Identity(42); }
        )");
        Check(Inferred.Program->Constants.at(Inferred.Functions.at("answer")).Function->ReturnType == "number",
              "inherited generic method lost its inferred result");
        Reject("var alias = f; def f(x): number { return 1; }", "forward reference hid an untyped parameter",
               "parameter x requires a type");
        Reject("def f(x = null) { return x; }", "null default cannot determine a parameter type");
        Reject("def f(flag: bool) { if (flag) { return 1; } }", "inferred nonvoid result has a fallthrough path");
        Reject("def f(value: dynamic) { return value; }", "dynamic result needs an annotation");
        Reject("class Box { var field; }", "field without a type or initializer");
        Reject("def f(x) { return x; }", "untyped parameter", "parameter x requires a type");
        Reject("def f(n: bool) { if (n) { return 1; } return false; }", "mixed inferred result");
        Reject("def f() { return null; }", "ambiguous null result");
        Reject("def f() { return f(); }", "recursive inferred result");
        Reject("def f(a: dynamic) { return a.Pop(); }", "dynamic array member without cast");
        Reject("class A { def f() { return 1; } } class B:A { override def f() { return true; } }",
               "incompatible inferred override");
        Reject("import text; def f() { text.Missing; }", "unknown module member");
        Reject("import vm; def f() { vm.get_type; }", "unknown vm member");
        Reject("import vm; def f() { vm.eval_bytecode; }", "removed vm member");
        Reject("def f(a:Array) { a.extra; }", "unknown array member");
        Reject("def f(a:Array) { a.extra = 99; }", "write to unknown array member");
        Reject("def f(o: object) { var v = o.x; }", "untyped open member");
        Reject("def f(o: object) { return o.x + 1; }", "unchecked open-member arithmetic");
        Reject("def f(o: object) { o.fn(); }", "untyped open-member call");
        Reject("def f(s: string) { return s.Missing; }", "unknown string member");
        Reject("def f(s: string) { s.Length = 3; }", "write to string length");
        Reject("def f(s: string) { return s[0]; }", "string index");
        Reject("def f(s: string) { s.Contains = 1; }", "write to string method");
        CheckStringMethodLifetime();
        auto Compiled = Compile(R"(
            // Every function is available when top-level statements run.
            def sum(n: number, base = 3) {
                var i = 0;
                while (i < n) { base = base + i; i = i + 1; }
                return base;
            }
            def twice(x: number) { return x + x; }
            def compute(x: number) {
                var result = twice(sum(x));
                { var result = 99; }
                return result;
            }
            def make(x: number) {
                var item = object();
                item.answer = x;
                item[2] = x + 1;
                return item;
            }
            def choose(x: number) { if (x < 2) { return 11; } else { return 22; } }
            def implicit() { var unused: number; }
            var answer = compute(4);
        )");
        Vm Machine(Compiled.Program);
        Check(Compiled.Initialize(Machine).GetType() == ValueType::Null, "initializer result");
        Check(Machine.GetGlobal("answer").AsNumber() == 18, "initializer and calls");
        Check(Machine.Run(Compiled.Functions.at("sum"), {Value::Number(3), Value::Number(10)}).AsNumber() == 13,
              "explicit argument overrides default");
        Check(Machine.Run(Compiled.Functions.at("choose"), {Value::Number(1)}).AsNumber() == 11, "if true branch");
        Check(Machine.Run(Compiled.Functions.at("choose"), {Value::Number(3)}).AsNumber() == 22, "if false branch");
        Check(Machine.Run(Compiled.Functions.at("implicit")).GetType() == ValueType::Null, "implicit return");

        auto Arguments = Compile(R"(
            import vm;
            var target: dynamic = vm.GetArgument;
            def probe(a: dynamic = 10, extra: dynamic = null): dynamic {
                var argc = vm.GetArgumentCount;
                var argv = vm.GetArgument;
                if (argc() == 0) { return a; }
                if (argc() == 1) { return argv(0); }
                a = 99;
                if ((argv(0) as number) != 20) { return false; }
                if ((probe() as number) != 10) { return false; }
                if (argc() != 2) { return false; }
                {
                    var caught = false;
                    try { argv(2); } catch (err) { caught = true; }
                    if (caught == false) { return false; }
                }
                {
                    var caught = false;
                    try { argv(0.5); } catch (err) { caught = true; }
                    if (caught == false) { return false; }
                }
                {
                    var caught = false;
                    try { argv(-1); } catch (err) { caught = true; }
                    if (caught == false) { return false; }
                }
                {
                    var caught = false;
                    try { vm.Invoke(argv, ["0"]); } catch (err) { caught = true; }
                    if (caught == false) { return false; }
                }
                {
                    var caught = false;
                    try { vm.Invoke(argv, []); } catch (err) { caught = true; }
                    if (caught == false) { return false; }
                }
                {
                    var caught = false;
                    try { vm.Invoke(argc, [0]); } catch (err) { caught = true; }
                    if (caught == false) { return false; }
                }
                return argv(1);
            }
            def nested(): dynamic {
                if (!(probe(null) is null)) { return false; }
                return probe(20, 30);
            }
            def read_original(a: number, b = 17) {
                var getter = vm.GetArgument;
                return a + b + (getter(0) as number) + vm.GetArgumentCount();
            }
            def mutate_parameter(a: number) {
                a = a + 1;
                return vm.GetArgument(0) as number;
            }
            def call_target(a:number,b:number): dynamic { return vm.Invoke(target, [a,b]); }
            def rebound(a:number,b:number) {
                target = probe;
                var result = call_target(a,b) as number;
                if (result != b) { return false; }
                target = vm.GetArgument;
                try { call_target(a,b); } catch (err) { return true; }
                return false;
            }
        )");
        Vm ArgsVm(Arguments.Program);
        const auto VmModule = ArgsVm.GetVmModule();
        RegisterModuleImport(ArgsVm, [&](std::string_view, std::string_view) { return ArgsVm.GetVmModule(); });
        Arguments.Initialize(ArgsVm);
        Check(ArgsVm.Run(Arguments.Functions.at("nested")).AsNumber() == 30,
              "script argument count, values and frame isolation");
        Check(ArgsVm.Run(Arguments.Functions.at("rebound"), {Value::Number(20), Value::Number(30)}).AsBool(),
              "slot call lost its argument snapshot or cached a rebound global");
        Check(ArgsVm.Run(Arguments.Functions.at("probe"), {Value::Number(20), Value::Number(30)}).AsNumber() == 30,
              "host entry argument count and values");
        const auto Argc = static_cast<NativeObject*>(VmModule.AsObject())->GetMember(Value::String("GetArgumentCount"));
        Check(ArgsVm.Call(Argc, {}).IsError(), "argument lookup without a script frame");

        Check(ArgsVm.Run(Arguments.Functions.at("mutate_parameter"), {Value::Number(5)}).AsNumber() == 5,
              "packed add overwrote original argument");
#if FEATHER_ENABLE_DEBUGGER
        ArgsVm.SetDebugController(std::make_shared<EditParameter>());
        Check(ArgsVm.Run(Arguments.Functions.at("read_original"), {Value::Number(5)}).AsNumber() == 122,
              "debugger parameter edit changed original argument or counted a default");
        ArgsVm.SetDebugController({});
#endif

        auto ArrayProgram = Compile(R"(
            import vm;
            var selected = array();
            def select_receiver() { selected = array(); return 23; }
            def choose(a: number) { return a + 1; }
            def exercise() {
                var original = selected;
                selected.Add(select_receiver());
                if ((original[0] as number) != 23) { return false; }
                if (selected.Length != 0) { return false; }
                var other = object();
                other.Add = choose;
                if ((other.Add as (number)->number)(4) != 5) { return false; }
                var target = array();
                var alias = target;
                var append = target.Add;
                if (append == target.Add) { return false; }
                target = array();
                append(7);
                if ((alias[0] as number) != 7) { return false; }
                if (target.Length != 0) { return false; }
                var item = object(); item.marker = 19;
                if (target.Add(item) != true) { return false; }
                if (((target[0] as object).marker as number) != 19) { return false; }
                if (target.Remove(item) != true) { return false; }
                if (target.Remove(item) != false) { return false; }
                if (target.Add(11) != true) { return false; }
                if (target.RemoveAt(0) != true) { return false; }
                {
                    var caught = false;
                    try { target.RemoveAt(0); } catch (err) { caught = true; }
                    if (caught == false) { return false; }
                }
                if (target.Add(3 + 4) != true) { return false; }
                if ((target[0] as number) != 7) { return false; }
                var native = new_array();
                if (native.Length != 2) { return false; }
                if (native.RemoveAt(0) != true) { return false; }
                if (native.Add(30) != true) { return false; }
                {
                    var caught = false;
                    try { native.RemoveAt(2); } catch (err) { caught = true; }
                    if (caught == false) { return false; }
                }
                {
                    var caught = false;
                    try { vm.RawSet(native, "Length", 1); } catch (err) { caught = true; }
                    if (caught == false) { return false; }
                }
                {
                    var caught = false;
                    try { native[2] = 99; } catch (err) { caught = true; }
                    if (caught == false) { return false; }
                }
                var script = array();
                script.Add(20);
                script.Add(30);
                if (update_array(script) != script) { return false; }
                if ((script[0] as number) != 30) { return false; }
                if ((script[1] as number) != 40) { return false; }
                if (update_array(native) != native) { return false; }
                if ((native[0] as number) != 30) { return false; }
                if ((native[1] as number) != 40) { return false; }
                return native.Length == 2;
            }
        )",
                                    {}, {{"new_array", "()->Array"}, {"update_array", "(Array)->Array"}});
        Vm ArrayVm(ArrayProgram.Program);
        RegisterModuleImport(ArrayVm, [&](auto, auto) { return ArrayVm.GetVmModule(); });
        ArrayVm.RegisterNativeFunction("new_array", std::make_shared<UpdateArrayNative>(ArrayVm));
        ArrayVm.RegisterNativeFunction("update_array", std::make_shared<UpdateArrayNative>(ArrayVm));
        ArrayProgram.Initialize(ArrayVm);
        Check(ArrayVm.Run(ArrayProgram.Functions.at("exercise")).AsBool(), "native array round trip");

        auto InvokeProgram = Compile(R"(
            import vm;
            var invoke = vm.Invoke;
            def inspect(a: dynamic = 10, b: dynamic = null, c: dynamic = null): dynamic {
                if (vm.GetArgumentCount() == 0) { return a; }
                if ((invoke(vm.GetArgumentCount, array()) as number) != 3) { return false; }
                if ((a is null) == false) { return false; }
                if ((vm.GetArgument(1) as number) != 7) { return false; }
                return vm.GetArgument(2);
            }
            def forward(n: number): number {
                if (n == 0) { return 42; }
                var args = array();
                args.Add(n - 1);
                return invoke(forward, args) as number;
            }
            def exercise() {
                if ((invoke(inspect, array()) as number) != 10) { return false; }
                var args = array();
                args.Add(null);
                args.Add(7);
                args.Add(42);
                if ((invoke(inspect, args) as number) != 42) { return false; }
                var nativeArgs = array();
                nativeArgs.Add(21);
                if ((invoke(double, nativeArgs) as number) != 42) { return false; }
                {
                    var caught = false;
                    try { invoke(1, args); } catch (err) { caught = true; }
                    if (caught == false) { return false; }
                }
                {
                    var caught = false;
                    try { vm.Invoke(invoke, [inspect, object()]); } catch (err) { caught = true; }
                    if (caught == false) { return false; }
                }
                {
                    var caught = false;
                    try { vm.Invoke(invoke, [inspect]); } catch (err) { caught = true; }
                    if (caught == false) { return false; }
                }
                var cycle = array();
                cycle.Add(invoke);
                cycle.Add(cycle);
                {
                    var caught = false;
                    try { invoke(invoke, cycle); } catch (err) { caught = true; }
                    if (caught == false) { return false; }
                }
                return forward(80) == 42;
            }
        )",
                                     {}, {{"double", "(number)->number"}});
        Vm InvokeVm(InvokeProgram.Program);
        RegisterModuleImport(InvokeVm, [&](std::string_view, std::string_view) { return InvokeVm.GetVmModule(); });
        InvokeVm.RegisterNativeFunction("double", std::make_shared<DoubleNative>());
        InvokeProgram.Initialize(InvokeVm);
        Check(InvokeVm.Run(InvokeProgram.Functions.at("exercise")).AsBool(),
              "Invoke forwards arguments with normal call frames");
        auto* NativeArgs = InvokeVm.CreateArray();
        NativeArgs->AppendArray(Value::Number(21));
        Check(InvokeVm.Call(InvokeVm.GetGlobal("invoke"), {InvokeVm.GetGlobal("double"), Value::FromScript(NativeArgs)})
                      .AsNumber() == 42,
              "Invoke called from the host");

        auto Item = Machine.Run(Compiled.Functions.at("make"), {Value::Number(41)}).AsScriptObject();
        Check(Item->GetRaw(Value::String("answer"))->AsNumber() == 41, "dot member assignment");
        Check(Item->GetRaw(Value::Number(2))->AsNumber() == 42, "index member assignment");

        auto Recursion = Compile("def fact(n: number): number { if (n < 2) { return 1; } return n * fact(n - 1); }");
        Vm Recursive(Recursion.Program);
        Recursion.Initialize(Recursive);
        Check(Recursive.Run(Recursion.Functions.at("fact"), {Value::Number(5)}).AsNumber() == 120, "recursive call");

        auto HostCall = Compile("def apply(x: number) { return double(x); }", {}, {{"double", "(number)->number"}});
        Vm Hosted(HostCall.Program);
        Hosted.RegisterNativeFunction("double", std::make_shared<DoubleNative>());
        HostCall.Initialize(Hosted);
        Check(Hosted.Run(HostCall.Functions.at("apply"), {Value::Number(7)}).AsNumber() == 14,
              "compiled script calls host native function");

        auto Assign = Compile("def value() { var x = 1; return x = 2 + 3 * 4; }");
        Vm AssignmentVm(Assign.Program);
        Check(AssignmentVm.Run(Assign.Functions.at("value")).AsNumber() == 14, "assignment value and precedence");
        auto NotEqual = Compile("def values() { return 1 != 2; } "
                                "def same() { return \"x\" != \"x\"; } "
                                "def mixed() { return 1 != \"1\"; } "
                                "def objects() { var value = object(); return value != value; }");
        Vm NotEqualVm(NotEqual.Program);
        Check(NotEqualVm.Run(NotEqual.Functions.at("values")).AsBool(), "different numbers were equal");
        Check(!NotEqualVm.Run(NotEqual.Functions.at("same")).AsBool(), "equal strings were different");
        Check(NotEqualVm.Run(NotEqual.Functions.at("mixed")).AsBool(), "different value types were equal");
        Check(!NotEqualVm.Run(NotEqual.Functions.at("objects")).AsBool(), "one object was different from itself");
        auto LoopControl = Compile(R"(
            def nested() {
                var outer = 0;
                var total = 0;
                while (outer < 3) {
                    outer = outer + 1;
                    var inner = 0;
                    while (inner < 4) {
                        inner = inner + 1;
                        if (inner == 2) { continue; }
                        if (inner == 4) { break; }
                        total = total + outer * 10 + inner;
                    }
                }
                return total;
            }
            def stop() {
                var value = 0;
                while (true) { value = value + 1; break; value = 99; }
                return value;
            }
            var top = 0;
            while (top < 3) {
                top = top + 1;
                if (top < 2) { continue; }
                break;
            }
        )");
        Vm LoopControlVm(LoopControl.Program);
        Check(LoopControl.Initialize(LoopControlVm).GetType() == ValueType::Null &&
                  LoopControlVm.GetGlobal("top").AsNumber() == 2,
              "top-level break/continue failed");
        Check(LoopControlVm.Run(LoopControl.Functions.at("nested")).AsNumber() == 132,
              "nested break/continue targeted the wrong loop");
        Check(LoopControlVm.Run(LoopControl.Functions.at("stop")).AsNumber() == 1,
              "break did not skip the rest of the loop body");
        auto Exported =
            Compile("export var answer = 41; export def add(x: number) { return answer + x; } var hidden = 9;");
        Check(Exported.Exports.size() == 2 && Exported.Exports[0] == "answer" && Exported.Exports[1] == "add",
              "export declarations were not recorded");
        Vm ExportVm(Exported.Program);
        Exported.Initialize(ExportVm);
        Check(ExportVm.Run(Exported.Functions.at("add"), {Value::Number(1)}).AsNumber() == 42,
              "export modifier changed function behavior");
        try
        {
            Compiled.Initialize(AssignmentVm);
            throw std::runtime_error("foreign module accepted");
        }
        catch (const std::invalid_argument&)
        {
        }

        Reject("def f(a:Array) { a.Add(); }", "missing raw array argument accepted");
        Reject("def f(a:Array) { a.Add(1, 2); }", "extra raw array argument accepted");
        Reject(R"(def f(s: string) { return s.Equals(1); })", "wrong string argument type accepted");
        Reject(R"(def f(s: string) { return s.ByteAt(); })", "missing ByteAt index accepted",
               "string.ByteAt received the wrong number of arguments");
        Reject(R"(def f(s: string) { return s.ByteAt(0, 1); })", "extra ByteAt argument accepted",
               "string.ByteAt received the wrong number of arguments");
        Reject(R"(def f(s: string) { return s.ByteAt(false); })", "boolean ByteAt index accepted",
               "string.ByteAt expects a number argument");
        Reject(R"(def f(s: string) { return s.Substring(); })", "missing string method argument accepted");
        Reject(R"(def f(s: string) { return s.Trim(1); })", "extra string method argument accepted");
        Reject(R"(def f(s: string, x: number) { return s.Substring(byref x); })", "string byref argument accepted");
        Reject(R"(def f(s: string): bool { return s.Length; })", "incorrect string property type accepted");
        Reject("fn old() {}", "old function keyword accepted");
        Reject("let old = 1;", "old variable keyword accepted");
        Reject("def a(x, x) {}", "duplicate parameter accepted");
        Reject("def a(x = 1, y) {}", "invalid default order accepted");
        Reject("def a() { var x; var x; }", "duplicate local accepted");
        Reject("def a() { export var x = 1; }", "block export accepted");
        Reject("export return 1;", "nondeclaration export accepted");
        Reject("def a() { (1 + 2) = 3; }", "invalid assignment accepted");
        Reject("def a() { return \"bad\\q\"; }", "invalid escape accepted");
        Reject("def a() { return 1e9999; }", "number overflow accepted");
        Reject("def a() { return 1 }", "missing semicolon accepted");
        Reject("def a() { return !; }", "missing unary operand accepted");
        Reject("def f() { for (var i=0; i<1; i+=1) {} return i; }", "for variable leaked");
        Reject("switch (1) { default: }", "removed switch statement accepted");
        Reject("select (1) { default: default: }", "duplicate default accepted");
        Reject("select (1) { case 1: continue; }", "select treated as a loop");
        Reject("select (1) { default: var f = @ { break; }; }", "break crossed function boundary");
        Reject("select (true) { case 1: }", "wrong case type accepted");
        Reject("enum A { X } enum B { X } select (A.X) { case B.X: }", "mixed enum labels accepted");
        Reject("enum A { X } select (A.X) { case 0: }", "number label for enum accepted");
        Reject("select (1) { case 1: var x = 3; case 2: x += 1; }", "case local leaked");
        Reject("def f(x: byte) { x |= 1; }", "number silently narrowed to byte");
        Reject("def f(s: string) { s.Length += 1; }", "read-only compound store accepted");
        Reject("def f(s: string) { return s & 1; }", "string bitwise operand accepted");
        Reject("def f(x: number): number { select(x) { default: out; return 2; } }",
               "unreachable select return accepted");
        try
        {
            (void)Compile("/* a\nb */  /* unclosed");
            throw std::logic_error("unterminated block comment accepted");
        }
        catch (const std::runtime_error& E)
        {
            Check(std::string(E.what()).find("source byte 11 (2:7): unterminated block comment") != std::string::npos,
                  "wrong block comment diagnostic position");
        }
        Reject("def a() { break; }", "break outside loop accepted");
        Reject("def a() { continue; }", "continue outside loop accepted");
        Reject("break;", "top-level break outside loop accepted");
        Reject("continue;", "top-level continue outside loop accepted");
        Reject("def a() { return \"\xFF\"; }", "invalid UTF-8 string accepted");
        Reject("// \xFF\nfn a() {}", "invalid UTF-8 comment accepted");
        Reject("def a() { return " + std::string(300, '-') + "1; }", "deep unary expression accepted");
        std::cout << "M4 compiler tests passed\n";
        return 0;
    }
    catch (const std::exception& Failure)
    {
        std::cerr << "M4 compiler tests failed: " << Failure.what() << '\n';
        return 1;
    }
}
