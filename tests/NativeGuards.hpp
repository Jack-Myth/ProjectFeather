#pragma once
#include "../src/Codegen/ObjectLayout.h"
#include <Feather/ByteBuffer.h>
#include <Feather/Import.h>
#include <Feather/NativeModule.h>
#include <cmath>

namespace Feather
{
inline void RegisterGuardFixtureImports(Vm& Machine)
{
    RegisterModuleImport(Machine,
                         [&Machine](auto, auto Name)
                         {
                             if (Name == "vm")
                                 return Machine.GetVmModule();
                             if (Name == "type")
                                 return Machine.GetTypeModule();
                             return Value::Error("unknown test module");
                         });
}

inline void TestFastNative(Vm& Machine, uint32_t (*RunNative)(const FunctionRuntime&, VmValue&, VmValue*) = nullptr)
{
    static const Vm* Active;
    static unsigned Calls;
    Active = &Machine;
    static constexpr uint64_t PayloadNaN = UINT64_C(0xfffd000000000123);
    NativeModuleBuilder Module(Machine, NativeModuleGuid{{0x75}}, "scalar");
    auto Binding = NativeBinding::Scalar(
        +[](bool Pick, double X, double A, bool B, double C, double D) noexcept
        {
            ++Calls;
            if (Active->GetNativeCallDepth() != 1 || A != 3 || B || C != 5 || D != 7)
                return 99.0;
            return Pick ? X : std::bit_cast<double>(PayloadNaN);
        },
        {"pick", "x", "a", "b", "c", "d"});
    auto Sig = Binding.GetSignature();
    Module.AddFunction("Select", std::move(Binding));
    auto Namespace = Machine.AddToRoot(Module.Build());
    auto Probe = Machine.GetGlobal("NativeScalarProbe");
    auto Invoke = [&](Value Module, bool Pick, double X)
    {
        return Machine.Call(Probe, {Module, Value::Bool(Pick), Value::Number(X)});
    };
    auto& Fn = FunctionObject::FromObject(Probe.AsObject())->Runtime;
    auto Check = [](bool Ok)
    {
        if (!Ok)
            throw std::runtime_error("native scalar ABI or recovery mismatch");
    };
    auto Bits = [](const Value& V)
    {
        return std::bit_cast<uint64_t>(V.AsNumber());
    };
    for (double X : {-0.0, 23.75, std::numeric_limits<double>::infinity()})
    {
        Check(Bits(Invoke(Namespace.Get(), true, X)) == std::bit_cast<uint64_t>(X));
        Check(Bits(Invoke(Namespace.Get(), false, X)) == VmValue::FromNumber(NAN).Bits);
    }
    Machine.CollectGarbage();
    if (RunNative)
    {
        for (bool Pick : {false, true})
        {
            std::vector<VmValue> Slots(Fn.RegisterCount);
            Slots[0] = Machine.ImportValue(Namespace.Get());
            Slots[1] = VmValue::FromBool(Pick);
            Slots[2] = VmValue::FromNumber(-0.0);
            auto Before = Calls;
            VmValue Returned{};
            auto Exit = RunNative(Fn, Returned, Slots.data());
            Check((Exit == FEATHER_NATIVE_RETURN_EXIT ||
                   (Exit < Fn.Body->Code.size() && Fn.Code[Exit].Code == Op::Return)) &&
                  Calls == Before + 1);
            const auto BitsOut = Exit == FEATHER_NATIVE_RETURN_EXIT ? Returned.Bits : Slots[Fn.Code[Exit].A].Bits;
            Check(BitsOut == VmValue::FromNumber(Pick ? -0.0 : double(NAN)).Bits);
        }
    }
    NativeModuleBuilder Framed(Machine, NativeModuleGuid{{0x76}}, "framed");
    Framed.AddFunction("Select", Sig, [](NativeCallFrame&) -> Value { throw std::runtime_error("framed failure"); });
    auto Before = Calls;
    auto Failure = Invoke(Framed.Build(), true, 1);
    Check(Failure.IsError() && static_cast<ErrorObject*>(Failure.AsObject())->GetMessage() == "framed failure");
    Check(Calls == Before && Machine.GetNativeCallDepth() == 0);
    NativeModuleBuilder Different(Machine, NativeModuleGuid{{0x77}}, "different");
    Different.AddFunction("Select", NativeBinding::Scalar(+[]() noexcept { return true; }, {}));
    Check(Invoke(Different.Build(), false, 3).IsError());

    struct FastStaticHost
    {
    };
    auto& FastClass = Machine.CreateNativeObjectType<NativeClass<FastStaticHost>>(NativeModuleGuid{{0x78}}, "FastStatic");
    FastClass.FastStaticMethod(
        "Select",
        +[](bool Pick, double X, double A, bool B, double C, double D) noexcept
        {
            ++Calls;
            if (Active->GetNativeCallDepth() != 1 || A != 3 || B || C != 5 || D != 7)
                return 99.0;
            return Pick ? X : std::bit_cast<double>(PayloadNaN);
        },
        {"pick", "x", "a", "b", "c", "d"});
    auto ClassRoot = Machine.AddToRoot(FastClass.ClassValue());
    auto StaticRes = Invoke(ClassRoot.Get(), true, 12.5);
    if (StaticRes.IsError() || Bits(StaticRes) != std::bit_cast<uint64_t>(12.5))
        throw std::runtime_error("fast static invoke mismatch");
    if (RunNative)
    {
        std::vector<VmValue> Slots(Fn.RegisterCount);
        Slots[0] = Machine.ImportValue(ClassRoot.Get());
        Slots[1] = VmValue::FromBool(true);
        Slots[2] = VmValue::FromNumber(42.25);
        auto BeforeStatic = Calls;
        VmValue Returned{};
        auto Exit = RunNative(Fn, Returned, Slots.data());
        if (!((Exit == FEATHER_NATIVE_RETURN_EXIT ||
               (Exit < Fn.Body->Code.size() && Fn.Code[Exit].Code == Op::Return)) &&
              Calls == BeforeStatic + 1))
            throw std::runtime_error("fast static RunNative exit=" + std::to_string(Exit) +
                                     " calls=" + std::to_string(Calls - BeforeStatic));
        const auto BitsOut = Exit == FEATHER_NATIVE_RETURN_EXIT ? Returned.Bits : Slots[Fn.Code[Exit].A].Bits;
        if (BitsOut != VmValue::FromNumber(42.25).Bits)
            throw std::runtime_error("fast static RunNative value mismatch");
    }
}

inline bool IsNumericInstruction(const Instruction& I, Op Operation)
{
    return I.Code == Operation || (I.Code == Op::NumBin && I.Flags == static_cast<unsigned>(Operation));
}

template <class Enter> void TestLayoutGuards(Vm& Machine, Enter RunNative)
{
    auto Require = [](bool Ok, const char* Message)
    {
        if (!Ok)
            throw std::runtime_error(Message);
    };
    auto Call = [&](const char* Name, std::vector<Value> Args = {})
    {
        return Machine.Call(Machine.GetGlobal(Name), Args);
    };
    auto Native = [&](const char* Name, std::vector<Value> Args, Op ExpectedExit, std::optional<Value> Expected = {})
    {
        auto& F = FunctionObject::FromObject(Machine.GetGlobal(Name).AsObject())->Runtime;
        std::vector<VmValue> Slots(F.RegisterCount);
        for (size_t N = 0; N < Args.size(); ++N)
            Slots[N] = Machine.ImportValue(Args[N]);
        VmValue Result;
        auto Pc = RunNative(F, 0, Slots.data(), Result);
        if (Pc >= F.Body->Code.size() || !IsNumericInstruction(F.Code[Pc], ExpectedExit))
            throw std::runtime_error(std::string(Name) + " unexpected native exit at PC " + std::to_string(Pc));
        if (Expected)
            Require(Result.Bits == Machine.ImportValue(*Expected).Bits, Name);
        return Slots;
    };

    {
        // The first open field can be byte-aligned even after a narrow prefix.
        auto Cell = Machine.AddToRoot(Call("MakePrefixedCell"));
        auto* Object = Cell.Get().AsScriptObject();
        Require(Call("ReadPrefixed", {Cell.Get()}).AsByte() == 19, "generic field read");
        Native("ReadPrefixed", {Cell.Get()}, Op::Return, Value::Byte(19));
        Require(Call("WritePrefixed", {Cell.Get(), Value::Byte(20)}).AsByte() == 20, "generic field warmup");
        Native("WritePrefixed", {Cell.Get(), Value::Byte(21)}, Op::Return, Value::Byte(21));
        Require(Object->GetRaw(Value::String("item"))->AsByte() == 21 &&
                    Object->GetRaw(Value::String("tail"))->AsNumber() == 123,
                "misaligned generic field store");
    }
    for (auto [Factory, Good, Bad] : {std::tuple{"ByteCell", Value::Byte(19), Value::Bool(true)},
                                      std::tuple{"BoolCell", Value::Bool(true), Value::Byte(19)}})
    {
        auto Cell = Machine.AddToRoot(Call(Factory));
        auto* Shape = NativeObjectLayout::ShapeOf(*Cell.Get().AsScriptObject());
        Require(Shape->Locations[1].Offset == 1 && Shape->Layout->StorageBytes == 2, "packed generic fields");
        Require(Call("StoreCell", {Cell.Get(), Good}).Equals(Good), "generic store cache refill");
        Native("StoreCell", {Cell.Get(), Good}, Op::Return, Good);
        Native("StoreCell", {Cell.Get(), Bad}, Op::StoreSlot);
        Require(Cell.Get().AsScriptObject()->GetRaw(Value::String("right"))->Equals(Good), "invalid cached write");
    }
    auto Holder = Machine.AddToRoot(Call("MakeHolder"));
    for (auto Name : {"MakeBase", "MakeSecond"})
    {
        auto Child = Machine.AddToRoot(Call(Name));
        Require(Call("StoreChild", {Holder.Get(), Child.Get()}).Equals(Child.Get()), "typed field refill");
        for (auto Input : {Value{}, Child.Get()})
        {
            Native("StoreChild", {Holder.Get(), Input}, Op::Return, Input);
            Require(Holder.Get().AsScriptObject()->GetRaw(Value::String("child"))->Equals(Input), "typed native store");
        }
        for (auto Bad : {Value::Number(42), Holder.Get()})
        {
            Native("StoreChild", {Holder.Get(), Bad}, Op::SetField);
            auto Error = Call("StoreChild", {Holder.Get(), Bad});
            Require(Error.IsError() && static_cast<ErrorObject*>(Error.AsObject())->GetMessage() == "expected Base",
                    "invalid typed field error");
            Require(Holder.Get().AsScriptObject()->GetRaw(Value::String("child"))->Equals(Child.Get()),
                    "failed store mutated field");
        }
    }

    auto A = Machine.AddToRoot(Value::FromScript(Machine.CreateScriptObject()));
    auto B = Machine.AddToRoot(Value::FromScript(Machine.CreateScriptObject()));
    for (unsigned N = 0; N < 12; ++N)
        B.Get().AsScriptObject()->SetRaw(Value::String(std::to_string(N)), Value::Number(N));
    auto Args = std::vector<Value>{A.Get(), A.Get(), B.Get()};
    Require(Call("FieldFacts", Args).AsNumber() == 95, "alias and receiver reassignment");
    // First invocation grows the dynamic objects. Warm the final shapes.
    Require(Call("FieldFacts", Args).AsNumber() == 95, "stable field shapes");
    Native("FieldFacts", Args, Op::Return, Value::Number(95));
    Require(B.Get().AsScriptObject()->GetRaw(Value::String("x"))->AsNumber() == 10, "overflow field base");

    Require(Call("UpdateField", {A.Get()}).AsNumber() == 6, "warm repeated field binding");
    Require(Call("UpdateField", {A.Get()}).AsNumber() == 7, "repeated field binding");

    auto Array = Machine.AddToRoot(Value::FromScript(Machine.CreateArray()));
    Array.Get().AsScriptObject()->AppendArray(Value::Number(1));
    Args = {Array.Get(), Array.Get(), Value::Number(0)};
    Require(Call("ArrayFacts", Args).AsNumber() == 16, "aliased index stores");
    Native("ArrayFacts", Args, Op::Return, Value::Number(16));
    // Enter a consumer directly with registers that contradict its hot-path
    // proof. The checked suffix must stop before it touches storage.
    for (auto [Name, Operation] : {std::pair{"FieldFacts", Op::GetField}, {"ArrayFacts", Op::ArrayGet}})
    {
        auto& F = FunctionObject::FromObject(Machine.GetGlobal(Name).AsObject())->Runtime;
        auto It = std::ranges::find(F.Body->Code, Operation, &Instruction::Code);
        Require(It != F.Body->Code.end(), "missing independent resume site");
        auto Pc = unsigned(It - F.Body->Code.begin());
        std::vector<VmValue> Slots(F.RegisterCount);
        VmValue Result;
        Require(RunNative(F, Pc, Slots.data(), Result) == Pc, "independent resume inherited a receiver proof");
    }
    {
        auto ValueBefore = Array.Get().AsScriptObject()->GetArrayElement(0);
        Require(Call("StoreAndRead", {Array.Get(), Value::Number(0), ValueBefore}).Equals(ValueBefore),
                "warm indexed store");
        auto& F = FunctionObject::FromObject(Machine.GetGlobal("StoreAndRead").AsObject())->Runtime;
        auto Store = std::ranges::find(F.Body->Code, Op::SetIndex, &Instruction::Code);
        Require(Store != F.Body->Code.end(), "missing indexed store");
        auto Pc = static_cast<uint32_t>(Store - F.Body->Code.begin());
        std::vector<VmValue> Registers(F.RegisterCount);
        Registers[Store->BC.B] = Machine.ImportValue(Array.Get());
        Registers[Store->BC.C] = VmValue::FromNumber(0);
        Registers[Store->A] = Machine.ImportValue(Value::Error("raised store"));
        VmValue Result;
        Require(RunNative(F, Pc, Registers.data(), Result) == Pc &&
                    Array.Get().AsScriptObject()->GetArrayElement(0).Equals(ValueBefore),
                "raised native store committed");
    }
    auto Open = Machine.AddToRoot(Call("MakePoint"));
    auto Typed = Machine.AddToRoot(Call("MakeNumericCell"));
    auto Dynamic = Machine.AddToRoot(Call("MakeDynamicCell"));
    auto X = Value::String("x");
    for (auto* Cell : {&Typed, &Dynamic, &Open})
    {
        auto* Object = Cell->Get().AsScriptObject();
        if (Cell == &Typed)
            Require(Object->GetRaw(X)->AsNumber() == 0, "number field default");
        Object->SetRaw(X, Value::Number(4));
        Require(Call("ReadCell", {Cell->Get()}).AsNumber() == 8, "warm numeric field");
        Native("ReadCell", {Cell->Get()}, Op::Return, Value::Number(8));
        auto& Read = FunctionObject::FromObject(Machine.GetGlobal("ReadCell").AsObject())->Runtime;
        auto Get = std::ranges::find(Read.Body->Code, Op::GetField, &Instruction::Code);
        auto Pc = static_cast<unsigned>(Get - Read.Body->Code.begin());
        auto& Binding = Read.ShapeCache.at(Pc);
        Require((Binding.AcceptedTypes == TypeBit(ValueType::Number)) == (Cell == &Typed), "exact field binding");
        if (Cell == &Typed)
        {
            auto Cast = std::ranges::find(Read.Body->Code, Op::Cast, &Instruction::Code);
            Require(Cast != Read.Body->Code.end(), "missing explicit field cast");
            auto At = static_cast<unsigned>(Cast - Read.Body->Code.begin());
            std::vector<VmValue> Slots(Read.RegisterCount);
            Slots[Cast->A] = Machine.ImportValue(Value::String("independent resume"));
            VmValue Result;
            Require(RunNative(Read, At, Slots.data(), Result) == At, "resumed cast inherited a field proof");
            Require(Object->SetRaw(X, Value::String("bad")).IsError(), "typed host store must reject a string");
        }
        else
        {
            Object->SetRaw(X, Value::String("bad"));
            const auto Mask = Binding.AcceptedTypes;
            for (auto Mixed : {Mask, uint8_t(TypeBit(ValueType::Number) | TypeBit(ValueType::String))})
            {
                Binding.AcceptedTypes = Mixed;
                Require(Call("ReadCell", {Cell->Get()}).IsError(), "mixed field accepted as number");
            }
            Binding.AcceptedTypes = Mask;
        }
    }
    // Exercise the same named read and write before and after the first word
    // of the payload changes from a value to an external field pointer.
    auto Growing = Machine.AddToRoot(Value::FromScript(Machine.CreateScriptObject()));
    auto* Record = Growing.Get().AsScriptObject();
    Record->SetRaw(X, Value::Number(1));
    unsigned Count = 1;
    for (unsigned Size : {4u, 5u, 9u})
    {
        while (Count < Size)
            Record->SetRaw(Value::Number(Count++), Value::Bool(true));
        Require(Call("WriteCell", {Growing.Get(), Value::Number(3)}).AsNumber() == 3, "named write after growth");
        Native("WriteCell", {Growing.Get(), Value::Number(4)}, Op::Return, Value::Number(4));
        Machine.CollectGarbage();
        Require(Call("ReadCell", {Growing.Get()}).AsNumber() == 8, "named read after growth");
        Native("ReadCell", {Growing.Get()}, Op::Return, Value::Number(8));
        Require(Record->GetRaw(Value::Number(1))->AsBool(), "named store overwrote a neighboring slot");
    }
    const auto& Owner = Typed.Get().AsScriptObject()->GetClassOwner();
    const auto& FunctionOwner = FunctionObject::FromObject(Machine.GetGlobal("ReadCell").AsObject())->GetOwner();
    static_assert(std::is_const_v<std::remove_reference_t<decltype(*FunctionOwner)>>);
    static_assert(std::is_const_v<std::remove_reference_t<decltype(*FunctionOwner->Constants.front().Function)>>);
    Require(Owner == FunctionOwner, "class and function must use the same frozen image");
    auto Builder = std::make_shared<Module>(*Owner);
    auto Type = std::ranges::find(Builder->Classes, "ImportedCell", &ClassLayout::Name);
    Require(Type != Builder->Classes.end(), "missing imported class fixture");
    Type->Fields.at(0).Default = Value::String("untrusted default");
    try
    {
        Machine.LoadModule("bad-default", Builder, {});
        throw std::runtime_error("loaded a class with a mismatched field default");
    }
    catch (const std::invalid_argument& Error)
    {
        Require(std::string_view(Error.what()).find("ImportedCell.x") != std::string_view::npos, "wrong load error");
    }
    auto Imported = Machine.AddToRoot(Call("MakeImportedCell"));
    Require(Call("ReadCell", {Imported.Get()}).AsNumber() == 0, "builder mutation leaked into the active layout");

    Require(Call("WriteCell", {Typed.Get(), Value::Number(7)}).AsNumber() == 7, "warm typed store");
    Native("WriteCell", {Typed.Get(), Value::Number(8)}, Op::Return, Value::Number(8));
    Require(Call("StoreAndRead", {Typed.Get(), X, Value::Number(9)}).AsNumber() == 9, "valid indexed class store");
    auto Empty = Machine.AddToRoot(Call("MakeBase"));
    Native("WriteCell", {Empty.Get(), Value::Number(1)}, Op::SetField);
    Require(Call("WriteCell", {Empty.Get(), Value::Number(1)}).IsError() && !Empty.Get().AsScriptObject()->GetRaw(X),
            "native field store extended a class");
    for (auto Bad : {Value::Byte(9), Value{}, Value::String("bad")})
    {
        Native("WriteCell", {Typed.Get(), Bad}, Op::SetField);
        Require(Call("WriteCell", {Typed.Get(), Bad}).IsError() &&
                    Call("StoreAndRead", {Typed.Get(), X, Bad}).IsError() &&
                    Typed.Get().AsScriptObject()->GetRaw(X)->AsNumber() == 9,
                "failed native write changed field");
    }
    auto Missing = Value::String("extra");
    Require(Call("StoreAndRead", {Typed.Get(), Missing, Value::Number(1)}).IsError() &&
                !Typed.Get().AsScriptObject()->GetRaw(Missing),
            "native indexed store extended a class");

    auto Ignore = Machine.GetGlobal("IgnoreNumber");
    for (auto Input : {Value::Number(1), Value::String("bad")})
    {
        auto Result = Call("IndirectIgnore", {Ignore, Input});
        Require(Input.IsNumeric() ? Result.AsNumber() == 42 : Result.IsError(), "native indirect parameter check");
    }
    Open.Get().AsScriptObject()->SetRaw(X, Value::Number(2));
    Require(Call("AcrossIndex", {Open.Get(), X, Value::Number(10)}).AsNumber() == 12, "named and indexed alias");
    Require(Call("AcrossIndex", {Open.Get(), X, Value::Number(7)}).AsNumber() == 17, "warm indexed alias");
    for (int Pass = 0; Pass < 2; ++Pass)
    {
        Open.Get().AsScriptObject()->SetRaw(X, Value::Number(5));
        Require(Call("AcrossAliasedCall", {Open.Get(), Open.Get()}).AsNumber() == 16, "aliased call clobber");
        Require(Call("AcrossCall", {Open.Get()}).AsNumber() == 14, "read after a mutating call");
    }
    Require(Call("CommitThenDivide", {Open.Get(), Value::Number(2)}).AsNumber() == 12, "warm committed prefix");
    auto Committed = Native("CommitThenDivide", {Open.Get(), Value::Number(0)}, Op::Div);
    auto& Divide = FunctionObject::FromObject(Machine.GetGlobal("CommitThenDivide").AsObject())->Runtime;
    auto Fault = std::ranges::find_if(Divide.Body->Code, [](auto& I) { return IsNumericInstruction(I, Op::Div); });
    Require(Open.Get().AsScriptObject()->GetRaw(X)->AsNumber() == 13 && Committed[Fault->BC.B].AsNumber() == 26,
            "division exit must publish the exact field and numerator");
    Require(Call("SquareValue", {Value::Number(4)}).AsNumber() == 16, "numeric duplicate operand");
    Native("SquareValue", {Value::String("x")}, Op::Mul);

    auto Grow = Machine.GetGlobal("Grow");
    for (unsigned K = 0; K < 32; ++K)
        Require(Call("AcrossResize", {Array.Get(), Grow, Value::Number(K)}).AsNumber() == 109 + 11 * K,
                "array base and count after resize");

    Args.assign(13, Value::Number(0));
    Args.back() = Value::Number(1);
    Require(Call("WideExit", Args).AsNumber() == 79, "wide arithmetic result");
    Args.back() = Value::Number(0);
    auto Slots = Native("WideExit", Args, Op::Div);
    for (unsigned K = 0; K < 12; ++K)
        Require(Slots[K].AsNumber() == K + 1, "modified local missing on cold exit");
}

inline void TestNumericAndBufferOperations(Vm& Machine, Vm& Interpreter)
{
    auto Require = [](bool Ok, const char* Message)
    {
        if (!Ok)
            throw std::runtime_error(Message);
    };
    auto Call = [&](const char* Name, std::vector<Value> Args)
    {
        return Machine.Call(Machine.GetGlobal(Name), std::move(Args));
    };
    Require(Call("GrowWindow", {Value::Number(0)}).AsNumber() == 17, "aliased array growth in index loop");
    auto Shrinking = [](Vm& Engine)
    {
        auto A = Engine.AddToRoot(Engine.Call(Engine.GetGlobal("NumberCell")));
        auto* Array = A.Get().AsScriptObject();
        Array->SetRaw(Value::Number(0), Value::Number(1));
        while (Array->GetArrayLength() < 5)
            Array->AppendArray(Value::Number(1));
        auto Error = Engine.Call(Engine.GetGlobal("ReenteredWindow"),
                                 {A.Get(), Value::Number(0), Engine.GetGlobal("ShrinkWindow")});
        if (!Error.IsError() || Array->GetArrayLength() != 2)
            throw std::runtime_error("stale length across callback");
        return Engine.GetErrorLocation(Error).value().ByteOffset;
    };
    Require(Shrinking(Machine) == Shrinking(Interpreter), "reentrant index error location");
    for (bool Wide : {false, true})
    {
        for (double Delta : {0., 1.})
        {
            std::vector<Value> Inputs{Value::Bool(Wide), Value::Number(Delta)};
            auto Expected = Interpreter.Call(Interpreter.GetGlobal("JoinedBoundary"), Inputs);
            auto Actual = Call("JoinedBoundary", Inputs);
            Require(Expected.IsError() ? Actual.IsError() : Actual.Equals(Expected), "rounded phi sum at 2^53");
        }
    }
    auto Narrow = Machine.AddToRoot(Machine.Call(Machine.GetGlobal("MakePackedByte")));
    Require(Narrow.Get().IsScriptObject(), "packed byte fixture");
    for (unsigned I = 0; I < 2; ++I)
        Require(Call("ChangeReadField", {Narrow.Get()}).IsError(), "read cache admitted a number into a byte field");
    for (double Base : {-0., 0., 2., 4., -1., 0.5, double(NAN), 0x1p53 - 1, 0x1p53, 0x1p53 + 2, 0x1p63})
    {
        for (double Stop : {0., 1., 4.})
        {
            for (bool Left : {false, true})
            {
                std::vector<Value> Inputs{Value::Number(Base), Value::Number(Stop), Value::Bool(Left)};
                auto Expected = Interpreter.Call(Interpreter.GetGlobal("WindowProbe"), Inputs);
                auto Actual = Call("WindowProbe", Inputs);
                if (Expected.IsError())
                {
                    auto A = Machine.GetErrorLocation(Actual), B = Interpreter.GetErrorLocation(Expected);
                    Require(Actual.IsError() && A && B && A->ByteOffset == B->ByteOffset,
                            "window index error or source PC");
                }
                else
                {
                    Require(Actual.GetType() == ValueType::Number && std::bit_cast<uint64_t>(Actual.AsNumber()) ==
                                                                         std::bit_cast<uint64_t>(Expected.AsNumber()),
                            "window recovery value");
                }
            }
        }
    }
    for (auto* Engine : {&Interpreter, &Machine})
    {
        auto Run = [&](const char* Name, std::vector<Value> Args = {})
        {
            return Engine->Call(Engine->GetGlobal(Name), std::move(Args));
        };
        for (bool Left : {false, true})
            for (bool Right : {false, true})
            {
                auto Expected = Left ? (Right ? 112 : 123) : (Right ? 11344 : 1134);
                Require(Run("ShortCircuit", {Value::Bool(Left), Value::Bool(Right)}).AsNumber() == Expected,
                        "short-circuit condition skipped or repeated a side effect");
            }
        Require(Run("FillBuffers", {ByteBufferLibrary(*Engine).Create("abc")}).AsNumber() == 103,
                "native array contract replay changed the element or repeated insertion");
        for (int N : {3, 4, 5, 32, 33, 129})
            Require(Run("ArrayDefaults", {Value::Number(N)}).AsBool(), "array storage transition or default");
        for (double N : {-1., 0.5, double(NAN)})
            Require(Run("ArrayResizeError", {Value::Number(N)}).AsNumber() == 43, "resize error changed the receiver");
        auto Cell = Engine->AddToRoot(Run("MakePrefixedCell"));
        Require(Run("ReadPrefixed", {Cell.Get()}).AsByte() == 19, "first generic field after a bool");
        for (uint8_t Byte : {uint8_t(0), uint8_t(127), uint8_t(255)})
            Require(Run("PackedBytes", {Value::Byte(Byte)}).AsByte() == Byte, "generic byte field and byte array");
        // Materialize the storage header a native exit would publish for a
        // private bool array. The host still sees the dynamic contract.
        auto Local = Engine->AddToRoot(Value::FromScript(Engine->CreateArray()));
        auto* Header = reinterpret_cast<std::byte*>(Local.Get().AsScriptObject());
        *reinterpret_cast<StorageKind*>(Header + NativeObjectLayout::Kind) = StorageKind::Bool8;
        *reinterpret_cast<uint8_t*>(Header + NativeObjectLayout::StoreMask) = TypeBit(ValueType::Bool);
        for (bool Bit : {true, false, true, true})
            Local.Get().AsScriptObject()->AppendArray(Value::Bool(Bit));
        Engine->CollectGarbage();
        auto Before = Engine->GetGcStatistics().RememberedObjectCount;
        auto Child = Value::FromScript(Engine->CreateScriptObject());
        Require(Local.Get().AsScriptObject()->SetRaw(Value::Number(0), Child).Equals(Child) &&
                    Engine->GetGcStatistics().RememberedObjectCount == Before + 1 &&
                    Local.Get().AsScriptObject()->GetArrayElement(0).Equals(Child),
                "widened array lost old-to-young barrier");
        Require(!Local.Get().AsScriptObject()->GetArrayElement(1).AsBool() &&
                    Local.Get().AsScriptObject()->GetArrayElement(3).AsBool(),
                "in-place array widening clobbered a neighbor");
        auto Parent = Engine->AddToRoot(Run("NewPacked"));
        auto Array = Engine->AddToRoot(Run("NumberCell"));
        auto* Object = Parent.Get().AsScriptObject();
        Require(Object->SetRawString("n", Value::String("bad")).IsError(), "inherited number contract");
        Object->SetRawString("flag", Value::Bool(true));
        Object->SetRawString("octet", Value::Byte(255));
        Object->SetRawString("tail", Value::Bool(true));
        Object->SetRawString("child", Value::FromScript(Engine->CreateScriptObject()));
        for (auto Input :
             {0., -0., double(INFINITY), -double(INFINITY), std::bit_cast<double>(UINT64_C(0xfffb000000000123))})
        {
            const auto Expected = VmValue::FromNumber(-Input).Bits;
            auto Result = Run("PackedNumber", {Parent.Get(), Array.Get(), Value::Number(Input)});
            Require(Result.GetType() == ValueType::Number && std::bit_cast<uint64_t>(Result.AsNumber()) == Expected,
                    "raw field boxing");
            Engine->CollectGarbage();
            Require(std::bit_cast<uint64_t>(Run("PackedRead", {Array.Get()}).AsNumber()) == Expected &&
                        std::bit_cast<uint64_t>(Object->GetRaw(Value::String("n"))->AsNumber()) == Expected,
                    "raw array and reflected field boxing");
            Require(std::bit_cast<uint64_t>(Run("UpdateNamedNumber", {Parent.Get()}).AsNumber()) == Expected,
                    "guarded numeric field read changed a recovered number");
        }
        // A raw binary64 NaN can carry the exact bits of a live GC pointer.
        // Install it below the boxing boundary and drop the victim's only edge.
        Engine->CollectGarbage();
        auto Count = Engine->GetScriptObjectCount();
        auto PointerNaN = VmValue::FromScript(Engine->CreateScriptObject()).Bits;
        auto BaseAt = [](ScriptObject* Self, int Offset)
        {
            std::byte* Base;
            std::memcpy(&Base, reinterpret_cast<const std::byte*>(Self) + Offset, sizeof(Base));
            return Base;
        };
        auto* Shape = NativeObjectLayout::ShapeOf(*Object);
        auto Number = Shape->FieldSlots.find(std::string_view("n"))->second;
        std::memcpy(reinterpret_cast<std::byte*>(Object) + NativeObjectLayout::InlineFields +
                        Shape->Locations[Number].Offset,
                    &PointerNaN, sizeof(PointerNaN));
        std::memcpy(BaseAt(Array.Get().AsScriptObject(), NativeObjectLayout::Data), &PointerNaN, sizeof(PointerNaN));
        Engine->CollectGarbage();
        Require(Engine->GetScriptObjectCount() == Count, "raw NaN retained an unreachable object");
        std::array<Value, 2> Roots{Parent.Get(), Array.Get()};
        auto Restored = Engine->DeserializeArguments(Engine->SerializeArguments(Roots));
        auto NumberBits = [](const Value& V)
        {
            return std::bit_cast<uint64_t>(V.AsNumber());
        };
        Require(NumberBits(*Restored[0].AsScriptObject()->GetRaw(Value::String("n"))) == UINT64_C(0x7ff8000000000000) &&
                    NumberBits(Restored[1].AsScriptObject()->GetArrayElement(0)) == UINT64_C(0x7ff8000000000000),
                "class and array snapshot NaN");
        Require(Object->GetRaw(Value::String("child"))->IsScriptObject() &&
                    Object->GetRaw(Value::String("octet"))->AsByte() == 255 &&
                    Object->GetRaw(Value::String("flag"))->AsBool() &&
                    Object->GetRaw(Value::String("tail"))->AsBool() && Object->GetOwnEntries().size() == 5,
                "packed inherited fields after GC");
    }

    struct BitCase
    {
        const char* Function;
        double Left, Right, Expected;
    };

    for (auto C : {BitCase{"BitAndLeaf", -1, 2147483648., -2147483648.}, BitCase{"BitOrLeaf", 4294967301., 0, 5},
                   BitCase{"BitXorLeaf", -4294967299., -1, 2}, BitCase{"ShiftRightLeaf", 2147483648., -1, -1},
                   BitCase{"ShiftLeftLeaf", 3.75, 33.5, 6}, BitCase{"BitOrLeaf", double(NAN), 1, 1},
                   BitCase{"BitXorLeaf", double(INFINITY), -1, -1}, BitCase{"ShiftLeftLeaf", -double(INFINITY), 12, 0}})
    {
        for (Vm* Engine : {&Interpreter, &Machine})
            Require(Engine->Call(Engine->GetGlobal(C.Function), {Value::Number(C.Left), Value::Number(C.Right)})
                        .Equals(Value::Number(C.Expected)),
                    C.Function);
    }
    for (const auto* Name : {"BitAndLeaf", "BitOrLeaf", "BitXorLeaf", "ShiftLeftLeaf", "ShiftRightLeaf", "ModLeaf"})
    {
        for (auto L : {-0., -1., 2147483648., 4294967301., -4294967299., -2.5, 8.75, -0x1p63, 0x1p63,
                       0x1.0000000000001p63, -0x1.0000000000001p63, double(NAN), double(INFINITY), -double(INFINITY)})
        {
            for (auto R : {-1., -3.5, -0., 0., 2., 31., 32., 36., 0x1p63, double(NAN), double(INFINITY)})
            {
                std::vector<Value> Pair{Value::Number(L), Value::Number(R)};
                auto Expected = Interpreter.Call(Interpreter.GetGlobal(Name), Pair);
                Require(Machine.ImportValue(Call(Name, Pair)).Bits == Machine.ImportValue(Expected).Bits, Name);
            }
        }
        auto Bytes = std::vector<Value>{Value::Byte(253), Value::Number(2)};
        Require(Call(Name, Bytes).Equals(Interpreter.Call(Interpreter.GetGlobal(Name), Bytes)), Name);
    }
    auto Read = [](Vm& Engine, double Index)
    {
        auto Buf = ByteBufferLibrary(Engine).Create("abc");
        return Engine.Call(Engine.GetGlobal("ReadByteNumber"), {Buf, Value::Number(Index)});
    };
    Require(Read(Machine, 1).Equals(Value::Number(98)), "inlined byte read");
    auto Expected = Read(Interpreter, 3);
    auto Actual = Read(Machine, 3);
    const auto ReferenceSite = Interpreter.GetErrorLocation(Expected), ActualSite = Machine.GetErrorLocation(Actual);
    Require(Expected.IsError() && Actual.IsError() && ReferenceSite.has_value() == ActualSite.has_value() &&
                (!ReferenceSite || ReferenceSite->ByteOffset == ActualSite->ByteOffset),
            "inlined buffer bounds location");
    for (Vm* Engine : {&Interpreter, &Machine})
    {
        auto Buffer = ByteBufferLibrary(*Engine).Create("abc");
        auto Store = [&](double Index, double Byte)
        {
            return Engine->Call(Engine->GetGlobal("StoreAndReadByte"),
                                {Buffer, Value::Number(Index), Value::Number(Byte)});
        };
        Require(Store(-0., 255).Equals(Value::Byte(255)), "buffer byte result");
        for (double Index : {-1., 0.5, 3., 4., double(NAN), double(INFINITY)})
            Require(Store(Index, 1).IsError(), "buffer index guard");
        for (double Byte : {-1., 1.5, 256., double(NAN), double(INFINITY)})
            Require(Store(0, Byte).IsError(), "buffer value guard");
        Require(*ByteBufferData(Buffer) == std::string("\xff"
                                                       "bc",
                                                       3),
                "failed store changed buffer");
        Buffer = ByteBufferLibrary(*Engine).Create(std::string(3 * sizeof(void*), 0));
        auto* View = dynamic_cast<ByteBufferView*>(Buffer.AsObject());
        View->PointerFields = std::make_unique<ByteBufferView::RetainedFields>();
        View->PointerFields->emplace(0, Value::String("first"));
        View->PointerFields->emplace(sizeof(void*), Value::String("second"));
        Require(Store(2 * sizeof(void*), 7).Equals(Value::Byte(7)) && View->PointerFields->size() == 2,
                "disjoint byte store released a pointer owner");
        Require(Store(1, 8).Equals(Value::Byte(8)) && View->PointerFields->size() == 1 &&
                    View->PointerFields->contains(sizeof(void*)),
                "overlapping byte store retained the wrong owner");
    }
}

inline void TestScalarCalls(Vm& Machine, Vm& Interpreter)
{
    auto Require = [](bool Ok, const char* Message)
    {
        if (!Ok)
            throw std::runtime_error(Message);
    };
    auto Call = [&](const char* Name, std::vector<Value> Args)
    {
        return Machine.Call(Machine.GetGlobal(Name), std::move(Args));
    };
    for (auto [Name, Args] : std::initializer_list<std::pair<const char*, std::vector<Value>>>{
             {"Fib", {Value::Number(12)}},
             {"Tak", {Value::Number(10), Value::Number(5), Value::Number(1)}},
             {"Even", {Value::Number(12)}},
             {"Odd", {Value::Number(12)}},
             {"Sqrt", {Value::Number(2)}}})
    {
        const auto Expected = Interpreter.Call(Interpreter.GetGlobal(Name), Args);
        Require(Call(Name, Args).Equals(Expected), Name);
    }
    auto Items = Machine.AddToRoot(Value::FromScript(Machine.CreateArray()));
    for (unsigned N = 0; N < 16; ++N)
        Items.Get().AsScriptObject()->AppendArray(Value::Number(N));
    auto Inputs = std::vector<Value>{Items.Get(), Value::Number(0)};
    // a[i] == i, so XOR clears the low bits and the byte mask forces the helper on each trip.
    auto Masked = std::vector<Value>{Items.Get(), Value::Byte(7)};
    Require(Call("ForBits", Masked).AsNumber() == 16, "counted bitwise loop");

    Masked[1] = Value::Bool(false);
    Require(Call("ForBits", Masked).IsError(), "invalid mask must reach the checked bitwise operation");

    Require(Call("LoopSum", Inputs).AsNumber() == 120, "warm read-only loop");

    Inputs[1] = Value::Number(0.5);
    Require(Call("LoopSum", Inputs).IsError(), "fractional array index must fail on the first iteration");

    const auto& Tak = FunctionObject::FromObject(Machine.GetGlobal("Tak").AsObject())->GetBody();
    Require(std::ranges::any_of(Tak.Code,
                                [](const Instruction& I)
                                {
                                    return (I.Code == Op::CallDirect || I.Code == Op::Call ||
                                            I.Code == Op::CallGlobal) &&
                                           (I.Flags & Instruction::Tail);
                                }),
            "Tak fixture must exercise a tail transfer");

#ifndef FEATHER_TYPE_CONTRACTS
    Require(Call("Even", {Value::Number(2048)}).AsBool(), "tail transfer after native budget exhaustion");
#endif

    auto Depth = [&](Vm& Vm, unsigned N)
    {
        return Vm.Call(Vm.GetGlobal("Deep"), {Value::Number(N)}).AsNumber();
    };
    auto Overflow = [&](Vm& Vm)
    {
        try
        {
            Depth(Vm, FrameStack::Limit);
        }
        catch (const std::runtime_error& E)
        {
            Require(std::string_view(E.what()) == "VM call depth exceeded", "wrong overflow error");
            auto Site = Vm.GetFaultLocation();
            Require(Site.has_value(), "missing overflow location");
            return Site->ByteOffset;
        }
        throw std::runtime_error("exceeded VM frame limit");
    };
    Require(Depth(Machine, FrameStack::Limit - 1) == Depth(Interpreter, FrameStack::Limit - 1), "last valid VM frame");
    Require(Overflow(Machine) == Overflow(Interpreter), "wrong overflow site");
    for (auto Name : {"LocalMethodDepth", "PublicMethodDepth"})
    {
        auto MethodOverflow = [&](Vm& M)
        {
            auto Run = [&](unsigned N)
            {
                return M.Call(M.GetGlobal(Name), {Value::Number(N)});
            };
            Require(Run(FrameStack::Limit - 2).AsNumber() == FrameStack::Limit, "last valid method frame");
            try
            {
                Run(FrameStack::Limit - 1);
            }
            catch (const std::runtime_error& E)
            {
                Require(std::string_view(E.what()) == "VM call depth exceeded", "method overflow error");
                return M.GetFaultLocation().value().ByteOffset;
            }
            throw std::runtime_error("missing method frame limit");
        };
        Require(MethodOverflow(Machine) == MethodOverflow(Interpreter), "method overflow location");
    }

    Require(Call("Forward", {Value::Number(3)}).AsNumber() == 6, "initial global target");

    Require(Call("Rebind", {Machine.GetGlobal("AddFive")}).AsNumber() == 68, "rebind during execution");

    auto Box = Machine.AddToRoot(Call("MakeBox", {}));
    auto Setter = Machine.GetGlobal("BumpBox");
    Require(Call("CallThenRead", {Setter, Box.Get()}).AsNumber() == 1, "setter fallback");

    Require(Call("CallThenRead", {Setter, Box.Get()}).AsNumber() == 2, "speculation replayed a visible write");
}

inline void TestCallableValues(Vm& Machine)
{
    auto Call = [&](const char* Name, std::vector<Value> Args)
    {
        try
        {
            return Machine.Call(Machine.GetGlobal(Name), std::move(Args));
        }
        catch (const std::exception& E)
        {
            throw std::runtime_error(std::string(Name) + " " + E.what());
        }
    };
    auto Alternate = [&](Value A, Value B, double Expected)
    {
        auto Result = Call("AlternateCalls", {A, B});
        if (Result.GetType() != ValueType::Number || Result.AsNumber() != Expected)
            throw std::runtime_error("polymorphic callable or capture identity");
    };
    for (const auto& [Factory, Expected] : {std::pair{"MakeBase", 11},
                                            {"MakeSecond", 12},
                                            {"MakeThird", 13},
                                            {"MakeFourth", 14},
                                            {"MakeFifth", 15},
                                            {"MakeSixth", 16}})
    {
        auto Receiver = Machine.AddToRoot(Call(Factory, {}));
        for (unsigned I = 0; I < 3; ++I)
        {
            if (Call("CallValue", {Machine.GetGlobal("ReadPick"), Receiver.Get()}).AsNumber() != Expected)
                throw std::runtime_error("polymorphic Pick target");
        }
    }
    if (!Call("CallValue", {Machine.GetGlobal("ReadPick"), Value::String("wrong")}).IsError())
        throw std::runtime_error("warmed class parameter accepted a string");
    auto Callback = Machine.GetGlobal("NeedsCallback");
    if (Call("CallValue", {Callback, Machine.GetGlobal("PlusOne")}).AsNumber() != 5 ||
        !Call("CallValue", {Callback, Machine.GetGlobal("ReadPick")}).IsError())
        throw std::runtime_error("callable parameter signature");

    auto Num = Machine.AddToRoot(Call("NumberAllocator", {}));
    auto Str = Machine.AddToRoot(Call("StringAllocator", {}));
    for (unsigned I = 0; I < 3; ++I)
    {
        Machine.CollectGarbage();
        for (const auto& [Fn, Input] : {std::pair{Num.Get(), Value::Number(13)}, {Str.Get(), Value::String("ok")}})
        {
            auto A = Call("CallValue", {Fn, Input});
            if (!A.IsScriptObject() || !A.AsScriptObject()->GetArrayElement(0).Equals(Input) ||
                A.AsScriptObject()->GetTypeDescriptor()->Text() !=
                    (Input.IsNumeric() ? "Array<number>" : "Array<string>"))
                throw std::runtime_error("bound closure lost its allocation environment");
        }
    }
    if (!Call("CallValue", {Num.Get(), Value::FromScript(Machine.CreateScriptObject())}).IsError())
        throw std::runtime_error("bound closure lost its cast environment on recovery");

    auto A = Machine.AddToRoot(Call("MakeBase", {})), B = Machine.AddToRoot(Call("MakeBase", {}));
    auto Compare = [&](Value L, Value R, bool Same)
    {
        if (Call("EqualValues", {L, R}).AsBool() != Same || Call("UnequalValues", {L, R}).AsBool() == Same)
            throw std::runtime_error("boxed comparison");
    };
    Compare(A.Get(), A.Get(), true);
    Compare(A.Get(), B.Get(), false);
    Compare(A.Get(), {}, false);
    Compare({}, A.Get(), false);
    Compare({}, {}, true);
    Compare(Value::Number(-0.), Value::Number(0.), true);
    auto Nan = Value::Number(std::numeric_limits<double>::quiet_NaN());
    Compare(Nan, Nan, false);
    Compare(Value::String(std::string(128, 'x')), Value::String(std::string(128, 'x')), true);
    Compare(Value::Byte(2), Value::Number(2.), true);
    Compare(Callback, Callback, true);
    Compare(Callback, Machine.GetGlobal("ReadPick"), false);
    Compare(A.Get(), Callback, false);

    if (Call("OrderedValue", {}).AsNumber() != 6)
        throw std::runtime_error("argument evaluation changed the selected target");
    auto Default = Machine.GetGlobal("DefaultValue");
    if (Call("CallZero", {Default}).AsNumber() != 7 || Call("CallTwo", {Default}).AsNumber() != 5)
        throw std::runtime_error("dynamic call did not preserve arity semantics");
#ifndef FEATHER_TYPE_CONTRACTS
    if (Call("TailThroughValue", {Machine.GetGlobal("TailThroughValue"), Value::Number(2048)}).AsNumber() != 17)
        throw std::runtime_error("dynamic tail frame reuse");
#endif
    Alternate(Machine.GetGlobal("PlusOne"), Machine.GetGlobal("PlusThree"), 501500);
    auto First = Machine.AddToRoot(Call("MakeOffset", {Value::Number(7)}));
    auto Second = Machine.AddToRoot(Call("MakeOffset", {Value::Number(31)}));
    Alternate(First.Get(), Second.Get(), 518500);
    auto Read = Machine.AddToRoot(Call("ReadCapturedCell", {Value::Number(17)}));
    Machine.CollectGarbage();
    auto Result = Call("CallValue", {Read.Get(), Value::Number(4)});
    if (Result.GetType() != ValueType::Number || Result.AsNumber() != 21)
        throw std::runtime_error("closure lost captured heap object after GC");
    if (!Call("CallValue", {First.Get(), Value::String("invalid")}).IsError())
        throw std::runtime_error("callable accepted invalid argument");
}

using FrameTrace = std::vector<std::pair<std::string, size_t>>;

// Wrap a real generated region. Check the transition before the host can
// dispatch another instruction or unwind the script frames.
struct NativeFrameProbe
{
    static inline uint32_t Exit;
    static inline unsigned Visits;
    static inline bool Grew, Collected, CollectAtEntry;
    static inline FrameTrace Fault;

