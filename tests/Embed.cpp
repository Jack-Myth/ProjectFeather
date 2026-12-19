#include <Feather/Import.h>
#include <Feather/ByteBuffer.h>
#include <Feather/Compiler.h>
#include <Feather/NativeModule.h>

#include <array>
#include <future>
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
        if (Arguments.size() != 1 || Arguments[0].GetType() != ValueType::Number)
            return Value::Error("expected one number");
        return Value::Number(Arguments[0].AsNumber() * 2);
    }
};

void CheckNativeSignatures()
{
    using T = NativeValueType;
    NativeModuleDeclaration Schema{};
    Schema.Functions.emplace("value", NativeSignature{T::Dynamic, {}});
    Schema.Functions.emplace("done", NativeSignature{T::Void, {}});
    auto Text = Schema.Describe();
    Check(Text.find("value(): dynamic") != Text.npos && Text.find("done(): void") != Text.npos,
          "native result types missing from declarations");
    CompileNativeDeclarations(Text);
    for (auto Decl : {"export def missing() {}", "export def missing(x): void {}", "export var x = 7;"})
    {
        try
        {
            CompileNativeDeclarations("// Feather native 00000000000000000000000000000000\n" + std::string(Decl));
        }
        catch (const std::exception&)
        {
            continue;
        }
        throw std::runtime_error("incomplete native declaration accepted");
    }
    auto Host = Compile("def apply(f:(number)->number):number { return f(4); }", {},
                        {{"good", "(number)->number"}, {"bad", "(number)->string"}});
    Vm Machine(Host.Program);
    Machine.RegisterNativeFunction("good", std::make_shared<DoubleNative>());
    Machine.RegisterNativeFunction("bad", std::make_shared<DoubleNative>());
    Host.Initialize(Machine);
    auto Good = Machine.GetGlobal("good");
    Check(Machine.Run(Host.Functions.at("apply"), {Good}).AsNumber() == 8, "lost host function signature");
    Check(Machine.Call(Machine.GetGlobal("bad"), {Value::Number(1)}).IsError(), "wrong host result accepted");
    Check(Machine.Call(Good, {}).IsError(), "wrong host argument count accepted");
    bool Missing = false;
    try
    {
        Machine.RegisterNativeFunction("missing", std::make_shared<DoubleNative>());
    }
    catch (const std::invalid_argument&)
    {
        Missing = true;
    }
    Check(Missing, "undeclared native function registered");
    Schema.Values.emplace("invalid", T::Void);
    bool Rejected = false;
    try
    {
        Schema.Describe();
    }
    catch (const std::invalid_argument&)
    {
        Rejected = true;
    }
    Check(Rejected, "void native value exported");
    try
    {
        NativeSignature{T::Void, {{"x", T::Void}}}.Validate();
    }
    catch (const std::invalid_argument&)
    {
        return;
    }
    throw std::runtime_error("void native parameter accepted");
}

void CheckReentrantArguments()
{
    auto Program = Compile(R"(
        import host;
        def inner(x: number) { array(); return x; }
        def outer() { return host.reenter(3, 19, null, "retained"); }
    )",
                           [](std::string_view)
                           {
                               return CompileNativeDeclarations(
                                   "// Feather native 01000000000000000000000000000000\nexport def "
                                   "reenter(count:number,value:number,extra:dynamic,text:string):number {}");
                           });
    Vm Machine(Program.Program);
    NativeModuleGuid Id{{1}};
    NativeModuleBuilder Host(Machine, Id, "host");
    using T = NativeValueType;
    Host.AddFunction(
        "reenter",
        {T::Number, {{"count", T::Number}, {"value", T::Number}, {"extra", T::Dynamic}, {"text", T::String}}},
        [&](NativeCallFrame& Frame)
        {
            auto Args = Frame.Arguments();
            Check(Args.size() == 4 && Args[0].AsNumber() == 3, "outer native arguments");
            Check(Machine.Call(Machine.GetGlobal("inner"), {Args[3]}).IsError(),
                  "unchecked reentrant callback argument");
            auto Result = Machine.Run(Program.Functions.at("inner"), {Value::Number(42)});
            Check(Result.AsNumber() == 42 && Args.size() == 4 && Args[3].AsString() == "retained",
                  "nested native call overwrote outer arguments");
            return Args[1];
        });
    auto Api = Host.Build();
    RegisterModuleImport(Machine, [&](std::string_view, std::string_view) { return Api; });
    Program.Initialize(Machine);
    Check(Machine.Run(Program.Functions.at("outer")).AsNumber() == 19, "reentrant return");
}

