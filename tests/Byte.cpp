#include <Feather/Compiler.h>
#include <Feather/NativeClass.h>
#include <Feather/ByteBuffer.h>
#include "../modules/stdio/StdIo.h"

#include <cmath>
#include <filesystem>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>

using namespace Feather;

namespace
{
void Check(bool Good, const char* Message)
{
    if (!Good)
        throw std::runtime_error(Message);
}

template <class Action> void Reject(Action Run, const char* Message)
{
    try
    {
        Run();
    }
    catch (const std::exception&)
    {
        return;
    }
    throw std::runtime_error(Message);
}

Value Evaluate(const std::string& Expression)
{
    auto Program = Compile("def main() { return " + Expression + "; }");
    Vm Machine(Program.Program);
    Program.Initialize(Machine);
    return Machine.Run(Program.Functions.at("main"));
}

Value Call(Value Object, const char* Name, std::vector<Value> Arguments = {})
{
    if (auto* Type = Object.AsNativeObject()->GetInstanceClass(); Type && Type->HasMethod(Name))
    {
        Arguments.insert(Arguments.begin(), Object);
        return Type->FindMethod(Name).AsNativeObject()->Call(Arguments);
    }
    auto Method = dynamic_cast<NativeObject*>(Object.AsObject())->GetMember(Value::String(Name));
    return dynamic_cast<NativeObject*>(Method.AsObject())->Call(Arguments);
}

Value Member(Value Object, const char* Name)
{
    return dynamic_cast<NativeObject*>(Object.AsObject())->GetMember(Value::String(Name));
}

void TestWritableBuffer()
{
    auto Source = Compile(R"(
        def main(): string {
            var b = ByteBuffer(5);
            b.Fill(byte(65));
            b.Set(1, 66);
            b.Set(2, byte(67));
            b.CopyFrom(b, 1, 0, 4);
            var slice = b.Slice(1);
            b.CopyFrom(b, 0, 1, 4);
            b.Fill(0, 2, -1);
            return slice.ToString();
        }
    )");
    auto Bytecode = DeserializeProgram(SerializeProgram(Source));
    for (auto* Entry : {&Source, &Bytecode})
    {
        Vm M(Entry->Program);
        Entry->Initialize(M);
        Check(M.Run(Entry->Functions.at("main")).AsString() == "ABCA", "overlap and independent slice");
    }
    Vm M(Source.Program);
    auto Buffer = ByteBufferLibrary(M).Create(std::string(24, 0));
    auto* View = dynamic_cast<ByteBufferView*>(Buffer.AsObject());
    View->PointerFields = std::make_unique<ByteBufferView::RetainedFields>();
    View->PointerFields->emplace(0, Value::String("first owner"));
    View->PointerFields->emplace(12, Value::String("second owner"));
    auto N = Value::Number;
    Check(Call(Buffer, "Set", {N(1), N(256)}).IsError(), "byte overflow");
    Check(Call(Buffer, "Fill", {N(1), N(0), N(-2)}).IsError(), "negative length");
    Check(Call(Buffer, "Set", {N(1), N(0.5)}).IsError(), "fractional byte");
    Check(Call(Buffer, "Set", {N(24), N(0)}).IsError(), "past end");
    Check(Call(Buffer, "Fill", {Value::Bool(true)}).IsError(), "invalid fill type");
    Check(Call(Buffer, "Slice", {N(0.5)}).IsError(), "fractional offset");
    Check(Call(Buffer, "Slice", {N(23), N(2)}).IsError(), "slice overflow");
    Check(Call(Buffer, "CopyFrom", {Buffer, N(1)}).IsError(), "destination overflow");
    Check(Call(Buffer, "CopyFrom", {Buffer, N(0), N(25)}).IsError(), "source overflow");
    Check(Call(Buffer, "CopyFrom", {N(1)}).IsError(), "invalid source");
    Check(!Call(Buffer, "Fill", {N(255), N(1), N(0)}).IsError(), "empty fill");
    Check(View->PointerFields->size() == 2, "failed or empty writes released pointer fields");
    Check(!Call(Buffer, "Set", {N(1), N(254)}).IsError(), "valid byte");
    Check(View->PointerFields->size() == 1 && View->PointerFields->contains(12), "partial pointer overwrite");
    Check(Call(Buffer, "Get", {N(1)}).AsByte() == 254, "unsigned read after write");
    Check(!Call(Buffer, "CopyFrom", {Buffer, N(12), N(1), N(1)}).IsError(), "copy into pointer");
    Check(!View->PointerFields, "copied byte left stale pointer owner");
    auto Empty = Call(Buffer, "Slice", {N(24), N(-1)});
    Check(ByteBufferData(Empty) && ByteBufferData(Empty)->empty(), "empty end slice");
    Check(Member(Buffer, "ReadInt16").IsError(), "unexpected typed read");
    Reject([] { Compile("def f() { ByteBuffer(2).WriteInt16(0, 1); }"); }, "unexpected typed write");
    Reject([] { Compile("def f() { ByteBuffer(1).Set(0, true); }"); }, "invalid static byte type");
}

void TestOrderedComparisons()
{
    struct Operator
    {
        std::string Token;
        bool Less, Equal, Greater;
    };

    for (const Operator& Op : {Operator{"<", true, false, false},
                               {"<=", true, true, false},
                               {">", false, false, true},
                               {">=", false, true, true}})
    {
        const auto& T = Op.Token;
        auto Source = Compile("enum E { High = 7, Low = -2, Alias = -2 } "
                              "var trace = 0; "
                              "def mark(n: number): number { trace = trace * 10 + n; return n; } "
                              "def order() { if (mark(1) " +
                              T +
                              " mark(2)) { return trace; } return trace; } "
                              "def cmp(a: number, b: number): bool { return a " +
                              T +
                              " b; } "
                              "def branch(a: number, b: number): bool { if (a " +
                              T +
                              " b) { return true; } return false; } "
                              "def enums(a: E, b: E): bool { return a " +
                              T +
                              " b; } "
                              "def low() { return enums(E.Low, E.High); } "
                              "def high() { return enums(E.High, E.Low); } "
                              "def alias() { return enums(E.Alias, E.Low); }");
        auto Bytes = SerializeProgram(Source);
        auto Loaded = DeserializeProgram(Bytes);
        Check(SerializeProgram(Loaded) == Bytes, "ordered comparison round-trip");
        Vm Machine(Loaded.Program);
        Loaded.Initialize(Machine);
        auto Run = [&](const char* Name)
        {
            return Machine.Run(Loaded.Functions.at(Name));
        };
        Check(Run("order").AsNumber() == 12, "comparison operand evaluation order");
        Check(Run("low").AsBool() == Op.Less && Run("high").AsBool() == Op.Greater && Run("alias").AsBool() == Op.Equal,
              "enum ordering");
        double NaN = std::numeric_limits<double>::quiet_NaN();
        for (auto Name : {"cmp", "branch"})
        {
            auto Compare = [&](double A, double B)
            {
                return Machine.Run(Loaded.Functions.at(Name), {Value::Number(A), Value::Number(B)}).AsBool();
            };
            Check(Compare(0.0, -0.0) == Op.Equal && Compare(-0.0, 0.0) == Op.Equal, "signed zero ordering");
            const auto Inf = std::numeric_limits<double>::infinity();
            Check(Compare(-Inf, Inf) == Op.Less && Compare(Inf, -Inf) == Op.Greater && Compare(Inf, Inf) == Op.Equal &&
                      Compare(-Inf, -Inf) == Op.Equal && Compare(0, Inf) == Op.Less && Compare(0, -Inf) == Op.Greater,
                  "infinity ordering");
            Check(!Compare(NaN, 1) && !Compare(1, NaN) && !Compare(NaN, NaN), "NaN ordering");
        }
        Check(Evaluate("byte(254) " + T + " 254.5").AsBool() == Op.Less &&
                  Evaluate("254.5 " + T + " byte(254)").AsBool() == Op.Greater &&
                  Evaluate("byte(255) " + T + " byte(255)").AsBool() == Op.Equal,
              "byte ordering");
        for (const std::string Bad : {"false", "null", "object()", "\"1\""})
        {
            Check(Evaluate(Bad + T + "1").IsError() && Evaluate("1" + T + Bad).IsError(), "invalid ordering");
        }
        for (const std::string Other : {"F.A", "1", "byte(1)"})
        {
            const std::string Prefix = "enum E { A } enum F { A } var x = ";
            Reject([&] { Compile(Prefix + "E.A" + T + Other + ";"); }, "invalid enum comparison accepted");
            Reject([&] { Compile(Prefix + Other + T + "E.A;"); }, "invalid reversed enum comparison accepted");
        }
    }
    for (const std::string Token : {"==", "!="})
    {
        for (const std::string Other : {"F.A", "0", "byte(0)"})
        {
            const std::string Prefix = "enum E { A } enum F { A } var result = ";
            Reject([&] { Compile(Prefix + "E.A" + Token + Other + ";"); }, "invalid enum equality");
            Reject([&] { Compile(Prefix + Other + Token + "E.A;"); }, "invalid reversed enum equality");
        }
    }
    Check(Evaluate("1 + 2 >= 3 == true").AsBool(), "comparison precedence");
    Check(Evaluate("1 < 2 <= 3").IsError(), "comparison associativity");
}
} // namespace

