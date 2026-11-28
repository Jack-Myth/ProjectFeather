#include <Feather/Runtime.hpp>

#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>

using namespace Feather;

namespace {
void Check(bool Good, const char* Message) {
    if (!Good) throw std::runtime_error(Message);
}
bool IsError(const Value& Input) {
    return Input.GetType() == ValueType::Object &&
           Input.AsObject()->GetObjectType() == ObjectType::Error;
}
std::uint32_t Function(std::shared_ptr<Module> Program, Builder Code,
                       std::uint32_t Parameters = 0) {
    auto Body = std::make_shared<FunctionPrototype>();
    Body->Code = std::move(Code).Finish();
    Body->ParameterCount = Parameters;
    Body->LocalCount = Parameters;
    Body->Defaults.resize(Parameters);
    return Program->AddFunction(Body);
}
class MemberNative final : public NativeObject {
public:
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    Value GetMember(const Value& Key) override {
        if (Key.GetType() == ValueType::String && Key.AsString() == "saved") return Saved;
        return NativeObject::GetMember(Key);
    }
    Value SetMember(const Value& Key, const Value& Input) override {
        if (Key.GetType() != ValueType::String || Key.AsString() != "saved")
            return NativeObject::SetMember(Key, Input);
        Saved = Input;
        return Input;
    }
private:
    Value Saved;
};
void MemberInstructions() {
    auto Program = std::make_shared<Module>();
    auto Key = Program->AddString("answer");
    auto Number = Program->AddNumber(42);
    Builder Code;
    Code.Emit(Op::NewObject); Code.EmitU32(Op::SetLocal, 0); Code.Emit(Op::Pop);
    Code.EmitU32(Op::GetLocal, 0); Code.EmitU32(Op::Const, Key);
    Code.EmitU32(Op::Const, Number); Code.Emit(Op::SetMember); Code.Emit(Op::Pop);
    Code.EmitU32(Op::GetLocal, 0); Code.EmitU32(Op::Const, Key);
    Code.Emit(Op::GetMember); Code.Emit(Op::Return);
    auto Body = std::make_shared<FunctionPrototype>();
    Body->Code = std::move(Code).Finish(); Body->LocalCount = 1;
    auto Id = Program->AddFunction(Body);
    Vm Machine(Program);
    Check(Machine.Run(Id).AsNumber() == 42, "ScriptObject member roundtrip");

    auto ObjectValue = Machine.CreateScriptObject();
    Check(ObjectValue->SetRaw(Value::Number(+0.0), Value::Number(7)).AsNumber() == 7,
          "write +0 key");
    Check(ObjectValue->GetRaw(Value::Number(-0.0))->AsNumber() == 7, "read -0 key");
    auto Nan = Value::Number(std::numeric_limits<double>::quiet_NaN());
    Check(IsError(ObjectValue->SetRaw(Nan, Value::Number(1))), "NaN write Error");
    Check(!ObjectValue->GetRaw(Nan), "NaN not stored");
    ObjectValue->SetRaw(Value::String("present"), Value{});
    Check(ObjectValue->GetRaw(Value::String("present")).has_value(), "null is present member");
}
void NativeAndErrorMembers() {
    auto Program = std::make_shared<Module>();
    auto Key = Program->AddString("saved");
    auto ValueId = Program->AddNumber(5);
    Builder Code;
    Code.EmitU32(Op::GetLocal, 0); Code.EmitU32(Op::Const, Key);
    Code.EmitU32(Op::Const, ValueId); Code.Emit(Op::SetMember); Code.Emit(Op::Pop);
    Code.EmitU32(Op::GetLocal, 0); Code.EmitU32(Op::Const, Key);
    Code.Emit(Op::GetMember); Code.Emit(Op::Return);
    auto Id = Function(Program, std::move(Code), 1);
    Vm Machine(Program);
    auto Host = std::make_shared<MemberNative>();
    Check(Machine.Run(Id, {Value::FromObject(Host)}).AsNumber() == 5,
          "NativeObject get/set_member");
    Check(IsError(Host->SetMember(Value::String("other"), Value::Number(6))),
          "NativeObject write failure");

    Builder Message;
    Message.EmitU32(Op::GetLocal, 0);
    Message.EmitU32(Op::Const, Program->AddString("message"));
    Message.Emit(Op::GetMember); Message.Emit(Op::Return);
    auto MessageId = Function(Program, std::move(Message), 1);
    Vm Messages(Program);
    Check(Messages.Run(MessageId, {Value::FromObject(std::make_shared<ErrorObject>("oops"))}).AsString() == "oops",
          "Error.message member");
}
void ShapeAndDictionaryFallback() {
    auto Program = std::make_shared<Module>();
    auto KeyA = Program->AddString("a");
    auto KeyB = Program->AddString("b");
    Builder ReadA;
    ReadA.EmitU32(Op::GetLocal, 0);
    ReadA.EmitU32(Op::GetField, KeyA);
    ReadA.Emit(Op::Return);
    auto ReadAId = Function(Program, std::move(ReadA), 1);

    Builder WriteA;
    WriteA.EmitU32(Op::GetLocal, 0);
    WriteA.EmitU32(Op::GetField, KeyA);
    WriteA.Emit(Op::Pop);
    WriteA.EmitU32(Op::GetLocal, 0);
    WriteA.EmitU32(Op::Const, KeyA);
    WriteA.EmitU32(Op::GetLocal, 1);
    WriteA.Emit(Op::SetMember);
    WriteA.Emit(Op::Return);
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
    for (int I = 0; I < 80; ++I) {
        Large->SetRaw(Value::String("f" + std::to_string(I)), Value::Number(I));
    }
    Large->SetRaw(Value::String("a"), Value::Number(99));
    Check(Machine.Run(ReadAId, {Value::FromScript(Large)}).AsNumber() == 99, "dictionary fallback read");
    Check(Machine.Run(WriteAId, {Value::FromScript(Large), Value::Number(100)}).AsNumber() == 100,
          "dictionary fallback write");
    Check(Large->GetRaw(Value::String("f79"))->AsNumber() == 79, "dictionary mode retained all fields");
    Check(Large->GetRaw(Value::String("a"))->AsNumber() == 100, "dictionary mode updated field");
    (void)KeyB;
}
} // namespace

int main() {
    try {
        MemberInstructions(); NativeAndErrorMembers(); ShapeAndDictionaryFallback();
        std::cout << "M2 tests passed\n";
        return 0;
    } catch (const std::exception& Failure) {
        std::cerr << "M2 tests failed: " << Failure.what() << '\n';
        return 1;
    }
}