void CheckManyNativeArguments()
{
    auto Program = Compile(
        R"(
        import host;
        def run() {
            var a = host.sum();
            var b = host.sum(1, 2, 3, 4, 5, 6, 7, 8);
            var c = host.sum(1, 2, 3, 4, 5, 6, 7, 8, 9, 10);
            return a + b * 100 + c;
        }
    )",
        [](std::string_view)
        {
            return CompileNativeDeclarations(
                "// Feather native 02000000000000000000000000000000\nexport def sum(...values:number):number {}");
        });
    Vm Machine(Program.Program);
    NativeModuleGuid Id{{2}};
    NativeModuleBuilder Host(Machine, Id, "host");
    using T = NativeValueType;
    Host.AddFunction(
        "sum", {T::Number, {}, NativeParameter{"values", T::Number}},
        [](NativeCallFrame& Frame)
        {
            auto Args = Frame.Arguments();
            double Total = 0;
            for (const auto& Arg : Args)
                Total += Arg.AsNumber();
            return Value::Number(Total);
        },
        NativeCallMode::Replayable);
    auto Api = Host.Build();
    RegisterModuleImport(Machine, [&](std::string_view, std::string_view) { return Api; });
    Program.Initialize(Machine);
    Check(Machine.Run(Program.Functions.at("run")).AsNumber() == 3655, "inline and overflow native arguments");
}

void CheckMessageArchive()
{
    auto Program = std::make_shared<Module>();
    std::vector<std::uint8_t> Packet;
    {
        Vm Sender(Program);
        auto* State = Sender.CreateScriptObject();
        auto* Items = Sender.CreateArray();
        auto Buffer = ByteBufferLibrary(Sender).Create(std::string("a\0b", 3));
        // Check the wire encoding independently of the reader.
        const std::vector<std::uint8_t> ExpectedPacket{
            'F',  'T',  'M',  '4',  1,    0,    0,    0,    1,    0,    0,  0,   8, 0x2d, 0x33, 0xd7, 0x69, 0x4a, 0x83,
            0x46, 0xc0, 0xb5, 0x87, 0x65, 0x72, 0x47, 0x4f, 0x1f, 0xd2, 10, 0,   0, 0,    'B',  'y',  't',  'e',  'B',
            'u',  'f',  'f',  'e',  'r',  3,    0,    0,    0,    'a',  0,  'b', 5, 0,    0,    0,    0};
        auto Obsolete = ExpectedPacket;
        Obsolete[3] = '3';
        bool Rejected = false;
        try
        {
            Sender.DeserializeArguments(Obsolete);
        }
        catch (const std::invalid_argument&)
        {
            Rejected = true;
        }
        Check(Rejected, "obsolete message format accepted");
        Check(Sender.SerializeArguments(std::array{Buffer}) == ExpectedPacket, "ByteBuffer message encoding changed");
        State->SetRaw(Value::String("owner"), Value::FromScript(State));
        Items->AppendArray(Value::FromScript(State));
        Items->AppendArray(Buffer);
        State->SetRaw(Value::Number(2.5), Value::FromScript(Items));
        std::array Arguments{Value{},
                             Value::Bool(true),
                             Value::Byte(42),
                             Value::Number(42),
                             Value::String("message"),
                             Value::FromScript(State),
                             Value::FromScript(Items),
                             Buffer};
        Packet = Sender.SerializeArguments(Arguments);
        Items->RemoveArrayAt(0);
    }

    auto Worker = std::async(
        std::launch::async,
        [Packet = std::move(Packet)]
        {
            Vm Receiver(std::make_shared<Module>());
            const auto Arguments = Receiver.DeserializeArguments(Packet);
            Check(Arguments.size() == 8 && Arguments[0].GetType() == ValueType::Null && Arguments[1].AsBool() &&
                      Arguments[2].GetType() == ValueType::Byte && Arguments[2].AsByte() == 42 &&
                      Arguments[3].GetType() == ValueType::Number && Arguments[3].AsNumber() == 42 &&
                      Arguments[4].AsString() == "message",
                  "message preserves argument order and types");
            auto Root = Receiver.AddToRoot(Arguments[5]);
            Receiver.CollectGarbage();
            auto* State = Root.Get().AsScriptObject();
            auto* Items = Arguments[6].AsScriptObject();
            Check(State->GetRaw(Value::Number(2.5))->AsScriptObject() == Items &&
                      Items->GetArrayElement(0).AsScriptObject() == State &&
                      State->GetRaw(Value::String("owner"))->AsScriptObject() == State,
                  "message preserves shared references, cycles and self references");
            Check(Items->GetArrayElement(1).AsObject() == Arguments[7].AsObject() &&
                      *ByteBufferData(Arguments[7]) == std::string("a\0b", 3) &&
                      &static_cast<NativeObject*>(Arguments[7].AsObject())->GetNativeObjectType()->GetVm() == &Receiver,
                  "binary data uses the receiver's native type");
            try
            {
                Receiver.DeserializeArguments(std::span(Packet).first(Packet.size() - 1));
            }
            catch (const std::invalid_argument&)
            {
                return;
            }
            throw std::runtime_error("truncated message archive was accepted");
        });
    Worker.get();
}
} // namespace