    template <class Enter> static uint32_t Run(FeatherNativeActivation* Activation, Enter Region)
    {
        ++Visits;
        auto& [Machine, Execution] = *Activation->Context;
        const auto Capacity = Execution.Values.capacity();
        const auto Collections = Machine.GetGcStatistics().CollectionCount;
        if (CollectAtEntry)
        {
            const auto Threshold = Machine.GetGcStatistics().NextCollectionObjectCount;
            while (Machine.GetScriptObjectCount() < Threshold)
                Machine.CreateScriptObject();
        }
        Exit = Region();
        // Multiple reallocations can recycle the entry address. Capacity records growth across all of them.
        Grew = Execution.Values.capacity() > Capacity;
        Collected = Collections < Machine.GetGcStatistics().CollectionCount;
        Fault.clear();
        if (Execution.NativeException || Exit == FEATHER_NATIVE_TRANSFER)
            for (auto N = Execution.Frames.size(); N > 0; --N)
            {
                const auto& Frame = Execution.Frames[N - 1];
                Fault.emplace_back(Frame.Runtime->Body->DebugName, Frame.SitePc());
            }
        return Exit;
    }
};

template <class WithProbe> void TestOpenObjectGuard(Vm& Machine, WithProbe Observe)
{
    auto Point = Machine.AddToRoot(Machine.Call(Machine.GetGlobal("MakePoint"), {}));
    auto Cast = Machine.GetGlobal("CastOpen");
    Machine.Call(Cast, {Point.Get()});
    const auto& Fn = FunctionObject::FromObject(Cast.AsObject())->Runtime;
    auto Check = [&](const Value& Input, bool Accepted)
    {
        NativeFrameProbe::Exit = FEATHER_NATIVE_TRANSFER;
        Value Result;
        Observe(Fn, 0, [&] { Result = Machine.Call(Cast, {Input}); });
        auto Exit = NativeFrameProbe::Exit;
        if (!Accepted && Exit == FEATHER_NATIVE_ERROR_EXIT)
        {
            // Native error channel exited without interpreter frame reconstruction.
        }
        else if (Accepted && Exit == FEATHER_NATIVE_RETURN_EXIT)
        {
            // Native return channel returned without hitting bytecode Return PC.
        }
        else if (Exit >= Fn.Body->Code.size() || Fn.Code[Exit].Code != (Accepted ? Op::Return : Op::Cast))
            throw std::runtime_error("unexpected native exit for object cast");
        if (Accepted
                ? !Result.Equals(Input)
                : !Result.IsError() || static_cast<ErrorObject*>(Result.AsObject())->GetMessage() != "expected object")
            throw std::runtime_error("incorrect object cast result");
    };
    Check(Point.Get(), true);
    auto Items = Machine.AddToRoot(Value::FromScript(Machine.CreateArray()));
    Items.Get().AsScriptObject()->AppendArray(Point.Get());
    auto Read = Machine.GetGlobal("ReadOpenAt");
    Machine.Call(Read, {Items.Get()}); // Fill the global binding and the callee's field cache.
    const auto& Caller = FunctionObject::FromObject(Read.AsObject())->Runtime;
    NativeFrameProbe::Exit = FEATHER_NATIVE_TRANSFER;
    Observe(Caller, 0,
            [&]
            {
                if (Machine.Call(Read, {Items.Get()}).AsNumber() != 2)
                    throw std::runtime_error("open argument field");
            });
    if (NativeFrameProbe::Exit != FEATHER_NATIVE_RETURN_EXIT &&
        (NativeFrameProbe::Exit >= Caller.Body->Code.size() || Caller.Code[NativeFrameProbe::Exit].Code != Op::Return))
        throw std::runtime_error("open argument left native caller at PC " + std::to_string(NativeFrameProbe::Exit));
    for (unsigned I = 0; I <= ObjectShape::MaxFields; ++I)
        Point.Get().AsScriptObject()->SetRawString(std::to_string(I), Value::Number(I));
    Check(Point.Get(), true);
    Check(Items.Get(), false);
    Check(Machine.Call(Machine.GetGlobal("MakeBase"), {}), false);
    Check(Cast, false);
    Check(ByteBufferLibrary(Machine).Create("abc"), false);
    Check(Value{}, true);
    for (auto Bad : {Value::Number(1), Value::Byte(1), Value::Bool(false), Value::String("x")})
        Check(Bad, false);
}

// Instrument a real activation. Reaching Return from PC zero in one native
// entry proves the site committed and continued without an interpreter step.
template <class WithProbe> void TestSiteOperations(Vm& Machine, WithProbe Observe, bool WholeEntry = true)
{
    auto Call = [&](const char* Name, std::vector<Value> Args = {})
    {
        return Machine.Call(Machine.GetGlobal(Name), std::move(Args));
    };
    auto Check = [](bool Ok, const char* Message)
    {
        if (!Ok)
            throw std::runtime_error(Message);
    };
    auto Flags = Machine.AddToRoot(Call("BoolCells"));
    auto* Cells = Flags.Get().AsScriptObject();
    Cells->SwapArrayElements(0, 1);
    Check(Cells->GetArrayLength() == 3 && !Cells->GetArrayElement(0).AsBool() && Cells->GetArrayElement(1).AsBool() &&
              Cells->GetArrayElement(2).AsBool(),
          "compact slice and swap");
    Check(Cells->SetRaw(Value::Number(1), Value::Number(1)).IsError() && Cells->GetArrayElement(1).AsBool(),
          "rejected compact write changed cell");
    for (double Index : {-1., 0.5, 3.})
        Check(Call("BoolIndex", {Flags.Get(), Value::Number(Index)}).IsError(), "compact index accepted");
    auto Fixed = Machine.AddToRoot(Call("MakeHolder"));
    for (auto Name : {"MakeBase", "MakeSecond"})
    {
        auto Child = Machine.AddToRoot(Call(Name));
        for (unsigned J = 0; J < 2; ++J)
            Check(Call("StoreFixedChild", {Fixed.Get(), Child.Get()}).Equals(Child.Get()), "fixed class store refill");
        auto Rejected = Call("StoreFixedChild", {Fixed.Get(), Fixed.Get()});
        Check(Rejected.IsError() && Fixed.Get().AsScriptObject()->GetRaw(Value::String("child"))->Equals(Child.Get()),
              "fixed field changed after a rejected write");
    }
    auto Direct = [&](const char* Name, std::vector<Value> Args, bool Collect = false)
    {
        const auto& F = FunctionObject::FromObject(Machine.GetGlobal(Name).AsObject())->Runtime;
        NativeFrameProbe::Exit = FEATHER_NATIVE_TRANSFER;
        NativeFrameProbe::CollectAtEntry = Collect;
        Value Result;
        auto Collections = Machine.GetGcStatistics().CollectionCount;
        Observe(F, 0, [&] { Result = Call(Name, std::move(Args)); });
        NativeFrameProbe::CollectAtEntry = false;
        if (WholeEntry)
            Check(NativeFrameProbe::Exit == FEATHER_NATIVE_RETURN_EXIT ||
                      (NativeFrameProbe::Exit < F.Body->Code.size() && F.Code[NativeFrameProbe::Exit].Code == Op::Return),
                  Name);
        Check(!Collect ||
                  (WholeEntry ? NativeFrameProbe::Collected : Machine.GetGcStatistics().CollectionCount > Collections),
              "allocating site did not service pending GC");
        return Result;
    };

    Call("NewDefault"); // Compile the entry before installing the JIT probe.
    auto Instance = Direct("NewDefault", {}, true);
    Check(Instance.AsScriptObject()->GetRaw(Value::String("n"))->AsNumber() == 37 &&
              Instance.AsScriptObject()->GetRaw(Value::String("label"))->AsString() == "initialized",
          "default constructor lost field initializers");
    auto Buffer = Call("ApplyClass", {Machine.GetGlobal("ByteBuffer")});
    auto* Bytes = ByteBufferData(Buffer);
    Check(Bytes && *Bytes == std::string(7, '\0'), "native constructor arguments and result");
    auto Invalid = Call("InvalidConstruction");
    Check(Invalid.IsError() &&
              static_cast<ErrorObject*>(Invalid.AsObject())->GetMessage() == "invalid class construction",
          "class callable accepted constructor arguments");

    const std::string Prefix(96, 'p');
    std::vector<Value> Strings{Value::String(Prefix), Value::String("left"), Value::String("right")};
    Call("JoinThree", Strings);
    Check(Direct("JoinThree", Strings, true).AsString() == Prefix + "leftright", "concat roots and interior resume");

    std::vector<Value> Pair{Value::String(Prefix), Value::String("tail")};
    Call("JoinPair", Pair);
    Check(Direct("JoinPair", Pair, true).AsString() == Prefix + "tail", "binary concatenation at a GC point");
    const auto Text = Value::String(Prefix + "雪!");
    auto Snow = Value::String("雪");
    Call("FindText", {Text, Snow, Value::Number(0)});
    Check(Direct("FindText", {Text, Snow, Value::Number(96)}).AsNumber() == 96, "UTF-8 search byte offset");
    Check(Direct("FindText", {Text, Snow, Value::Number(97)}).AsNumber() == -1, "search inside UTF-8 sequence");
    Call("LastText", {Text, Snow});
    Check(Direct("LastText", {Text, Value::String("")}).AsNumber() == 100, "omitted reverse search offset");
    for (double Index : {-1., 0.5, 101.})
    {
        auto Error = Call("FindText", {Text, Snow, Value::Number(Index)});
        Check(Error.IsError() &&
                  static_cast<ErrorObject*>(Error.AsObject())->GetMessage() ==
                      "string.IndexOf byte range out of bounds" &&
                  Machine.GetErrorLocation(Error).has_value(),
              "search fault message and source");
    }
    Call("SliceBytes", {Text, Value::Number(0), Value::Number(1)});
    Check(Direct("SliceBytes", {Text, Value::Number(96), Value::Number(3)}, true).AsString() == "雪",
          "UTF-8 slice across GC");
    Call("SliceSuffix", {Text, Value::Number(0)});
    Check(Direct("SliceSuffix", {Text, Value::Number(96)}).AsString() == "雪!", "one-argument substring");
    for (double Index : {97., -1., 0.5, 101.})
    {
        auto Error = Call("SliceSuffix", {Text, Value::Number(Index)});
        auto Message = Index == 97. ? "string.Substring requires an in-range UTF-8 byte range"
                                    : "string.Substring byte range out of bounds";
        Check(Error.IsError() && static_cast<ErrorObject*>(Error.AsObject())->GetMessage() == Message &&
                  Machine.GetErrorLocation(Error).has_value(),
              "substring fault message and source");
    }

    Check(Call("CheckArrayEnvironments").AsBool(), "array site reused another type environment");
    Call("EmptyBoolArray");
    auto Empty = Machine.AddToRoot(Direct("EmptyBoolArray", {}));
    auto Untyped = Machine.AddToRoot(Value::FromScript(Machine.CreateArray()));
    for (auto Name : {"IsBoolArray", "IsAnyArray"})
    {
        Call(Name, {Empty.Get()});
        Check(Direct(Name, {Empty.Get()}).AsBool() && !Direct(Name, {Value::Number(1)}).AsBool() &&
                  !Direct(Name, {Value{}}).AsBool() && !Direct(Name, {Fixed.Get()}).AsBool(),
              Name);
        Check(Direct(Name, {Untyped.Get()}).AsBool() == (std::string_view(Name) == "IsAnyArray"), Name);
    }

    auto Dictionary = Machine.AddToRoot(Value::FromScript(Machine.CreateScriptObject()));
    auto* Map = Dictionary.Get().AsScriptObject();
    for (unsigned N = 0; N <= ObjectShape::MaxFields; ++N)
        Map->SetRaw(Value::String(std::to_string(N)), Value::Number(N));
    // The operand-only ABI also works without an active frame or published register window.
    Machine.CollectGarbage();
    ExecutionState State;
    NativeContext Context{Machine, State};
    FeatherNativeActivation Activation{&Context, 0};
    const auto& Abi = *FeatherGetRuntimeAbi();
    auto Bits = [&](const Value& V)
    {
        return Machine.ImportValue(V).Bits;
    };
    auto Left = Bits(Value::String("leaf.")), Right = Bits(Value::String("probe"));
    Check(Abi.TryConcat(&Activation, Left, Right) == UINT64_MAX, "intern miss must defer allocation");
    auto EmptyText = Bits(Value::String("")), LongText = Bits(Text);
    Check(Abi.TryConcat(&Activation, EmptyText, LongText) == LongText &&
              Abi.TryConcat(&Activation, LongText, EmptyText) == LongText,
          "empty string identity");
    Check(Abi.Substring(&Activation, LongText, VmValue::FromNumber(0).Bits, 0, false) == LongText,
          "full substring identity");
    auto Joined = Bits(Value::String("leaf.probe"));
    Check(Abi.TryConcat(&Activation, Left, Right) == Joined, "intern hit");
    auto Receiver = Bits(Dictionary.Get()), ZeroKey = Bits(Value::String("0"));
    Check(!Abi.LookupStringSlot(&Activation, Receiver, Joined) && !Map->GetRaw(Value::String("leaf.probe")),
          "leaf inserted a dictionary key");
    auto* Slot = Abi.LookupStringSlot(&Activation, Receiver, ZeroKey);
    Check(Slot && *Slot == Bits(Value::Number(0)), "existing dictionary slot");

    auto Key = Value::String("new key");
    Call("StoreAndRead", {Dictionary.Get(), Value::String("warm"), Value::Number(0)});
    for (double N : {12., 34.})
        Check(Direct("StoreAndRead", {Dictionary.Get(), Key, Value::Number(N)}).AsNumber() == N &&
                  Map->GetRaw(Key)->AsNumber() == N,
              "dictionary insert and overwrite");
    const auto LongKey = Value::String(std::string(96, 'k'));
    Map->SetRaw(LongKey, Value::Number(40));
    auto First = Machine.ImportValue(LongKey), Equal = Machine.ImportValue(Value::String(LongKey.AsString()));
    Check(First.StringBox() != Equal.StringBox() &&
              Abi.LookupStringSlot(&Activation, Receiver, First.Bits) ==
                  Abi.LookupStringSlot(&Activation, Receiver, Equal.Bits) &&
              Abi.LookupStringSlot(&Activation, Receiver, First.Bits),
          "equal non-interned dictionary keys");
    Call("BumpDictionary", {Dictionary.Get(), LongKey});
    Check(Direct("BumpDictionary", {Dictionary.Get(), LongKey}).AsNumber() == 42, "reused dictionary slot");
    auto Grow = Machine.GetGlobal("GrowDictionary");
    Check(Call("AcrossDictionaryCall", {Dictionary.Get(), LongKey, Grow}).AsNumber() == 43 &&
              Map->GetRaw(Value::Number(511))->AsNumber() == 511,
          "dictionary slot across growth");
    const auto Absent = Value::String("absent");
    auto MissArgs = std::vector<Value>{Dictionary.Get(), Key, Absent};
    Call("StoreThenMiss", MissArgs);
    const auto& Faulting = FunctionObject::FromObject(Machine.GetGlobal("StoreThenMiss").AsObject())->Runtime;
    auto Read = std::ranges::find(Faulting.Body->Code, Op::GetIndex, &Instruction::Code);
    Check(Read != Faulting.Body->Code.end(), "missing dictionary read in fault fixture");
    Map->SetRaw(Key, Value::Number(0));
    Value Missing;
    Observe(Faulting, 0, [&] { Missing = Call("StoreThenMiss", MissArgs); });
    Check((!WholeEntry ||
           (NativeFrameProbe::Exit == FEATHER_NATIVE_TRANSFER && !NativeFrameProbe::Fault.empty() &&
            NativeFrameProbe::Fault.front().second == static_cast<size_t>(Read - Faulting.Body->Code.begin()))) &&
              Map->GetRaw(Key)->AsNumber() == 42 && !Map->GetRaw(Absent),
          "fault after committed dictionary store");
    Check(Missing.IsError() && static_cast<ErrorObject*>(Missing.AsObject())->GetMessage() == "member does not exist" &&
              Machine.GetErrorLocation(Missing).has_value(),
          "dictionary miss fault and source");
    Check(Call("StoreAndRead", {Dictionary.Get(), Value::Number(9), Value::Number(71)}).AsNumber() == 71,
          "numeric dictionary fallback");
    Check(Call("ReadKey", {Value::Number(7), Key}).IsError(), "non-object getter fallback");
    Check(Call("StoreAndRead", {Value::Bool(true), Key, Value::Number(1)}).IsError(), "non-object setter fallback");

    auto Array = Machine.AddToRoot(Value::FromScript(Machine.CreateArray()));
    auto* Items = Array.Get().AsScriptObject();
    Items->AppendArray(Value::Number(0));
    Call("AppendAt", {Array.Get(), Value::Number(0), Value::Number(1)});
    for (unsigned N = 2; N <= 65; ++N)
    {
        Check(Direct("AppendAt", {Array.Get(), Value::Number(N - 1), Value::Number(N)}).AsNumber() == 2 * N - 1 &&
                  Items->GetArrayLength() == N + 1,
              "append once and reload array bounds and data");
    }
    Call("AddResult", {Array.Get(), Value::Number(1)});
    Check(Direct("AddResult", {Array.Get(), Value::Number(2)}).AsBool(), "prepared Add result");
    auto Other = Machine.AddToRoot(Call("MakeOtherAdd"));
    Check(Call("AddResult", {Other.Get(), Value::Number(5)}).AsNumber() == 5 &&
              Other.Get().AsScriptObject()->GetRaw(Value::String("count"))->AsNumber() == 5,
          "shadowed Add");
    auto Holder = Machine.AddToRoot(Value::FromScript(Machine.CreateScriptObject()));
    Holder.Get().AsScriptObject()->SetRaw(Value::String("Add"), *Items->GetRaw(Value::String("RemoveAt")));
    const auto Length = Items->GetArrayLength();
    Check(Call("AddResult", {Holder.Get(), Value::Number(0)}).AsBool() && Items->GetArrayLength() == Length - 1,
          "callable field Add must run exactly once");
}

// Run on independent receivers so a barrier on one store cannot hide a missing barrier on another.
template <class WithProbe> void TestGenerationalStores(Vm& Machine, WithProbe Observe)
{
    auto Call = [&](const char* Name, std::vector<Value> Args = {})
    {
        return Machine.Call(Machine.GetGlobal(Name), std::move(Args));
    };
    for (auto Kind : {"dynamic", "class", "index", "dictionary", "append", "typed append", "closure"})
    {
        const auto Path = std::string_view(Kind);
        const bool Indexed = Path == "index" || Path == "append" || Path == "typed append" || Path == "closure";
        auto Receiver = Machine.AddToRoot(
            Path == "typed append" ? Call("BoxedOwner")
            : Path == "class"      ? Call("MakeHolder")
                                   : Value::FromScript(Indexed ? Machine.CreateArray() : Machine.CreateScriptObject()));
        auto* Object = Receiver.Get().AsScriptObject();
        if (Indexed)
            Object->AppendArray({});
        if (Path == "dictionary")
            for (unsigned I = 0; I <= ObjectShape::MaxFields; ++I)
                Object->SetRaw(Value::Number(I), {});
        auto Target = Machine.AddToRoot(Path == "closure" ? Call("MakeCellWriter", {Receiver.Get()}) : Receiver.Get());
        auto Name = Path == "closure"        ? "CallValue"
                    : Path == "typed append" ? "BoxedAppend"
                    : Path == "append"       ? "AddResult"
                    : Path == "dictionary"   ? "StoreDictionary"
                    : Indexed                ? "StoreAndRead"
                                             : "StoreChild";
        auto Key = Indexed ? Value::Number(0) : Value::String("child");
        auto Args = [&](Value Child)
        {
            if (Path == "index" || Path == "dictionary")
                return std::vector<Value>{Receiver.Get(), Key, Child};
            return std::vector<Value>{Target.Get(), Child};
        };
        if (Call(Name, Args(Call("MakeBase"))).IsError())
            throw std::runtime_error(std::string("GC store warmup: ") + Kind);
        Machine.CollectGarbage();
        auto Child = Call("MakeBase");
        auto Store = [&]
        {
            if (Call(Name, Args(Child)).IsError())
                throw std::runtime_error(Kind);
        };
        if constexpr (std::is_same_v<WithProbe, std::nullptr_t>)
            Store();
        else
        {
            const auto& F = FunctionObject::FromObject(Machine.GetGlobal(Name).AsObject())->Runtime;
            NativeFrameProbe::Exit = FEATHER_NATIVE_TRANSFER;
            Observe(F, 0, Store);
            if (NativeFrameProbe::Exit != FEATHER_NATIVE_RETURN_EXIT &&
                (NativeFrameProbe::Exit >= F.Body->Code.size() || F.Code[NativeFrameProbe::Exit].Code != Op::Return))
                throw std::runtime_error(std::string("GC store left native code: ") + Kind);
        }
        auto Before = Machine.GetGcStatistics();
        while (Machine.GetScriptObjectCount() < Before.NextCollectionObjectCount)
            Machine.CreateScriptObject();
        Call("Loop");
        if (Machine.GetGcStatistics().MinorCollectionCount != Before.MinorCollectionCount + 1)
            throw std::runtime_error("store test missed minor collection");
        Machine.ValidateOwnedValue(Child);
        auto Actual = (Path == "append" || Path == "typed append")
                          ? Object->GetArrayElement(Object->GetArrayLength() - 1)
                          : Object->GetRaw(Key).value();
        if (!Child.Equals(Actual))
            throw std::runtime_error(Kind);
    }
}

template <class WithProbe> void TestNativeFrames(Vm& Machine, Vm& Reference, WithProbe Observe)
{
    auto Require = [](bool Ok, const char* Message)
    {
        if (!Ok)
            throw std::runtime_error(Message);
    };
    auto Run = [](Vm& M, const char* Name, std::vector<Value> Args)
    {
        return M.Call(M.GetGlobal(Name), std::move(Args));
    };
    auto Function = [&](const char* Name) -> const FunctionRuntime&
    {
        return FunctionObject::FromObject(Machine.GetGlobal(Name).AsObject())->Runtime;
    };
    // Alternate substitutions at the same call site. The callee never invokes
    // the predicate, so a wrong signature must fail at the argument boundary.
    for (auto* M : {&Reference, &Machine})
    {
        auto Numbers = M->AddToRoot(Run(*M, "NumberCallbacks", {}));
        auto Strings = M->AddToRoot(Run(*M, "StringCallbacks", {}));
        auto Number = M->GetGlobal("NumberPredicate"), String = M->GetGlobal("StringPredicate");
        for (unsigned J = 0; J < 4; ++J)
        {
            Require(Run(*M, "PassPredicate", {Numbers.Get(), Number}).AsBool() &&
                        Run(*M, "PassPredicate", {Strings.Get(), Number}).IsError() &&
                        Run(*M, "PassPredicate", {Strings.Get(), String}).AsBool() &&
                        Run(*M, "PassPredicate", {Numbers.Get(), String}).IsError(),
                    "stale generic callback signature");
        }
        Require(Run(*M, "IndirectArgument", {M->GetGlobal("MismatchedEntry"), Value{}}).IsError(),
                "a declared signature bypassed a different executable parameter");
        auto Inspect = M->GetGlobal("InspectScalarBase");
        Require(Run(*M, "UncheckedArgument", {Inspect, Value{}}).AsNumber() == 0 &&
                    Run(*M, "UncheckedArgument", {Inspect, Value::Number(1)}).IsError(),
                "unchecked indirect argument");
    }
    for (auto Factory : {"NumberCallbacks", "StringCallbacks"})
    {
        auto Test = [&](Vm& M)
        {
            auto Owner = M.AddToRoot(Run(M, Factory, {}));
            auto ValueToMatch =
                std::string_view(Factory) == "NumberCallbacks" ? Value::Number(8) : Value::String("bound");
            for (unsigned J = 0; J < 3; ++J)
                Require(Run(M, "BoundMatch", {Owner.Get(), ValueToMatch}).AsBool(), "bound generic predicate");
            return std::string_view(Factory) == "NumberCallbacks"
                       ? Run(M, "BoundMatch", {Owner.Get(), Value::String("invalid")})
                       : Value{};
        };
        auto Expected = Test(Reference), Actual = Test(Machine);
        if (std::string_view(Factory) == "NumberCallbacks")
            Require(Expected.IsError() && Actual.IsError() &&
                        Reference.GetErrorLocation(Expected).value().ByteOffset ==
                            Machine.GetErrorLocation(Actual).value().ByteOffset,
                    "bound generic predicate fault");
    }
    Run(Machine, "FrameOwner", {Value::Number(1)});
    const auto& Owner = Function("FrameOwner");
    auto New = std::ranges::find(Owner.Body->Code, Op::NewInstance, &Instruction::Code);
    Require(New != Owner.Body->Code.end(), "missing frame owner allocation");
    NativeFrameProbe::Exit = FEATHER_NATIVE_TRANSFER;
    const auto Collections = Machine.GetGcStatistics().CollectionCount;
    Observe(
        Owner, 0, [&]
        { Require(Run(Machine, "FrameOwner", {Value::Number(50)}).AsNumber() == 276, "caller heap root after GC"); });
    if (NativeFrameProbe::Exit == FEATHER_NATIVE_TRANSFER)
    {
        Require(NativeFrameProbe::Fault.size() == 52 && NativeFrameProbe::Fault.front().first == "FrameDeep" &&
                    NativeFrameProbe::Fault.back().first == "FrameOwner",
                "cold recursive chain not materialized");
    }
    else
    {
        Require(NativeFrameProbe::Exit == FEATHER_NATIVE_RETURN_EXIT ||
                    (NativeFrameProbe::Exit < Owner.Body->Code.size() &&
                     Owner.Code[NativeFrameProbe::Exit].Code == Op::Return),
                "native caller did not resume at return");
    }
    if (NativeFrameProbe::Exit == FEATHER_NATIVE_TRANSFER)
        Require(NativeFrameProbe::Grew, "reconstructed nested frames did not grow the register window");
    Require(Machine.GetGcStatistics().CollectionCount > Collections, "nested allocations did not collect");

    std::vector<Value> Args(12, Value::Number(0));
    for (Vm* M : {&Reference, &Machine})
    {
        Args[0] = Value::Number(FrameStack::Limit - 1);
        Require(Run(*M, "FrameDeep", Args).AsNumber() == 192 + FrameStack::Limit - 1, "1024 real frames");
    }
    auto Overflow = [&](Vm& M)
    {
        Args[0] = Value::Number(FrameStack::Limit);
        try
        {
            Run(M, "FrameDeep", Args);
        }
        catch (const std::runtime_error& E)
        {
            Require(std::string_view(E.what()) == "VM call depth exceeded", "real frame overflow");
            return M.GetFaultLocation().value().ByteOffset;
        }
        throw std::runtime_error("accepted 1025 real frames");
    };
    Require(Overflow(Machine) == Overflow(Reference), "real frame overflow location");

    auto Error = Value::String("framed");
    Require(Run(Machine, "FrameCatch", {Error}).AsString() == "framed", "native caller catch");
#if FEATHER_ENABLE_DEBUGGER
    struct ErrorTrace final : VmDebugController
    {
        FrameTrace Frames;

        void OnSafePoint(const VmDebugContext&) override
        {
        }

        void OnExecutionFinished(bool) override
        {
        }

        void OnError(const VmDebugContext& C, const Value&, DebugErrorOrigin) override
        {
            for (size_t I = 0; I < C.GetFrameCount(); ++I)
            {
                auto F = C.GetFrame(I, false);
                Frames.emplace_back(F.FunctionName, F.Pc);
            }
        }
    };

    Run(Machine, "BoolBounds", {Value::Number(0)});
    auto Trace = std::make_shared<ErrorTrace>();
    Reference.SetDebugController(Trace);
    auto Bounds = Run(Reference, "BoolBounds", {Value::Number(0)});
    Reference.SetDebugController(nullptr);
    auto Visits = NativeFrameProbe::Visits;
    Observe(Function("BoolBounds"), 0,
            [&]
            {
                auto Actual = Run(Machine, "BoolBounds", {Value::Number(0)});
                Require(Actual.IsError() && Bounds.IsError() &&
                            Machine.GetErrorLocation(Actual).value().ByteOffset ==
                                Reference.GetErrorLocation(Bounds).value().ByteOffset,
                        "compact bounds error location");
            });
    Require(NativeFrameProbe::Visits > Visits && Trace->Frames.size() == 1 &&
                ((NativeFrameProbe::Exit == FEATHER_NATIVE_ERROR_EXIT && NativeFrameProbe::Fault.empty()) ||
                 (NativeFrameProbe::Exit == FEATHER_NATIVE_TRANSFER
                      ? Trace->Frames == NativeFrameProbe::Fault
                      : Trace->Frames.front().second == NativeFrameProbe::Exit)),
            "compact bounds error PC");
    Trace->Frames.clear();
    Reference.SetDebugController(Trace);
    auto Expected = Run(Reference, "FrameThrowOuter", {Error});
    Reference.SetDebugController(nullptr);
    Observe(Function("FrameThrowOuter"), 0,
            [&]
            {
                auto Actual = Run(Machine, "FrameThrowOuter", {Error});
                Require(Actual.IsError() && Machine.GetErrorLocation(Actual).value().ByteOffset ==
                                                Reference.GetErrorLocation(Expected).value().ByteOffset,
                        "uncaught framed throw location");
            });
    if (NativeFrameProbe::Exit == FEATHER_NATIVE_ERROR_EXIT)
        Require(NativeFrameProbe::Fault.empty(), "native error exit reconstructed VM frames");
    else
        Require(Trace->Frames.size() == 3 && NativeFrameProbe::Fault.size() == 3 &&
                    NativeFrameProbe::Fault[0].first == Trace->Frames[0].first &&
                    NativeFrameProbe::Fault[0].second <= Trace->Frames[0].second &&
                    NativeFrameProbe::Fault[1] == Trace->Frames[1] &&
                    NativeFrameProbe::Fault[2] == Trace->Frames[2],
                "uncaught framed stack trace");
    for (auto Name : {"DefaultFaultCaller", "FaultCallback"})
    {
        std::vector<Value> Args{Value::String("worker fault")};
        Run(Machine, Name, Args);
        Trace->Frames.clear();
        Reference.SetDebugController(Trace);
        auto Error = Run(Reference, Name, Args);
        Reference.SetDebugController(nullptr);
        Observe(Function(Name), 0,
                [&]
                {
                    auto Actual = Run(Machine, Name, Args);
                    Require(Actual.IsError() && Error.IsError() &&
                                Machine.GetErrorLocation(Actual).value().ByteOffset ==
                                    Reference.GetErrorLocation(Error).value().ByteOffset,
                            "worker fault source");
                });
        if (NativeFrameProbe::Exit == FEATHER_NATIVE_ERROR_EXIT)
            Require(NativeFrameProbe::Fault.empty(), "worker native error exit reconstructed VM frames");
        else if (Trace->Frames.empty() || Trace->Frames != NativeFrameProbe::Fault)
        {
            std::string Difference = Name;
            for (const auto& [Function, Pc] : Trace->Frames)
                Difference += " ref=" + Function + "." + std::to_string(Pc);
            for (const auto& [Function, Pc] : NativeFrameProbe::Fault)
                Difference += " native=" + Function + "." + std::to_string(Pc);
            throw std::runtime_error(Difference + " exit=" + std::to_string(NativeFrameProbe::Exit));
        }
    }
    for (auto Name : {"LocalMethodDepth", "PublicMethodDepth"})
    {
        Run(Machine, Name, {Value::Number(6), Value::Number(1)});
        Trace->Frames.clear();
        Reference.SetDebugController(Trace);
        auto Expected = Run(Reference, Name, {Value::Number(6), Value::Number(-1)});
        Reference.SetDebugController(nullptr);
        Observe(Function(Name), 0,
                [&]
                {
                    auto Actual = Run(Machine, Name, {Value::Number(6), Value::Number(-1)});
                    Require(Actual.IsError() && Expected.IsError() &&
                                Machine.GetErrorLocation(Actual).value().ByteOffset ==
                                    Reference.GetErrorLocation(Expected).value().ByteOffset,
                            "recursive method fault location");
                });
        if (NativeFrameProbe::Exit == FEATHER_NATIVE_ERROR_EXIT)
            Require(NativeFrameProbe::Fault.empty(), "recursive method native error exit reconstructed VM frames");
        else
            Require(Trace->Frames.size() == 8 && Trace->Frames == NativeFrameProbe::Fault,
                    "recursive method stack trace");
    }
#endif

    for (unsigned N = 0; N < 2; ++N)
    {
        Require(Run(Machine, "FrameField", {}).AsNumber() == 10, "callable field and discarded result");
        Require(Run(Machine, "FramePropertyCall", {Value::Number(7)}).AsNumber() == 15,
                "constructor, method and index setter continuation");
    }
    auto Box = Machine.AddToRoot(Run(Machine, "MakeBox", {}));
#ifdef FEATHER_TYPE_CONTRACTS
    constexpr unsigned TailDepth = 32;
#else
    constexpr unsigned TailDepth = 2 * FrameStack::Limit;
#endif
    Require(Run(Machine, "FrameTail", {Box.Get(), Value::Number(TailDepth)}).AsNumber() == 0,
            "effectful tail transfer");
}
} // namespace Feather
