#include <Feather/Runtime.h>

#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>

using namespace Feather;

namespace
{
void Check(bool Good, const char* Message)
{
    if (!Good)
        throw std::runtime_error(Message);
}

bool IsError(const Value& Input)
{
    return Input.GetType() == ValueType::Object && Input.AsObject()->GetObjectType() == ObjectType::Error;
}

std::uint32_t Function(std::shared_ptr<Module> Program, Builder Code, std::uint32_t Parameters = 0)
{
    auto Body = std::make_shared<FunctionPrototype>();
    Body->ReturnType = "dynamic";
    Body->Code = std::move(Code).Finish();
    Body->ParameterCount = Parameters;
    Body->ParameterTypes.assign(Parameters, "dynamic");
    Body->LocalCount = Parameters;
    Body->MaxRegisters = 3;
    Body->Defaults.resize(Parameters);
    return Program->AddFunction(Body);
}

class MemberNative final : public NativeObject
{
public:
    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    Value GetMember(const Value& Key) override
    {
        if (Key.GetType() == ValueType::String && Key.AsString() == "saved")
            return Saved;
        return NativeObject::GetMember(Key);
    }

    Value SetMember(const Value& Key, const Value& Input) override
    {
        if (Key.GetType() != ValueType::String || Key.AsString() != "saved")
            return NativeObject::SetMember(Key, Input);
        Saved = Input;
        return Input;
    }

private:
    Value Saved;
};

void MemberInstructions()
{
    auto Program = std::make_shared<Module>();
    auto Key = Program->AddString("answer");
    auto Number = Program->AddNumber(42);
    Builder Code;
    Code.ABC(Op::NewObject, 0);
    Code.ABx(Op::LoadConst, 1, Key);
    Code.ABx(Op::LoadConst, 2, Number);
    Code.ABC(Op::SetIndex, 2, 0, 1);
    Code.ABC(Op::GetIndex, 1, 0, 1);
    Code.ABC(Op::Return, 1);
    auto Body = std::make_shared<FunctionPrototype>();
    Body->ReturnType = "number";
    Body->Code = std::move(Code).Finish();
    Body->LocalCount = 1;
    Body->MaxRegisters = 3;
    auto Id = Program->AddFunction(Body);
    Vm Machine(Program);
    Check(Machine.Run(Id).AsNumber() == 42, "ScriptObject member roundtrip");

    auto ObjectValue = Machine.CreateScriptObject();
    Check(ObjectValue->SetRaw(Value::Number(+0.0), Value::Number(7)).AsNumber() == 7, "write +0 key");
    Check(ObjectValue->GetRaw(Value::Number(-0.0))->AsNumber() == 7, "read -0 key");
    auto Nan = Value::Number(std::numeric_limits<double>::quiet_NaN());
    Check(IsError(ObjectValue->SetRaw(Nan, Value::Number(1))), "NaN write Error");
    Check(!ObjectValue->GetRaw(Nan), "NaN not stored");
    ObjectValue->SetRaw(Value::String("present"), Value{});
    Check(ObjectValue->GetRaw(Value::String("present")).has_value(), "null is present member");
}

void FlatDictionary()
{
    auto Program = std::make_shared<Module>();
    Builder Code;
    Code.ABC(Op::LoadNull, 0);
    Code.ABC(Op::Return, 0);
    auto Idle = Function(Program, std::move(Code), 0);
    Vm Machine(Program);
    auto Root = Machine.AddToRoot(Value::FromScript(Machine.CreateScriptObject()));
    auto* Dict = Root.Get().AsScriptObject();

    // These keys start at the last bucket of every capacity through 256, forcing wraparound.
    std::vector<std::string> Keys;
    for (unsigned N = 0; Keys.size() < 180; ++N)
    {
        auto Text = std::string(80, 'k') + std::to_string(N);
        if ((std::hash<std::string_view>{}(Text) & 255) != 255)
            continue;
        auto Index = Value::Number(static_cast<double>(Keys.size()));
        if (Keys.size() % 2)
            Dict->SetRaw(Value::String(Text), Index);
        else
            Dict->SetRawString(Text, Index);
        Keys.push_back(std::move(Text));
    }
    bool Rejected = false;
    try
    {
        Dict->SetRawString(std::string(1, char(0xff)), Value{});
    }
    catch (const std::invalid_argument&)
    {
        Rejected = true;
    }
    Check(Rejected, "invalid UTF-8 field name accepted");
    for (int I = 0; I < 600; ++I)
        Dict->SetRaw(Value::Number(I), Value::Number(I));
    Dict->SetRaw(Value::Number(-0.0), Value{});
    Dict->SetRaw(Value::Byte(7), Value::String("seven"));
    const auto Nan = Value::Number(std::numeric_limits<double>::quiet_NaN());
    Check(IsError(Dict->SetRaw(Nan, Value{})) && !Dict->GetRaw(Nan), "dictionary accepted NaN");
    Machine.CollectGarbage(); // Promote the owner and sweep the long, non-interned key boxes.
    auto* Child = Machine.CreateScriptObject();
    Child->SetRaw(Value::String("value"), Value::String(std::string(90, 'v')));
    Dict->SetRaw(Value::String(Keys.back()), Value::FromScript(Child));
    const auto Before = Machine.GetGcStatistics();
    while (Machine.GetScriptObjectCount() < Before.NextCollectionObjectCount)
        Machine.CreateScriptObject();
    Machine.Run(Idle);
    Check(Machine.GetGcStatistics().MinorCollectionCount > Before.MinorCollectionCount, "expected minor GC");
    Machine.CollectGarbage();
    auto Verify = [&](ScriptObject* Object)
    {
        Check(Object->GetOwnEntries().size() == Keys.size() + 600, "dictionary size after overwrites");
        for (size_t I = 0; I + 1 < Keys.size(); ++I)
            Check(Object->GetRaw(Value::String(Keys[I])).value().AsNumber() == I, "collision chain lookup");
        auto Child = Object->GetRaw(Value::String(Keys.back())).value().AsScriptObject();
        Check(Child->GetRaw(Value::String("value")).value().AsString() == std::string(90, 'v'), "lost young child");
        Check(Object->GetRaw(Value::Number(+0.0)).value().GetType() == ValueType::Null &&
                  !Object->GetRaw(Value::String("absent")),
              "stored null vs absent key");
        Check(Object->GetRaw(Value::Number(7)).value().AsString() == "seven", "byte/number overwrite");
    };
    Verify(Dict);
    Vm Target(Program);
    auto Copy = Target.AddToRoot(Target.DeserializeArguments(Machine.SerializeArguments(std::array{Root.Get()})).at(0));
    Target.CollectGarbage();
    Verify(Copy.Get().AsScriptObject());
}

void NativeAndErrorMembers()
{
    auto Program = std::make_shared<Module>();
    auto Key = Program->AddString("saved");
    auto ValueId = Program->AddNumber(5);
    Builder Code;
    Code.ABx(Op::LoadConst, 1, ValueId);
    Code.ABC(Op::SetField, 1, 0, Key);
    Code.ABC(Op::GetField, 1, 0, Key);
    Code.ABC(Op::Return, 1);
    auto Id = Function(Program, std::move(Code), 1);
    Vm Machine(Program);
    auto Host = std::make_shared<MemberNative>();
    Check(Machine.Run(Id, {Value::FromObject(Host)}).AsNumber() == 5, "NativeObject get/set_member");
    Check(IsError(Host->SetMember(Value::String("other"), Value::Number(6))), "NativeObject write failure");

    Builder Message;
    Message.ABC(Op::GetField, 1, 0, Program->AddString("message"));
    Message.ABC(Op::Return, 1);
    auto MessageId = Function(Program, std::move(Message), 1);
    Vm Messages(Program);
    Check(Messages.Run(MessageId, {Value::FromObject(std::make_shared<ErrorObject>("oops"))}).AsString() == "oops",
          "Error.message member");
}

void ShapeAndDictionaryFallback()
{
    auto Program = std::make_shared<Module>();
    auto KeyA = Program->AddString("a");
    auto KeyB = Program->AddString("b");
    Builder ReadA;
    ReadA.ABC(Op::GetField, 2, 0, KeyA);
    ReadA.ABC(Op::Return, 2);
    auto ReadAId = Function(Program, std::move(ReadA), 1);

    Builder WriteA;
    WriteA.ABC(Op::SetField, 1, 0, KeyA);
    WriteA.ABC(Op::Return, 1);
    auto WriteAId = Function(Program, std::move(WriteA), 2);

    Vm Machine(Program);
    auto* First = Machine.CreateScriptObject();
    First->SetRaw(Value::String("a"), Value::Number(10));
    First->SetRaw(Value::String("b"), Value::Number(20));

    // Different insertion order produces a distinct shape at the same PC.
    auto* Second = Machine.CreateScriptObject();
    Second->SetRaw(Value::String("b"), Value::Number(30));
    Second->SetRaw(Value::String("a"), Value::Number(40));

    Check(Machine.Run(ReadAId, {Value::FromScript(First)}).AsNumber() == 10, "IC read first shape");
    Check(Machine.Run(ReadAId, {Value::FromScript(First)}).AsNumber() == 10, "IC hit first shape");
    Check(Machine.Run(ReadAId, {Value::FromScript(Second)}).AsNumber() == 40, "IC miss to second shape");
    Check(Machine.Run(WriteAId, {Value::FromScript(First), Value::Number(11)}).AsNumber() == 11,
          "IC write first shape");
    Check(Machine.Run(WriteAId, {Value::FromScript(Second), Value::Number(41)}).AsNumber() == 41,
          "IC write second shape");
    Check(First->GetRaw(Value::String("a"))->AsNumber() == 11, "first shape updated");
    Check(Second->GetRaw(Value::String("a"))->AsNumber() == 41, "second shape updated");

    // Exceed MaxFields (64) to trigger dictionary mode fallback.
    auto* Large = Machine.CreateScriptObject();
    for (int I = 0; I < 80; ++I)
    {
        Large->SetRaw(Value::String("f" + std::to_string(I)), Value::Number(I));
    }
    Large->SetRaw(Value::String("a"), Value::Number(99));
    Check(Machine.Run(ReadAId, {Value::FromScript(Large)}).AsNumber() == 99, "dictionary fallback read");
    Check(Machine.Run(WriteAId, {Value::FromScript(Large), Value::Number(100)}).AsNumber() == 100,
          "dictionary fallback write");
    Check(Large->GetRaw(Value::String("f79"))->AsNumber() == 79, "dictionary mode retained all fields");
    Check(Large->GetRaw(Value::String("a"))->AsNumber() == 100, "dictionary mode updated field");
    for (auto* Object : {First, Large})
    {
        Object->SetRaw(Value::Byte(7), Value::String("original"));
        auto Entries = Object->GetOwnEntries();
        Check(Entries.size() == (Object == First ? 3 : 82), "own entry count");
        Object->SetRaw(Value::Number(7), Value::String("updated"));
        bool SawNumber = false;
        for (const auto& [Key, Field] : Entries)
        {
            if (Key.GetType() == ValueType::Number)
            {
                SawNumber = Key.AsNumber() == 7 && Field.AsString() == "original";
            }
            else
            {
                Check(Object->GetRaw(Key)->Equals(Field), "snapshot string key/value mismatch");
            }
        }
        Check(SawNumber, "numeric key or snapshot value lost");
    }
    (void)KeyB;
}
} // namespace

int RunM2Tests(int, char**)
{
    try
    {
        MemberInstructions();
        FlatDictionary();
        NativeAndErrorMembers();
        ShapeAndDictionaryFallback();
        std::cout << "M2 tests passed\n";
        return 0;
    }
    catch (const std::exception& Failure)
    {
        std::cerr << "M2 tests failed: " << Failure.what() << '\n';
        return 1;
    }
}