int RunEmbedTests(int, char**)
{
    try
    {
        auto Program = std::make_shared<Module>();
        Program->DeclareBinding("double", BindingKind::Var, Program->AddType("(number)->number"));
        auto Name = Program->AddString("double");
        auto Three = Program->AddNumber(3);
        Builder Code;
        Code.ABx(Op::GetGlobal, 0, Name);
        Code.ABx(Op::LoadConst, 1, Three);
        Code.ABC(Op::Call, 0, 0, 1);
        Code.ABC(Op::Return, 0);
        auto Body = std::make_shared<FunctionPrototype>();
        Body->ReturnType = "number";
        Body->MaxRegisters = 2;
        Body->Code = std::move(Code).Finish();
        auto Entry = Program->AddFunction(Body);

        Vm Machine(Program);
        Machine.RegisterNativeFunction("double", std::make_shared<DoubleNative>());
        Check(Machine.Run(Entry).AsNumber() == 6, "registered native call");
        Check(Machine.GetGlobal("double").GetObjectType() == ObjectType::Host, "host global lookup");
        auto Script = Machine.CreateScriptObject();
        Machine.SetGlobal("entity", Value::FromScript(Script));
        Check(Machine.CollectGarbage() == 0, "host global keeps script object");
        auto Handle = Machine.AddToRoot(Machine.GetGlobal("entity"));
        Machine.SetGlobal("entity", Value{});
        Check(Machine.CollectGarbage() == 0, "RootHandle keeps global result");
        Handle.Reset();
        Check(Machine.CollectGarbage() == 1, "released host value is collected");
        auto Missing = Machine.GetGlobal("unknown");
        Check(Missing.IsError() && dynamic_cast<ErrorObject*>(Missing.AsObject())->GetMessage() == "undefined global",
              "host can inspect language Error");
        CheckNativeSignatures();
        CheckReentrantArguments();
        CheckManyNativeArguments();
        CheckMessageArchive();
        std::cout << "Embedding tests passed\n";
        return 0;
    }
    catch (const std::exception& Failure)
    {
        std::cerr << "Embedding tests failed: " << Failure.what() << '\n';
        return 1;
    }
}