int RunByteTests(int Argc, char** Argv)
{
    try
    {
        TestOrderedComparisons();
        TestWritableBuffer();
        static_assert(sizeof(std::uint8_t) == 1);
        for (unsigned I = 0; I < 256; ++I)
        {
            auto Original = Value::Byte(I);
            auto Copy = Original;
            Value Moved(std::move(Copy));
            Copy = Value::String("replace");
            Copy = Moved;
            Check(Copy.GetType() == ValueType::Byte && Copy.AsByte() == I && Copy.AsNumber() == I &&
                      Copy.IsTruthy() == (I != 0),
                  "byte value/copy/truth");
        }
        for (double Bad :
             {-1.0, 256.0, 0.5, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()})
            Reject([&] { (void)Value::Byte(Bad); }, "invalid native byte accepted");
        Reject([] { (void)Value::Number(1).AsByte(); }, "AsByte accepted number");
        Check(Evaluate("ByteBuffer(3).Get(2)").AsByte() == 0, "new buffer was not zero filled");
        Check(Evaluate("ByteBuffer(0).Length").AsNumber() == 0, "empty buffer length");
        Check(Evaluate("ByteBuffer(-1)").IsError(), "negative buffer length accepted");
        Check(Evaluate("ByteBuffer(2) is ByteBuffer").AsBool(), "buffer identity");
        Check(Evaluate("byte(0)").AsByte() == 0, "zero conversion");
        Check(Evaluate("byte(255)").AsByte() == 255, "255 conversion");
        Check(Evaluate("byte(byte(128))").AsByte() == 128, "idempotent conversion");
        for (const auto* Bad : {"-1", "256", "1.5", "1 / 0", "0 / 0", "null", "true", "\"1\"", "object()"})
            Check(Evaluate(std::string("byte(") + Bad + ")").IsError(), "invalid conversion accepted");
        for (const auto* Bad : {"byte()", "byte(1, 2)", "byte(1", "byte"})
            Reject([&] { (void)Evaluate(Bad); }, "invalid byte syntax accepted");
        Reject([] { (void)Compile("def f(x = byte(256)) {}"); }, "invalid default accepted");
        Reject([] { (void)Compile("def f(x = byte(1.5)) {}"); }, "fractional default accepted");
        Reject([] { (void)Compile("def f(x = byte(true)) {}"); }, "non-numeric default accepted");
        for (const auto& [Expression, Expected] :
             std::vector<std::pair<std::string, double>>{{"byte(255) + byte(1)", 256},
                                                         {"byte(0) - byte(1)", -1},
                                                         {"byte(255) * 2", 510},
                                                         {"2 + byte(255)", 257},
                                                         {"byte(3) / byte(2)", 1.5},
                                                         {"-byte(255)", -255}})
        {
            auto Result = Evaluate(Expression);
            Check(Result.GetType() == ValueType::Number && Result.AsNumber() == Expected,
                  "arithmetic must promote to number");
        }
        Check(Evaluate("byte(255) == 255").AsBool(), "mixed numeric equality");
        Check(Evaluate("byte(1) != true").AsBool(), "bool is not numeric");
        Check(Evaluate("byte(1) < 2").AsBool(), "mixed numeric ordering");
        Check(Evaluate("byte(256 - 1)").AsByte() == 255, "computed conversion");
        Check(Evaluate("byte(byte(255) + 1)").IsError(), "overflow was silently wrapped");
        Check(std::isinf(Evaluate("byte(1) / byte(0)").AsNumber()), "division semantics changed");

        auto Program = Compile(R"(
            var global = byte(255);
            def pass(x = byte(128)) { return x; }
            def main() {
                var a = object();
                a[byte(0)] = global;
                a.field = pass();
                a[1] = pass(a[0] as byte);
                return pass(a[byte(1)] as byte);
            }
        )");
        // A host-created byte constant must use one payload byte, too.
        Program.Program->AddByte(42);
        auto Bytes = SerializeProgram(Program);
        auto Loaded = DeserializeProgram(Bytes);
        Check(Bytes == SerializeProgram(Loaded), "byte artifact round-trip");
        auto Symbols = SerializeSymbols(Program);
        AttachSymbols(Loaded, Symbols);
        Vm Machine(Loaded.Program);
        Loaded.Initialize(Machine);
        Check(Machine.Run(Loaded.Functions.at("main")).AsByte() == 255, "assignment/field/index/call");
        Check(Machine.Run(Loaded.Functions.at("pass")).AsByte() == 128, "byte default round-trip");
        auto Compact = Compile("def f(x: dynamic = byte(1)): dynamic { return x; }");
        auto Wide = Compile("def f(x: dynamic = 1): dynamic { return x; }");
        Check(SerializeProgram(Wide).size() == SerializeProgram(Compact).size() + 7,
              "serialized byte default is not one byte");
        auto NumberConstant = Compile("");
        NumberConstant.Program->AddNumber(1);
        auto ByteConstant = Compile("");
        ByteConstant.Program->AddByte(1);
        Check(SerializeProgram(NumberConstant).size() == SerializeProgram(ByteConstant).size() + 7,
              "serialized byte constant is not one byte");
        auto Truncated = SerializeProgram(ByteConstant);
        Truncated.resize(Truncated.size() - 1);
        Reject([&] { (void)DeserializeProgram(Truncated); }, "truncated byte artifact accepted");
        auto Old = Bytes;
        Old[8] = 3;
        Reject([&] { (void)DeserializeProgram(Old); }, "old bytecode version accepted");
        auto Broken = Compile("def main() { return byte(1); }");
        auto& Body = Broken.Program->Constants[Broken.Functions.at("main")].EditFunction();
        Body.Code[0] = {Op::ToByte, 0, 0, {{static_cast<std::uint16_t>(Body.MaxRegisters), 0}}};
        Reject([&] { Broken.Program->Validate(); }, "invalid ToByte source accepted");

        auto Path = std::filesystem::path(Argv[1]);
        std::filesystem::create_directories(Path.parent_path());
        std::istringstream Input;
        std::ostringstream Output;
        {
            auto IoProgram = Compile("");
            Vm IoMachine(IoProgram.Program);
            auto Library = std::make_unique<StdIoLibrary>(IoMachine, Input, Output);
            auto IO = Member(Library->GetModule(), "IO");
            auto File = Call(IO, "OpenFile", {Value::String(Path.string()), Value::String("w+")});
            Check(!File.IsError(), "open byte test file");
            for (unsigned I = 0; I < 256; ++I)
                Check(Call(File, "WriteByte", {Value::Byte(I)}).AsNumber() == 1, "single byte write");
            Check(Call(File, "Tell").AsNumber() == 256, "bytes must occupy exactly 256 bytes");
            Check(!Call(File, "Seek", {Value::Byte(0), Value::String("start")}).IsError(), "byte offset");
            auto Buffer = Call(File, "Read", {Value::Number(256)});
            Check(Member(Buffer, "Length").AsNumber() == 256, "packed buffer length");
            for (unsigned I = 0; I < 256; ++I)
                Check(Call(Buffer, "Get", {Value::Byte(I)}).AsByte() == I, "buffer unsigned byte");
            Check(Call(Buffer, "Get", {Value::Number(256)}).IsError(), "out-of-range buffer index");
            Check(Call(Buffer, "ToString").IsError(), "invalid UTF-8 bytes accepted as string");
            Check(!Call(File, "Close").IsError(), "close byte test file");
            Check(!Call(Member(Library->GetModule(), "Console"), "PrintLine", {Value::Byte(255)}).IsError(),
                  "print byte");
        }
        Check(Output.str() == "255\n", "byte printed as character");
        std::filesystem::remove(Path);
        std::cout << "Byte tests passed\n";
        return 0;
    }
    catch (const std::exception& Failure)
    {
        std::cerr << Failure.what() << '\n';
        return 1;
    }
}
