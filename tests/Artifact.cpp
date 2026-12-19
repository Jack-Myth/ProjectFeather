#include <Feather/Compiler.h>

#include <algorithm>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <vector>

using namespace Feather;

namespace
{

void Check(bool Good, const char* Message)
{
    if (!Good)
        throw std::runtime_error(Message);
}

template <typename Action> void Reject(Action&& Try, const char* Message)
{
    try
    {
        Try();
    }
    catch (const std::invalid_argument&)
    {
        return;
    }
    throw std::runtime_error(Message);
}

class CaptureCall final : public NativeObject
{
public:
    explicit CaptureCall(std::string& Text) : Text(Text)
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
        if (Arguments.size() != 1 || Arguments[0].GetType() != ValueType::String)
            throw std::runtime_error("invalid quick operator arguments");
        Text = Arguments[0].AsString();
        return {};
    }

private:
    std::string& Text;
};

void CheckRegisterInstructions()
{
    auto Source = Compile(R"(
        def update(x: dynamic, y: dynamic): dynamic {
            if (x is string) { return (x as string) + (y as string); }
            return (x as number) + (y as number);
        }
        def doubled(x: dynamic) { var n = x as number; n = n + n; return n; }
        def different(x: dynamic, y: number) { if (x is string) { return (x as string) != y; } return (x as number) != y; }
        def increment(x:number) { x = x + 1; return x; }
        def score(o:object) { return ((o.value as number) * 3 + 4) - 2; }
        def scale(x:dynamic) { if (!(x is number) && !(x is byte)) { throw Error("invalid operands"); } return 0.5 * (x as number); }
        def fib(n:number):number { if (n < 2) { return n; } return fib(n - 1) + fib(n - 2); }
        def widen(s:string):number { return s.ByteAt(0) as number; }
        def convert(x:dynamic):number { return x as number; }
        def snapshot(x:number) { return x + (x = 8); }
        def recover(x:number, y:dynamic) { try { x = (x + 1) * (y as number); } catch (e) { return x; } return x; }
    )");
    auto HasOp = [&](const char* Name, Op Expected)
    {
        const auto& Body = *Source.Program->Constants.at(Source.Functions.at(Name)).Function;
        for (const auto& I : Body.Code)
            if (I.Code == Expected)
                return true;
        return false;
    };
    Check(HasOp("update", Op::Add) && HasOp("increment", Op::AddConst) && HasOp("score", Op::GetField) &&
              HasOp("score", Op::MulConst) && HasOp("score", Op::AddConst) && HasOp("score", Op::SubConst),
          "optimized opcodes missing");
    Check(HasOp("different", Op::NotEqual), "compiler did not emit NotEqual");
    Check(HasOp("widen", Op::ByteToNum) && !HasOp("widen", Op::Cast) && HasOp("convert", Op::Cast),
          "byte widening requires a proven operand");
    Check(HasOp("scale", Op::MulConst), "literal-left multiplication bytecode");
    Check(Source.Program->Constants.at(Source.Functions.at("fib")).Function->MaxRegisters <= 4, "fib temporary reuse");
    auto Bytes = SerializeProgram(Source);
    auto Loaded = DeserializeProgram(Bytes);
    AttachSymbols(Loaded, SerializeSymbols(Source));
    Vm Machine(Loaded.Program);
    Loaded.Initialize(Machine);
    Check(Machine.Run(Loaded.Functions.at("widen"), {Value::String("A")}).AsNumber() == 65 &&
              Machine.Run(Loaded.Functions.at("convert"), {Value::String("255")}).AsNumber() == 255,
          "verified and dynamic numeric conversions");
    const auto Scale = Loaded.Functions.at("scale");
    Check(Machine.Run(Scale, {Value::Byte(5)}).AsNumber() == 2.5 &&
              std::signbit(Machine.Run(Scale, {Value::Number(-0.0)}).AsNumber()),
          "literal-left numeric promotion");
    auto BadProduct = Machine.Run(Scale, {Value::String("5")});
    Check(BadProduct.IsError() && static_cast<ErrorObject*>(BadProduct.AsObject())->GetMessage() == "invalid operands",
          "literal-left multiplication accepted a string");
    auto Raised = Value::Error("operand failed");
    Check(Machine.Run(Scale, {Raised}).Equals(Raised), "multiplication changed the operand error");
    Check(Machine.Run(Loaded.Functions.at("fib"), {Value::Number(8)}).AsNumber() == 21 &&
              Machine.Run(Loaded.Functions.at("snapshot"), {Value::Number(3)}).AsNumber() == 11 &&
              Machine.Run(Loaded.Functions.at("recover"), {Value::Number(3), Value::String("bad")}).AsNumber() == 3,
          "binary destination reuse changed evaluation or exposed a partial assignment");
    const auto Different = Loaded.Functions.at("different");
    Check(!Machine.Run(Different, {Value::Byte(3), Value::Number(3)}).AsBool(), "NotEqual numeric promotion");
    Check(Machine.Run(Different, {Value::String("3"), Value::Number(3)}).AsBool(), "NotEqual mixed types");
    auto Update = Loaded.Functions.at("update");
    Check(Machine.Run(Loaded.Functions.at("doubled"), {Value::Number(1.25)}).AsNumber() == 2.5,
          "aliased number operands changed");
    Check(Machine.Run(Update, {Value::Number(1.5), Value::Byte(2)}).AsNumber() == 3.5,
          "mixed local addition lost byte promotion");
    Check(Machine.Run(Update, {Value::String("a"), Value::String("b")}).AsString() == "ab",
          "local string concatenation changed");
    Check(Machine.Run(Loaded.Functions.at("doubled"), {Value::Byte(7)}).AsNumber() == 14,
          "aliased byte operands changed");
    auto Error = Machine.Run(Loaded.Functions.at("increment"), {Value::String("x")});
    Check(Error.IsError() && Machine.GetErrorLocation(Error).has_value(), "local addition lost error origin");
    auto Item = Machine.CreateScriptObject();
    Item->SetRaw(Value::String("value"), Value::Byte(5));
    Check(Machine.Run(Loaded.Functions.at("score"), {Value::FromScript(Item)}).AsNumber() == 17,
          "constant field or arithmetic changed");
    auto Store = Compile("def move(x:number) { var y = x; y = 2; return y; }");
    const auto Index = Store.Functions.at("move");
    auto& Body = Store.Program->Constants[Index].EditFunction();
    Check(Body.Code[0].Code == Op::Move && Body.Code[0].A == 1 && Body.Code[0].BC.B == 0 &&
              Body.Code[1].Code == Op::LoadConst && Body.Code[1].A == 1,
          "local destination was not used directly");
    Vm StoreVm(Store.Program);
    Body.Code[0].A = 65535;
    Reject([&] { Store.Program->Validate(); }, "invalid register destination accepted");
    Check(StoreVm.Run(Index, {Value::Number(17)}).AsNumber() == 2, "builder mutation changed a live VM");

    for (auto Method : {Op::CallStringMethod, Op::CallBufferMethod, Op::CallArrayMethod})
    {
        auto Builtin = Compile(Method == Op::CallStringMethod  ? "def f(s:string) { return s.Substring(0); }"
                               : Method == Op::CallArrayMethod ? "def f(a:Array<number>) { a.SetLength(1); }"
                                                               : "def f(b:ByteBuffer) { return b.ToString(); }");
        auto& Code = Builtin.Program->Constants[Builtin.Functions.at("f")].EditFunction().Code;
        auto Call = std::find_if(Code.begin(), Code.end(), [&](auto I) { return I.Code == Method; });
        Check(Call != Code.end(), "builtin method missing");
        Call->BC.C = UINT16_MAX;
        Reject([&] { Builtin.Program->Validate(); }, "invalid builtin method index accepted");
    }

    auto Branch = Compile("def same(a:number,b:number) { if (a == b) { return true; } return false; }");
    auto& First = Branch.Program->Constants[Branch.Functions.at("same")].EditFunction().Code.front();
    First.Flags |= 2;
    Reject([&] { Branch.Program->Validate(); }, "comparison accepted an unknown flag");
    auto Loop = Compile("def count(i:number) { while (i < 3) { i = i + 1; } return i; }");
    auto& Latch = Loop.Program->Constants[Loop.Functions.at("count")].EditFunction().Code.at(1);
    Latch.BC.C = INT16_MAX;
    Reject([&] { Loop.Program->Validate(); }, "invalid counted-loop target accepted");
}

} // namespace

