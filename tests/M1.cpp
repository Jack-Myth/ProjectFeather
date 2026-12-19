#include <Feather/Runtime.h>

#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>

using namespace Feather;

namespace
{
void Check(bool Condition, const char* Message)
{
    if (!Condition)
        throw std::runtime_error(Message);
}

template <class Action> void Reject(Action Run, const char* Message)
{
    try
    {
        Run();
    }
    catch (const std::invalid_argument&)
    {
        return;
    }
    throw std::runtime_error(Message);
}

std::uint32_t Function(std::shared_ptr<Module> Program, Builder Code, std::uint32_t Parameters = 0,
                       std::uint32_t Locals = 0, std::vector<std::optional<Value>> Defaults = {})
{
    auto Body = std::make_shared<FunctionPrototype>();
    Body->ReturnType = "dynamic";
    Body->Code = std::move(Code).Finish();
    Body->ParameterCount = Parameters;
    Body->ParameterTypes.assign(Parameters, "dynamic");
    Body->LocalCount = Locals;
    Body->MaxRegisters = std::max(Locals, 4u);
    Body->Defaults = std::move(Defaults);
    if (Body->Defaults.empty())
        Body->Defaults.resize(Parameters);
    return Program->AddFunction(Body);
}

void ValueOwnership()
{
    Vm Machine(std::make_shared<Module>());
    auto Script = Value::FromScript(Machine.CreateScriptObject());
    for (const auto& Original : {Value{}, Value::Number(4), Value::Bool(true), Value::Byte(5), Value::String("sample"),
                                 Script, Value::Error("raised")})
    {
        Value Copy = Original;
        Value Moved = std::move(Copy);
        Check(Copy.GetType() == ValueType::Null && !Copy.IsError(), "move construction left a live source");
        Copy = Value::String("replace");
        Copy = std::move(Moved);
        Check(Moved.GetType() == ValueType::Null && !Moved.IsError(), "move assignment left a live source");
        Check(Copy.Equals(Original) && Copy.IsError() == Original.IsError() &&
                  Copy.IsScriptObject() == Original.IsScriptObject(),
              "copy or move changed value ownership");
    }
}

void ArithmeticAndErrors()
{
    auto Program = std::make_shared<Module>();
    auto Two = Program->AddNumber(2);
    auto Three = Program->AddNumber(3);
    Builder Sum;
    Sum.ABx(Op::LoadConst, 0, Two);
    Sum.ABx(Op::LoadConst, 1, Three);
    Sum.ABC(Op::Add, 0, 0, 1);
    Sum.ABC(Op::Return, 0);
    auto SumId = Function(Program, std::move(Sum));
    Builder Bad;
    Bad.ABC(Op::LoadBool, 0, 1);
    Bad.ABx(Op::LoadConst, 1, Two);
    Bad.ABC(Op::Add, 0, 0, 1);
    Bad.ABC(Op::Return, 0);
    auto BadId = Function(Program, std::move(Bad));
    Builder Divide;
    Divide.ABx(Op::LoadConst, 0, Two);
    Divide.ABx(Op::LoadConst, 1, Program->AddNumber(0));
    Divide.ABC(Op::Div, 0, 0, 1);
    Divide.ABC(Op::Return, 0);
    auto DivideId = Function(Program, std::move(Divide));
    Vm Machine(Program);
    Check(Machine.Run(SumId).AsNumber() == 5, "numeric Add");
    auto Result = Machine.Run(BadId);
    Check(Result.GetType() == ValueType::Object && Result.AsObject()->GetObjectType() == ObjectType::Error,
          "invalid operands return Error");
    Check(std::isinf(Machine.Run(DivideId).AsNumber()), "division by zero is infinity");
    Check(Value::Number(std::numeric_limits<double>::quiet_NaN()).IsTruthy(), "NaN truthiness");
    Check(!Value::Number(-0.0).IsTruthy(), "negative zero truthiness");
    Check(!Value::String("").IsTruthy(), "empty string truthiness");
    Reject([] { Value::String(std::string(1, static_cast<char>(0xFF))); }, "invalid UTF-8 accepted");

    auto More = std::make_shared<Module>();
    auto Nan = More->AddNumber(std::numeric_limits<double>::quiet_NaN());
    auto A = More->AddString("a"), B = More->AddString("b");
    Builder NanEqual;
    NanEqual.ABx(Op::LoadConst, 0, Nan);
    NanEqual.ABx(Op::LoadConst, 1, Nan);
    NanEqual.ABC(Op::Equal, 0, 0, 1);
    NanEqual.ABC(Op::Return, 0);
    auto NanId = Function(More, std::move(NanEqual));
    Builder Concat;
    Concat.ABx(Op::LoadConst, 0, A);
    Concat.ABx(Op::LoadConst, 1, B);
    Concat.ABC(Op::Add, 0, 0, 1);
    Concat.ABC(Op::Return, 0);
    auto ConcatId = Function(More, std::move(Concat));
    Builder NotCallable;
    NotCallable.ABx(Op::LoadConst, 0, A);
    NotCallable.ABC(Op::Call, 0, 0, 0);
    NotCallable.ABC(Op::Return, 0);
    auto NotCallableId = Function(More, std::move(NotCallable));
    Vm Second(More);
    Check(!Second.Run(NanId).AsBool(), "NaN equality");
    Check(Second.Run(ConcatId).AsString() == "ab", "string concatenation");
    Check(Second.Run(NotCallableId).AsObject()->GetObjectType() == ObjectType::Error, "noncallable produces Error");
    Builder DefaultReturn;
    DefaultReturn.ABC(Op::LoadNull, 0);
    DefaultReturn.ABC(Op::Return, 0);
    auto ReturnId = Function(More, std::move(DefaultReturn));
    Vm WithReturn(More);
    Check(WithReturn.Run(ReturnId).GetType() == ValueType::Null, "compiler-style default return sequence");
}

void CallsAndDefaults()
{
    auto Program = std::make_shared<Module>();
    auto Three = Program->AddNumber(3);
    auto Four = Program->AddNumber(4);
    auto Five = Program->AddNumber(5);
    Builder Callee;
    Callee.ABC(Op::Move, 2, 0);
    Callee.ABC(Op::Move, 3, 1);
    Callee.ABC(Op::Add, 2, 2, 3);
    Callee.ABC(Op::Return, 2);
    auto CalleeId = Function(Program, std::move(Callee), 2, 2, {std::nullopt, Value::Number(7)});
    Builder Caller;
    Caller.ABx(Op::LoadConst, 0, CalleeId);
    Caller.ABx(Op::LoadConst, 1, Three);
    Caller.ABC(Op::Call, 0, 0, 1);
    Caller.ABC(Op::Return, 0);
    auto CallerId = Function(Program, std::move(Caller));
    Builder Extras;
    Extras.ABx(Op::LoadConst, 0, CalleeId);
    Extras.ABx(Op::LoadConst, 1, Three);
    Extras.ABx(Op::LoadConst, 2, Four);
    Extras.ABx(Op::LoadConst, 3, Five);
    Extras.ABC(Op::Call, 0, 0, 3);
    Extras.ABC(Op::Return, 0);
    auto ExtrasId = Function(Program, std::move(Extras));
    Builder Missing;
    Missing.ABx(Op::LoadConst, 0, CalleeId);
    Missing.ABC(Op::Call, 0, 0, 0);
    Missing.ABC(Op::Return, 0);
    auto MissingId = Function(Program, std::move(Missing));
    Vm Machine(Program);
    Check(Machine.Run(CallerId).AsNumber() == 10, "default parameter and nested call");
    Check(Machine.Run(ExtrasId).AsNumber() == 7, "extra argument discarded");
    Check(Machine.Run(MissingId).AsObject()->GetObjectType() == ObjectType::Error, "missing parameter becomes null");
    Builder BoolDefault;
    BoolDefault.ABC(Op::Move, 1, 0);
    BoolDefault.ABC(Op::Return, 1);
    auto BoolId = Function(Program, std::move(BoolDefault), 1, 1, {Value::Bool(true)});
    Vm WithBool(Program);
    Check(WithBool.Run(BoolId).AsBool(), "bool default value");
}

void BranchLoopAndGlobals()
{
    auto Program = std::make_shared<Module>();
    auto Zero = Program->AddNumber(0);
    auto One = Program->AddNumber(1);
    auto Three = Program->AddNumber(3);
    Program->DeclareBinding("total", BindingKind::Var, Program->AddType("number"));
    auto Name = Program->AddString("total");
    Builder Code;
    Code.ABx(Op::LoadConst, 0, Three);
    Code.ABx(Op::LoadConst, 1, Zero);
    Code.ABx(Op::SetGlobal, 1, Name);
    auto Loop = Code.Offset();
    Code.ABC(Op::Less, 2, 1, 0);
    auto Exit = Code.AsBx(Op::JumpIfFalse, 2);
    Code.ABx(Op::GetGlobal, 2, Name);
    Code.ABC(Op::Add, 2, 2, 0);
    Code.ABx(Op::SetGlobal, 2, Name);
    Code.ABC(Op::SubConst, 0, 0, One);
    Code.PatchJump(Code.AsBx(Op::Jump), Loop);
    Code.PatchJump(Exit, Code.Offset());
    Code.ABx(Op::GetGlobal, 2, Name);
    Code.ABC(Op::Return, 2);
    auto Id = Function(Program, std::move(Code), 0, 1);
    Vm Machine(Program);
    Check(Machine.Run(Id).AsNumber() == 6, "branch and loop");
    Builder Undefined;
    Undefined.ABx(Op::GetGlobal, 0, Program->AddString("missing"));
    Undefined.ABC(Op::Return, 0);
    auto UndefinedId = Function(Program, std::move(Undefined));
    Vm Other(Program);
    Check(Other.Run(UndefinedId).AsObject()->GetObjectType() == ObjectType::Error, "undefined global Error");
}

void JumpIntoCompareBranch()
{
    auto Program = std::make_shared<Module>();
    Builder Code;
    auto Other = Code.AsBx(Op::JumpIfFalse, 0);
    Code.ABC(Op::LoadBool, 1, 1);
    auto Join = Code.AsBx(Op::Jump);
    Code.PatchJump(Other, Code.Offset());
    Code.ABC(Op::LoadBool, 1, 0);
    Code.PatchJump(Join, Code.Offset());
    Code.ABC(Op::Return, 1);
    auto Entry = Function(Program, std::move(Code), 1, 1);
    Vm Machine(Program);
    for (bool Input : {false, true})
        Check(Machine.Run(Entry, {Value::Bool(Input)}).AsBool() == Input,
              "direct jump into comparison sequence changed its condition");
}

void GlobalCallWindow()
{
    auto P = std::make_shared<Module>();
    P->DeclareBinding("combine", BindingKind::Var, P->AddType("dynamic"));
    auto Name = P->AddString("combine");
    Builder Sum;
    Sum.ABC(Op::Sub, 2, 0, 1);
    Sum.ABC(Op::Return, 2);
    auto Id = Function(P, std::move(Sum), 2, 2);
    Builder Install;
    Install.ABx(Op::LoadConst, 0, Id);
    Install.ABx(Op::SetGlobal, 0, Name);
    Install.ABC(Op::ReturnNull, 0);
    auto Init = Function(P, std::move(Install));
    Builder Call;
    Call.ABC(Op::Move, 2, 0);
    Call.ABC(Op::Move, 3, 1);
    Call.ABC(Op::CallGlobal, 2, Name, 2, Instruction::Tail);
    Call.ABC(Op::Return, 2);
    auto Entry = Function(P, std::move(Call), 2, 2);
    Vm Machine(P);
    auto Run = [&]
    {
        return Machine.Run(Entry, {Value::Number(9), Value::Number(2)});
    };
    Check(Run().IsError(), "missing global call target");
    Machine.Run(Init);
    Check(Run().AsNumber() == 7, "global call argument window");
    Machine.SetGlobal("combine", Value::Number(10));
    Check(Run().IsError(), "reassigned noncallable global");
}

void InvalidBytecode()
{
    auto Invalid = [](Builder Code)
    {
        auto Program = std::make_shared<Module>();
        Function(Program, std::move(Code));
        Reject([&] { Program->Validate(); }, "invalid register bytecode accepted");
    };
    Builder BadSource;
    BadSource.ABC(Op::Move, 0, 4);
    BadSource.ABC(Op::Return, 0);
    Invalid(std::move(BadSource));
    Builder BadDest;
    BadDest.ABC(Op::LoadNull, 4);
    BadDest.ABC(Op::Return, 0);
    Invalid(std::move(BadDest));
    Builder Fallthrough;
    Fallthrough.ABC(Op::LoadNull, 0);
    Invalid(std::move(Fallthrough));
    Builder BadJump;
    BadJump.AsBx(Op::Jump, 0, 1);
    Invalid(std::move(BadJump));
    Builder Window;
    Window.ABC(Op::Call, 0, 2, 2);
    Window.ABC(Op::Return, 0);
    Invalid(std::move(Window));

    Builder Tail;
    Tail.ABC(Op::Call, 0, 0, 0, Instruction::Tail);
    Tail.ABC(Op::Return, 1);
    Invalid(std::move(Tail));
    Builder DiscardTail;
    DiscardTail.ABC(Op::Call, 0, 0, 0, Instruction::Tail | Instruction::Discard);
    DiscardTail.ABC(Op::Return, 0);
    Invalid(std::move(DiscardTail));
    auto Source = std::make_shared<Module>();
    Builder Inner;
    Inner.ABC(Op::LoadNull, 0);
    Inner.ABC(Op::Return, 0);
    auto InnerId = Function(Source, std::move(Inner));
    Builder Export;
    Export.ABx(Op::LoadConst, 0, InnerId);
    Export.ABC(Op::Return, 0);
    auto ExportId = Function(Source, std::move(Export));
    Vm SourceVm(Source);
    auto ForeignFunction = SourceVm.Run(ExportId);
    auto Destination = std::make_shared<Module>();
    Builder Invoke;
    Invoke.ABC(Op::Move, 1, 0);
    Invoke.ABC(Op::Call, 1, 1, 0);
    Invoke.ABC(Op::Return, 1);
    auto InvokeId = Function(Destination, std::move(Invoke), 1, 1);
    Vm DestinationVm(Destination);
    Reject([&] { DestinationVm.Run(InvokeId, {ForeignFunction}); },
           "cross-VM function accepted with wrong constant pool");
}
} // namespace

int RunM1Tests(int, char**)
{
    try
    {
        ValueOwnership();
        ArithmeticAndErrors();
        CallsAndDefaults();
        BranchLoopAndGlobals();
        InvalidBytecode();
        GlobalCallWindow();
        JumpIntoCompareBranch();
        std::cout << "M1 tests passed\n";
        return 0;
    }
    catch (const std::exception& Failure)
    {
        std::cerr << "M1 tests failed: " << Failure.what() << '\n';
        return 1;
    }
}