int RunArtifactTests(int, char**)
{
    try
    {
        CheckRegisterInstructions();
        auto EmptyScope = Compile("def local(x:number) { if (true) { var unused = x + 1; } return x; }");
        auto EmptyScopeRoundtrip = DeserializeProgram(SerializeProgram(EmptyScope));
        AttachSymbols(EmptyScopeRoundtrip, SerializeSymbols(EmptyScope));
        const auto EmptyScopeEntry = EmptyScopeRoundtrip.Functions.at("local");
        const auto& Unused = EmptyScopeRoundtrip.Program->Constants[EmptyScopeEntry].Function->LocalVariables.at(1);
        Check(Unused.StartPc == Unused.EndPc, "scope dropped at the next instruction must have an empty debug range");
        auto Source = Compile("var base = 2; def score(x = 3) { return base + x; }");
        auto Bytes = SerializeProgram(Source);
        Check(Bytes.size() > 16 && Bytes[8] == 35 && Bytes[9] == 0, "unexpected current bytecode version");
        Check(Bytes == SerializeProgram(Source), "artifact is not deterministic");
        // Independent little-endian fixture. Load true into register 256 and return it.
        std::vector<std::uint8_t> Wire{
            'F', 'T', 'H', 'R', 'R', 'G', 0,   0,   35,  0,   0, 0, 127, 0, 0,   0,   255, 255, 255, 255, 255,
            255, 255, 255, 1,   0,   0,   0,   2,   0,   0,   0, 0, 0,   0, 0,   0,   0,   0,   0,   0,   1,
            1,   0,   0,   0,   0,   0,   0,   2,   0,   0,   0, 3, 0,   0, 1,   1,   0,   0,   0,   36,  0,
            0,   1,   0,   0,   0,   0,   0,   0,   0,   0,   0, 0, 0,   0, 255, 255, 255, 255, 255, 255, 255,
            255, 0,   4,   0,   0,   0,   'b', 'o', 'o', 'l', 0, 0, 0,   0, 0,   0,   0,   0,   0,   0,   0,
            0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0, 0, 0,   0, 0,   0,   0,   0,   0,   0,   0,
            0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0, 0, 0,   0, 0,   0,   0};
        {
            auto Foreign = std::make_shared<Module>();
            constexpr char Abi[] = "lib\0f\0int32\0int16";
            auto Signature = Foreign->AddString(std::string(Abi, sizeof(Abi) - 1));
            auto Fn = std::make_shared<FunctionPrototype>();
            Fn->ReturnType = "number";
            Builder Code;
            Code.ABC(Op::CallForeign, 0, Signature, 1);
            Code.ABC(Op::Return, 0);
            Fn->Code = std::move(Code).Finish();
            Fn->MaxRegisters = 2;
            auto Id = Foreign->AddFunction(Fn);
            Foreign->Validate();
            Foreign->Constants[Id].EditFunction().MaxRegisters = 1;
            Reject([&] { Foreign->Validate(); }, "short foreign argument window accepted");
            Foreign->Constants[Id].EditFunction().MaxRegisters = 2;
            Foreign->Constants[Signature].Text = "incomplete";
            Reject([&] { Foreign->Validate(); }, "invalid foreign declaration accepted");
        }
        auto Old = Wire;
        Old[8] = 22;
        try
        {
            DeserializeProgram(Old);
            throw std::runtime_error("accepted v22 image");
        }
        catch (const std::invalid_argument& E)
        {
            Check(std::string_view(E.what()) == "unsupported bytecode format version", "incorrect v22 diagnostic");
        }
        auto Invalid = Compile("class Box<T>{var item:T;} def make(){return Box<number>();}");
        auto& Table = Invalid.Program->Types;
        auto Applied = std::ranges::find(Table, TypeKind::Apply, &TypeExpression::Kind);
        auto OriginalType = *Applied;
        Applied->Children.back() = UINT16_MAX;
        Reject([&] { SerializeProgram(Invalid); }, "bad type index accepted");
        Applied->Children.back() = static_cast<TypeId>(Applied - Table.begin());
        Reject([&] { Invalid.Program->Validate(); }, "recursive type graph accepted");
        *Applied = OriginalType;
        auto Fixed = DeserializeProgram(Wire);
        Vm FixedVm(Fixed.Program);
        Check(Fixed.Initialize(FixedVm).AsBool() && SerializeProgram(Fixed) == Wire,
              "little-endian instruction fixture");
        auto Extended = SerializeProgram(Compile("def f() { return 7 % 3; }"));
        Check(SerializeProgram(DeserializeProgram(Extended)) == Extended, "extended arithmetic bytecode round trip");
        auto Live = SerializeProgram(Compile(R"(
            def f() {
                return [1, select (0) { default: try { throw Error("x"); } catch (e) { out 2; } finally {} }];
            }
        )"));
        Check(SerializeProgram(DeserializeProgram(Live)) == Live, "handler live temporaries bytecode round trip");
        const auto Cached = SerializeProgram(Source, 4096, 42);
        auto BadRegions = Compile("def f(x:number):dynamic { try { return x + 1; } catch (e) { return e; } }");
        auto& F = BadRegions.Program->Constants[BadRegions.Functions.at("f")].EditFunction();
        auto Region = F.Handlers.at(0);
        for (auto Bad :
             {HandlerRegion{Region.Start, Region.End, Region.Start, Region.CatchLocal},
              HandlerRegion{Region.Start, Region.Start, Region.CatchPc, Region.CatchLocal},
              HandlerRegion{Region.Start, Region.End, Region.CatchPc, Region.CatchLocal, UINT16_MAX},
              HandlerRegion{Region.Start, Region.End, Region.CatchPc, static_cast<std::uint16_t>(F.LocalCount)}})
        {
            F.Handlers = {Bad};
            Reject([&] { BadRegions.Program->Validate(); }, "invalid exception region accepted");
        }
        F.Handlers = {Region, Region};
        Reject([&] { BadRegions.Program->Validate(); }, "duplicate exception region accepted");

        auto CachedProgram = DeserializeProgram(Cached, 4096, 42);
        Check(SerializeProgram(CachedProgram) == Bytes, "source size changed program identity");
        AttachSymbols(CachedProgram, SerializeSymbols(Source));
        Reject([&] { DeserializeProgram(Cached, 4096, 41); }, "wrong source size accepted");
        Reject([&] { DeserializeProgram(Bytes, 4096, 42); }, "cache without source size accepted");
        auto Loaded = DeserializeProgram(Bytes);
        Check(!Loaded.UsesQuickOperators && Loaded.Functions.contains("score"), "program metadata was lost");
        Vm Machine(Loaded.Program);
        Check(!Loaded.Initialize(Machine).IsError(), "loaded initializer failed");
        Check(Machine.Run(Loaded.Functions.at("score")).AsNumber() == 5, "loaded defaults or global binding changed");
        Check(Machine.Run(Loaded.Functions.at("score"), {Value::Number(8)}).AsNumber() == 10,
              "loaded function invocation changed");

        auto Exported = Compile("export var base = 2; export def score(x = 3) { return base + x; }");
        auto ExportBytes = SerializeProgram(Exported);
        auto ExportLoad = DeserializeProgram(ExportBytes);
        Check(ExportLoad.Exports.size() == 2 && ExportLoad.Exports[0] == "base" && ExportLoad.Exports[1] == "score" &&
                  SerializeProgram(ExportLoad) == ExportBytes,
              "export metadata did not round-trip deterministically");

        auto Repeated = Compile("var g = 1; def a() { g = g + byte(1); } def b() { g = g + byte(1); }");
        std::size_t Names = 0, BytesOfOne = 0, NumbersOfOne = 0;
        for (const auto& Item : Repeated.Program->Constants)
        {
            Names += Item.Type == Constant::Kind::String && Item.Text == "g";
            BytesOfOne += Item.Type == Constant::Kind::Byte && Item.ByteValue == 1;
            NumbersOfOne += Item.Type == Constant::Kind::Number && Item.Numeric == 1;
        }
        Check(Names == 1 && BytesOfOne == 1 && NumbersOfOne == 1, "typed constants must be shared across functions");
        auto Quick = DeserializeProgram(SerializeProgram(Compile(">hello")));
        Check(Quick.UsesQuickOperators, "quick operator requirement was lost");
        Vm QuickMachine(Quick.Program);
        std::string Captured;
        QuickMachine.RegisterNativeFunction("__quick_operator_right_angle_bucket",
                                            std::make_shared<CaptureCall>(Captured));
        (void)Quick.Initialize(QuickMachine);
        Check(Captured == "hello", "loaded quick operator did not reach host function");

        auto Corrupt = Bytes;
        Corrupt[0] ^= 1;
        Reject([&] { (void)DeserializeProgram(Corrupt); }, "bad magic accepted");
        Corrupt = Bytes;
        --Corrupt[8];
        Reject([&] { (void)DeserializeProgram(Corrupt); }, "unsupported format accepted");
        Corrupt = Bytes;
        Corrupt[10] = 7;
        Reject([&] { (void)DeserializeProgram(Corrupt); }, "unsupported ISA accepted");
        Corrupt = Bytes;
        Corrupt[12] ^= 1;
        Reject([&] { (void)DeserializeProgram(Corrupt); }, "bad length accepted");
        Corrupt = Bytes;
        Corrupt.pop_back();
        Reject([&] { (void)DeserializeProgram(Corrupt); }, "truncated artifact accepted");
        constexpr std::size_t FirstConstantTag = 16 + 8 + 4;
        Corrupt = Bytes;
        Corrupt[FirstConstantTag] = 255;
        Reject([&] { (void)DeserializeProgram(Corrupt); }, "invalid constant accepted");
        Reject([&] { (void)DeserializeProgram(Bytes, Bytes.size() - 1); }, "artifact size limit ignored");

        auto BrokenEntry = Source;
        BrokenEntry.Initializer = 999'999;
        Reject([&] { (void)SerializeProgram(BrokenEntry); }, "invalid initializer encoded");

        constexpr std::size_t FirstInstruction = FirstConstantTag + 1 + 6 * 4;
        Wire[FirstInstruction] = 255;
        Reject([&] { (void)DeserializeProgram(Wire); }, "invalid opcode accepted");

        std::cout << "Artifact tests passed\n";
        return 0;
    }
    catch (const std::exception& Failure)
    {
        std::cerr << "Artifact tests failed: " << Failure.what() << '\n';
        return 1;
    }
}
