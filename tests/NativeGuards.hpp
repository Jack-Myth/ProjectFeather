#pragma once
#include "../src/Vm/Internal.h"
#include <Feather/ByteBuffer.h>
#include "../src/Codegen/Analysis.h"
#include <cmath>

namespace Feather {
// Check the exact native exit as well as the result. An interpreter replay
// can produce the right answer while hiding a missed probe or a lost leaf.
template<class Enter>
void TestNativeGuards(Vm& Machine, Enter RunNative) {
    auto Require = [](bool Ok, const char* Message) {
        if (!Ok) throw std::runtime_error(Message);
    };
    auto Function = [&](const char* Name) -> const FunctionRuntime& {
        return FunctionObject::FromObject(Machine.GetGlobal(Name).AsObject())->Runtime;
    };
    auto Site = [&](const FunctionRuntime& F, Op Code) {
        auto It = std::ranges::find(F.Body->Code, Code, &Instruction::Code);
        Require(It != F.Body->Code.end(), "missing guard fixture opcode");
        return static_cast<uint32_t>(It - F.Body->Code.begin());
    };

    std::vector<RootHandle> Receivers;
    auto Dispatch = Machine.GetGlobal("Dispatch");
    for (auto Name : {"MakeBase", "MakeSecond", "MakeThird", "MakeFourth"}) {
        Receivers.push_back(Machine.AddToRoot(Machine.Call(Machine.GetGlobal(Name))));
        auto Value = Machine.Call(Dispatch, {Receivers.back().Get()});
        Require(Value.AsNumber() == Receivers.size(), "cold method refill");
    }
    const auto& F = Function("Dispatch");
    Site(F, Op::CheckType);
    Site(F, Op::ResolveMethod);
    for (unsigned N = 0; N < Receivers.size(); ++N) {
        std::vector<VmValue> Slots(F.RegisterCount);
        Slots[0] = Machine.ImportValue(Receivers[N].Get());
        VmValue Result;
        auto Exit = RunNative(F, 0, Slots.data(), Result);
#ifdef FEATHER_TYPE_CONTRACTS
        // Pick has a class-typed implicit receiver. The VM checks that
        // contract after the native cast and method lookup have succeeded.
        Require(F.Code[Exit].Code == Op::CallMethod &&
                Slots[F.Code[Exit].BC.B + 1].Bits == Slots[0].Bits, "typed method call fallback");
#else
        Require(F.Code[Exit].Code == Op::Return && Result.AsNumber() == N + 1,
                "four-way cast, method probe and adjacent leaf call");
#endif
    }

    for (auto [Name, Good] : {std::pair{"CastNumber", Value::Number(NAN)}, {"CastByte", Value::Byte(255)},
                              {"CastBool", Value::Bool(false)}, {"CastNull", Value{}}, {"CastString", Value::String("key")}}) {
        auto Fn = Machine.GetGlobal(Name);
        Require(!Machine.Call(Fn, {Good}).IsError(), Name);
        const auto& Cast = Function(Name);
        auto Pc = Site(Cast, Op::CheckType);
        std::vector<VmValue> Slots(Cast.RegisterCount);
        auto& Input = Slots[Cast.Code[Pc].A];
        Input = Machine.ImportValue(Good);
        VmValue Result;
        auto Exit = RunNative(Cast, Pc, Slots.data(), Result);
        Require(Cast.Code[Exit].Code == Op::Return && Result.Bits == Input.Bits, Name);
        auto Bad = Good.GetType() == ValueType::Number ? Value::Byte(1) : Value::Number(1);
        Input = Machine.ImportValue(Bad);
        Require(RunNative(Cast, Pc, Slots.data(), Result) == Pc, "primitive cast miss PC");
        Require(Machine.Call(Fn, {Bad}).IsError(), "primitive cast miss must raise");
    }

    auto Array = Machine.AddToRoot(Value::FromScript(Machine.CreateArray()));
    Array.Get().AsScriptObject()->AppendArray(Value::Bool(true));
    for (auto Name : {"EqualValues", "UnequalValues", "EqualBranch", "UnequalBranch", "BorrowedBranch"}) {
        auto Fn = Machine.GetGlobal(Name);
        Require(!Machine.Call(Fn, {Array.Get(), Array.Get()}).IsError(), "warm comparison");
        const auto& Compare = Function(Name);
        bool Branch = std::string_view(Name).ends_with("Branch");
        bool Negate = std::string_view(Name).starts_with("Unequal");
        auto Pc = Site(Compare, Branch ? (Negate ? Op::BranchNotEqual : Op::BranchEqual) :
                                         (Negate ? Op::NotEqual : Op::Equal));
        const auto& I = Compare.Code[Pc];
        auto Releases = Instruction::ReleaseA | Instruction::ReleaseB;
        if (std::string_view(Name) == "BorrowedBranch") Releases = Instruction::ReleaseA;
        if (Branch) Require((I.Flags & (Instruction::ReleaseA | Instruction::ReleaseB)) == Releases,
                            "unexpected branch release flags in fixture");
        for (auto [A, B] : {std::pair{Value{}, Value{}}, {Value::Bool(true), Value::Bool(true)},
                            {Value::Bool(true), Value::Bool(false)}, {Value{}, Value::Bool(false)},
                            {Value::Byte(0), Value::Bool(false)}, {Value::Bool(true), Value::Number(1)},
                            {Value::String("key"), Value{}}, {Value::Bool(true), Array.Get()},
                            {Value::Number(-0.), Value::Number(+0.)}, {Value::Number(NAN), Value::Number(NAN)}}) {
            std::vector<VmValue> Slots(Compare.RegisterCount);
            auto& Left = Slots[Branch ? I.A : I.BC.B];
            auto& Right = Slots[Branch ? I.BC.B : I.BC.C];
            auto L = Left = Machine.ImportValue(A), R = Right = Machine.ImportValue(B);
            VmValue Result;
            auto Exit = RunNative(Compare, Pc, Slots.data(), Result);
            bool Expected = A.Equals(B) != Negate;
            if (Branch) {
                Require(Compare.Code[Exit].Code == (Expected ? Op::NewObject : Op::ReturnNull), Name);
                bool ClearLeft = (I.Flags & Instruction::ReleaseA) && (L.IsString() || A.GetType() == ValueType::Object);
                bool ClearRight = (I.Flags & Instruction::ReleaseB) && (R.IsString() || B.GetType() == ValueType::Object);
                Require(Left.Bits == (ClearLeft ? VmValue::NullTag : L.Bits) &&
                        Right.Bits == (ClearRight ? VmValue::NullTag : R.Bits),
                        "branch released the wrong operands");
            } else Require(Compare.Code[Exit].Code == Op::Return && Result.Bits == VmValue::FromBool(Expected).Bits, Name);
        }
    }
}

// Enter real native code with independently constructed windows, including PCs after preheader proofs.
template<class Enter>
void TestLoopGuards(Vm& Machine, Enter RunNative) {
    auto Require = [](bool Ok, const char* Message) { if (!Ok) throw std::runtime_error(Message); };
    auto Call = [&](const char* Name, std::vector<Value> Args = {}) { return Machine.Call(Machine.GetGlobal(Name), Args); };
    auto Function = [&](const char* Name) -> const FunctionRuntime& {
        return FunctionObject::FromObject(Machine.GetGlobal(Name).AsObject())->Runtime;
    };
    auto Num = Value::Number;
    auto P = Machine.AddToRoot(Call("MakePoint"));
    Require(Call("LoopField", {P.Get(), Num(0)}).AsNumber() == 17, "loop field warmup");
    auto& F = Function("LoopField");
    Codegen::Analysis Info(*F.Body, *F.Function->GetOwner());
    Require(Info.Loops.size() == 1 && Info.Loops[0].Fields.size() == 2 && Info.Loops[0].Counter,
            "missing single-entry field loop or counter");
    const auto& Loop = Info.Loops[0];
    std::vector<VmValue> Slots(F.RegisterCount);
    Slots[0] = Machine.ImportValue(P.Get());
    Slots[1] = VmValue::FromNumber(2);
    VmValue Result;
    Require(RunNative(F, 0, Slots.data(), Result, true) == Loop.Header && Slots[1].AsNumber() == 2,
            "pending header poll must publish the counter before the first store");
    Require(RunNative(F, 0, Slots.data(), Result) < F.Body->Code.size() && Result.AsNumber() == 31 &&
            Slots[1].AsNumber() == 16, "field loop exit materialization");
    Slots[1] = VmValue::FromNumber(14);
    Slots[F.Code[Loop.Fields.back()].A] = VmValue::FromNumber(31);
    Require(RunNative(F, Loop.Fields.back(), Slots.data(), Result, true) == Loop.Header &&
            Slots[1].AsNumber() == 15, "resumed store must commit and poll at the next header");
    auto Other = Machine.AddToRoot(Call("MakeOtherPoint"));
    for (auto Bad : {Num(0), Other.Get()}) {
        Slots[0] = Machine.ImportValue(Bad);
        Slots[1] = VmValue::FromNumber(0);
        Require(RunNative(F, 0, Slots.data(), Result) == Loop.Fields.front(), "miss must execute the checked header");
        Require(RunNative(F, Loop.Fields.back(), Slots.data(), Result) == Loop.Fields.back(), "direct store resume checked shape");
    }
    P.Get().AsScriptObject()->SetRaw(Value::String("extra"), Num(42));
    Require(Call("LoopField", {P.Get(), Num(15)}).AsNumber() == 32, "changed shape on next entry");

    auto A = Machine.AddToRoot(Value::FromScript(Machine.CreateArray()));
    for (unsigned N = 0; N < 16; ++N) A.Get().AsScriptObject()->AppendArray(Num(N));
    Require(Call("LoopIndex", {A.Get(), Num(0)}).AsNumber() == 16, "array counter warmup");
    for (unsigned N = 0; N < 16; ++N)
        Require(A.Get().AsScriptObject()->GetArrayElement(N).AsNumber() == N + 1, "indexed overwrite");
    auto& Indexed = Function("LoopIndex");
    Codegen::Analysis Arrays(*Indexed.Body, *Indexed.Function->GetOwner());
    Require(Arrays.Loops.size() == 1 && Arrays.Loops[0].Counter && Arrays.Loops[0].Arrays.size() == 2,
            "missing invariant array and induction proof");
    auto Read = Arrays.Loops[0].Arrays.front();
    Slots.assign(Indexed.RegisterCount, {});
    auto Short = Machine.AddToRoot(Value::FromScript(Machine.CreateArray()));
    Short.Get().AsScriptObject()->AppendArray(Num(7));
    for (double Start : {-1., 0.5, 0.}) {
        Slots[0] = Machine.ImportValue(Short.Get());
        Slots[1] = VmValue::FromNumber(Start);
        Require(RunNative(Indexed, 0, Slots.data(), Result) == Read &&
                Slots[1].AsNumber() == (Start == 0 ? 1 : Start), "bounds miss lost PC or induction value");
    }
    Require(Short.Get().AsScriptObject()->GetArrayElement(0).AsNumber() == 8, "out-of-bounds replay repeated a store");
    const auto& Rotated = Function("LoopToLimit");
    Codegen::Analysis Limits(*Rotated.Body, *Rotated.Function->GetOwner());
    Require(Limits.Loops.size() == 1 && Limits.Loops.front().BottomTest && Limits.Loops.front().Counter,
            "missing shared bottom-test loop");
    Require(Call("LoopToLimit", {Num(0), Num(2), Num(2)}).AsNumber() == 2, "zero trips with a receiver miss");
    Require(Call("LoopToLimit", {Short.Get(), Num(0), Num(1)}).AsNumber() == 1 &&
            std::signbit(Short.Get().AsScriptObject()->GetArrayElement(0).AsNumber()), "bottom-test first iteration");
    Require(Call("LoopToLimit", {A.Get(), Num(0), Num(3)}).AsNumber() == 3 &&
            A.Get().AsScriptObject()->GetArrayElement(2).AsNumber() == -2, "numeric use of a live index");
    auto& Stride = Function("LoopStride");
    Codegen::Analysis Strides(*Stride.Body, *Stride.Function->GetOwner());
    Require(Strides.Loops.size() == 1 && Strides.Loops[0].Counter && Strides.Loops[0].Counter->StepSlot == 2,
            "range-checked invariant stride");
    for (double Start : {-0., 2147483646., 9007199254740991., 9007199254740992.}) {
        auto Expected = (Start + 1.) + 1.;
        Require(Call("LoopStride", {A.Get(), Num(Start), Num(1), Num(14)}).AsNumber() == Expected,
                "stride overflow or inexact arithmetic");
    }
    auto& Grower = Function("LoopGrow");
    Require(Codegen::Analysis(*Grower.Body, *Grower.Function->GetOwner()).Loops.empty(),
            "unknown external call invalidates loop storage");
    auto Growing = Machine.AddToRoot(Value::FromScript(Machine.CreateArray()));
    Require(Call("LoopGrow", {Growing.Get(), Machine.GetGlobal("Grow")}).AsNumber() == 64 &&
            Growing.Get().AsScriptObject()->GetArrayLength() == 128, "resize across an external call");

    Require(Call("LoopGlobal", {P.Get()}).AsNumber() == 48, "global leaf loop");
    auto Original = Machine.AddToRoot(Machine.GetGlobal("LoopLeaf"));
    Machine.SetGlobal("LoopLeaf", Machine.GetGlobal("LoopReplacement"));
    Require(Call("LoopGlobal", {P.Get()}).AsNumber() == 80, "rebound global leaf");
    Machine.SetGlobal("LoopLeaf", Original.Get());
    Require(Call("LoopMethod", {Other.Get()}).AsNumber() == 17 &&
            Call("LoopMethod", {Other.Get()}).AsNumber() == 33, "warmed resolved mutator loop");
    auto Twice = Machine.AddToRoot(Call("MakeDoubleStep"));
    Require(Call("LoopMethod", {Twice.Get()}).AsNumber() == 32, "method receiver changed between entries");

    Require(Call("LoopTouchCaller", {A.Get()}).AsNumber() == 16, "guarded array leaf warmup");
    auto Touch = Machine.AddToRoot(Machine.GetGlobal("LoopTouch"));
    Machine.SetGlobal("LoopTouch", Machine.GetGlobal("LoopTouchGrow"));
    auto Empty = Machine.AddToRoot(Value::FromScript(Machine.CreateArray()));
    Require(Call("LoopTouchCaller", {Empty.Get()}).AsNumber() == 16 &&
            Empty.Get().AsScriptObject()->GetArrayLength() == 16, "rebound leaf resizes before each store");
    Machine.SetGlobal("LoopTouch", Touch.Get());
}

template<class Enter>
void TestLayoutGuards(Vm& Machine, Enter RunNative) {
    auto Require = [](bool Ok, const char* Message) {
        if (!Ok) throw std::runtime_error(Message);
    };
    auto Call = [&](const char* Name, std::vector<Value> Args = {}) {
        return Machine.Call(Machine.GetGlobal(Name), Args);
    };
    auto Native = [&](const char* Name, std::vector<Value> Args, Op ExpectedExit, std::optional<Value> Expected = {}) {
        auto& F = FunctionObject::FromObject(Machine.GetGlobal(Name).AsObject())->Runtime;
        std::vector<VmValue> Slots(F.RegisterCount);
        for (size_t N = 0; N < Args.size(); ++N) Slots[N] = Machine.ImportValue(Args[N]);
        VmValue Result;
        auto Pc = RunNative(F, 0, Slots.data(), Result);
        if (Pc >= F.Body->Code.size() || F.Code[Pc].Code != ExpectedExit)
            throw std::runtime_error(std::string(Name) + " unexpected native exit at PC " + std::to_string(Pc));
        if (Expected) Require(Result.Bits == Machine.ImportValue(*Expected).Bits, Name);
        return Slots;
    };

    auto Holder = Machine.AddToRoot(Call("MakeHolder"));
    for (auto Name : {"MakeBase", "MakeSecond"}) {
        auto Child = Machine.AddToRoot(Call(Name));
        Require(Call("StoreChild", {Holder.Get(), Child.Get()}).Equals(Child.Get()), "typed field refill");
        for (auto Input : {Value{}, Child.Get()}) {
            Native("StoreChild", {Holder.Get(), Input}, Op::Return, Input);
            Require(Holder.Get().AsScriptObject()->GetRaw(Value::String("child"))->Equals(Input), "typed native store");
        }
        for (auto Bad : {Value::Number(42), Holder.Get()}) {
            Native("StoreChild", {Holder.Get(), Bad}, Op::SetField);
            auto Error = Call("StoreChild", {Holder.Get(), Bad});
            Require(Error.IsError() && static_cast<ErrorObject*>(Error.AsObject())->GetMessage() == "expected Base",
                    "invalid typed field error");
            Require(Holder.Get().AsScriptObject()->GetRaw(Value::String("child"))->Equals(Child.Get()), "failed store mutated field");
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
    auto& Update = FunctionObject::FromObject(Machine.GetGlobal("UpdateField").AsObject())->Runtime;
    bool FirstRead = true;
    for (unsigned Pc = 0; Pc < Update.Body->Code.size(); ++Pc) {
        if (Update.Code[Pc].Code == Op::GetField && FirstRead) { FirstRead = false; continue; }
        if (Update.Code[Pc].Code == Op::GetField || Update.Code[Pc].Code == Op::SetField)
            Update.ShapeCache[Pc] = {};
    }
    Native("UpdateField", {A.Get()}, Op::Return, Value::Number(7));

    auto Array = Machine.AddToRoot(Value::FromScript(Machine.CreateArray()));
    Array.Get().AsScriptObject()->AppendArray(Value::Number(1));
    Args = {Array.Get(), Array.Get(), Value::Number(0)};
    Require(Call("ArrayFacts", Args).AsNumber() == 16, "aliased index stores");
    Native("ArrayFacts", Args, Op::Return, Value::Number(16));
    // Enter a consumer directly with registers that contradict its hot-path
    // proof. The checked suffix must stop before it touches storage.
    for (auto [Name, Operation] : {std::pair{"FieldFacts", Op::GetField}, {"ArrayFacts", Op::GetIndex}}) {
        auto& F = FunctionObject::FromObject(Machine.GetGlobal(Name).AsObject())->Runtime;
        Codegen::Analysis Info(*F.Body, *F.Function->GetOwner());
        uint32_t Pc = 0;
        while (Pc < Info.Sites.size() && (F.Code[Pc].Code != Operation || Info.Sites[Pc].LayoutSource == UINT32_MAX)) ++Pc;
        Require(Pc < Info.Sites.size() && Info.Sites[Pc].NeedsPrefix, "fixture must reuse receiver layout");
        std::vector<VmValue> Slots(F.RegisterCount);
        VmValue Result;
        Require(RunNative(F, Pc, Slots.data(), Result) == Pc, "independent resume inherited a receiver proof");
    }
    {
        auto ValueBefore = Array.Get().AsScriptObject()->GetArrayElement(0);
        Require(Call("StoreAndRead", {Array.Get(), Value::Number(0), ValueBefore}).Equals(ValueBefore), "warm indexed store");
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
                Array.Get().AsScriptObject()->GetArrayElement(0).Equals(ValueBefore), "raised native store committed");
    }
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

template<class Enter>
void TestPureCalls(Vm& Machine, Vm& Interpreter, Enter RunReplay) {
    auto Require = [](bool Ok, const char* Message) {
        if (!Ok) throw std::runtime_error(Message);
    };
    auto Call = [&](const char* Name, std::vector<Value> Args) {
        return Machine.Call(Machine.GetGlobal(Name), std::move(Args));
    };
    auto Replay = [&](const char* Name, std::vector<Value> Args, uint32_t Budget, bool Pending = false) {
        const auto& F = FunctionObject::FromObject(Machine.GetGlobal(Name).AsObject())->Runtime;
        std::array<VmValue, Codegen::LeafRegisterLimit> Slots{};
        for (unsigned N = 0; N < Args.size(); ++N) Slots.at(N) = Machine.ImportValue(Args[N]);
        return RunReplay(F, Slots.data(), Budget, &Pending);
    };
    for (auto [Name, Args] : std::initializer_list<std::pair<const char*, std::vector<Value>>>{
        {"Fib", {Value::Number(12)}}, {"Tak", {Value::Number(10), Value::Number(5), Value::Number(1)}},
        {"Even", {Value::Number(12)}}, {"Odd", {Value::Number(12)}}, {"Sqrt", {Value::Number(2)}}}) {
        const auto Expected = Interpreter.Call(Interpreter.GetGlobal(Name), Args);
        Require(Call(Name, Args).Equals(Expected), Name);
        Require(Replay(Name, Args, Codegen::SafeNativeDepthCap) == Machine.ImportValue(Expected).Bits, Name);
        Require(Replay(Name, Args, 0) == Codegen::ReplayMiss, "zero depth must replay");
    }
    auto Items = Machine.AddToRoot(Value::FromScript(Machine.CreateArray()));
    for (unsigned N = 0; N < 16; ++N) Items.Get().AsScriptObject()->AppendArray(Value::Number(N));
    auto Inputs = std::vector<Value>{Items.Get(), Value::Number(0)};
    for (const auto* Name : {"BitAndLeaf", "BitOrLeaf", "BitXorLeaf", "ShiftLeftLeaf", "ShiftRightLeaf", "ModLeaf"}) {
        for (const auto& L : {Value::Number(-7), Value::Number(1), Value::Number(-2147483648.0),
                 Value::Number(4294967295.0), Value::Number(4294967297.9), Value::Number(-2.5),
                 Value::Number(NAN), Value::Number(INFINITY), Value::Byte(253)}) {
            for (int R : {-1, 0, 2, 31, 36}) {
                std::vector<Value> Pair{L, Value::Number(R)};
                auto Expected = Machine.ImportValue(Interpreter.Call(Interpreter.GetGlobal(Name), Pair)).Bits;
                Require(Machine.ImportValue(Call(Name, Pair)).Bits == Expected, Name);
                Require(Replay(Name, Pair, 1) == Expected, Name);
            }
        }
        Require(Replay(Name, {Value::Number(1), Value::Bool(false)}, 1) == Codegen::ReplayMiss,
                "invalid binary operands must miss replay");
    }
    // a[i] == i, so XOR clears the low bits and the byte mask forces the helper on each trip.
    auto Masked = std::vector<Value>{Items.Get(), Value::Byte(7)};
    Require(Call("ForBits", Masked).AsNumber() == 16, "counted bitwise loop");
    Require(Replay("ForBits", Masked, 1) == VmValue::FromNumber(16).Bits, "private counted bitwise loop");
    Masked[1] = Value::Bool(false);
    Require(Replay("ForBits", Masked, 1) == Codegen::ReplayMiss, "invalid operand in cloned replay loop");
    Require(Call("LoopSum", Inputs).AsNumber() == 120, "warm read-only loop");
    Require(Replay("LoopSum", Inputs, 1) == VmValue::FromNumber(120).Bits, "private indexed loop");
    Require(Replay("LoopSum", Inputs, 1, true) == Codegen::ReplayMiss, "private loop collection miss");
    Inputs[1] = Value::Number(0.5);
    Require(Replay("LoopSum", Inputs, 1) == Codegen::ReplayMiss, "private fractional index miss");
    const auto& Tak = FunctionObject::FromObject(Machine.GetGlobal("Tak").AsObject())->GetBody();
    Require(std::ranges::any_of(Tak.Code, [](const Instruction& I) {
        return (I.Code == Op::Call || I.Code == Op::CallGlobal) && (I.Flags & Instruction::Tail);
    }), "Tak fixture must exercise a tail transfer");
    Require(Replay("Fib", {Value::Number(8)}, 2) == Codegen::ReplayMiss, "nested miss propagation");
    Require(Replay("Sqrt", {Value::Number(2)}, 1, true) == Codegen::ReplayMiss, "pending loop collection");
    Require(Replay("Even", {Value::Number(8)}, 12, true) == Codegen::ReplayMiss, "pending tail transfer");
#ifndef FEATHER_TYPE_CONTRACTS
    Require(Call("Even", {Value::Number(2048)}).AsBool(), "tail transfer after native budget exhaustion");
#endif

    auto Depth = [&](Vm& Vm, unsigned N) {
        return Vm.Call(Vm.GetGlobal("Deep"), {Value::Number(N)}).AsNumber();
    };
    auto Overflow = [&](Vm& Vm) {
        try { Depth(Vm, FrameStack::Limit); }
        catch (const std::runtime_error& E) {
            Require(std::string_view(E.what()) == "VM call depth exceeded", "wrong overflow error");
            auto Site = Vm.GetFaultLocation();
            Require(Site.has_value(), "missing overflow location");
            return Site->ByteOffset;
        }
        throw std::runtime_error("exceeded VM frame limit");
    };
    Require(Depth(Machine, FrameStack::Limit - 1) == Depth(Interpreter, FrameStack::Limit - 1),
            "last valid VM frame");
    Require(Overflow(Machine) == Overflow(Interpreter), "wrong overflow site");

    Require(Call("Forward", {Value::Number(3)}).AsNumber() == 6, "initial global target");
    Require(Replay("Forward", {Value::Number(3)}, 2) == VmValue::FromNumber(6).Bits, "indirect pure call");
    Require(Call("Rebind", {Machine.GetGlobal("DefaultSum")}).AsNumber() == 68, "rebind during execution");
    Require(Replay("Forward", {Value::Number(3)}, 4) == Codegen::ReplayMiss, "rebound arity guard");

    auto Box = Machine.AddToRoot(Call("MakeBox", {}));
    auto Setter = Machine.GetGlobal("BumpBox");
    auto* Bump = FunctionObject::FromObject(Setter.AsObject());
    Require(Codegen::ClassifyReplay(Bump->GetBody(), *Bump->GetOwner()).Kind == Codegen::ReplayKind::TailStore,
            "setter must have a single-store entry");
    Require(Call("CallThenRead", {Setter, Box.Get()}).AsNumber() == 1, "setter fallback");
    Require(Replay("CallThenRead", {Setter, Box.Get()}, 4) == Codegen::ReplayMiss, "nested store guard");
    Require(Call("CallThenRead", {Setter, Box.Get()}).AsNumber() == 2, "speculation replayed a visible write");
}

using FrameTrace = std::vector<std::pair<std::string, size_t>>;

// Wrap a real generated region. Check the transition before the host can
// dispatch another instruction or unwind the script frames.
struct NativeFrameProbe {
    static inline uint32_t Exit;
    static inline unsigned Visits;
    static inline bool Grew, Collected, CollectAtEntry;
    static inline FrameTrace Fault;
    template<class Enter>
    static uint32_t Run(FeatherNativeActivation* Activation, Enter Region) {
        ++Visits;
        auto& [Machine, Execution] = *Activation->Context;
        const auto Capacity = Execution.Values.capacity();
        const auto Collections = Machine.GetGcStatistics().CollectionCount;
        if (CollectAtEntry) {
            const auto Threshold = Machine.GetGcStatistics().NextCollectionObjectCount;
            while (Machine.GetScriptObjectCount() < Threshold) Machine.CreateScriptObject();
        }
        Exit = Region();
        // Multiple reallocations can recycle the entry address. Capacity records growth across all of them.
        Grew = Execution.Values.capacity() > Capacity;
        Collected = Collections < Machine.GetGcStatistics().CollectionCount;
        Fault.clear();
        if (Execution.NativeException)
            for (auto N = Execution.Frames.size(); N > 0; --N) {
                const auto& Frame = Execution.Frames[N - 1];
                Fault.emplace_back(Frame.Runtime->Body->DebugName, Frame.SitePc());
            }
        return Exit;
    }
};

template<class Enter, class WithProbe>
void TestMutatorCalls(Vm& Machine, Vm& Interpreter, Enter RunReplay, WithProbe Observe) {
    auto Check = [](bool Ok, const char* Message) { if (!Ok) throw std::runtime_error(Message); };
    auto Call = [](Vm& M, const char* Name, std::vector<Value> Args = {}) {
        return M.Call(M.GetGlobal(Name), std::move(Args));
    };
    auto Function = [&](const char* Name) -> const FunctionRuntime& {
        return FunctionObject::FromObject(Machine.GetGlobal(Name).AsObject())->Runtime;
    };
    auto Replay = [&](const FunctionRuntime& F, std::vector<Value> Args) {
        std::array<VmValue, Codegen::LeafRegisterLimit> Slots{};
        for (unsigned N = 0; N < Args.size(); ++N) Slots[N] = Machine.ImportValue(Args[N]);
        return RunReplay(F, Slots.data());
    };
    auto Member = [](const RootHandle& P, const char* Name) {
        return P.Get().AsScriptObject()->GetRaw(Value::String(Name)).value();
    };
    auto SameError = [&](Value Actual, Value Expected) {
        Check(Actual.IsError() && Expected.IsError(), "expected mutator fallback error");
        Check(static_cast<ErrorObject*>(Actual.AsObject())->GetMessage() ==
              static_cast<ErrorObject*>(Expected.AsObject())->GetMessage(), "mutator fallback error message");
        auto Site = Machine.GetErrorLocation(Actual), RefSite = Interpreter.GetErrorLocation(Expected);
        Check(Site && RefSite && Site->ByteOffset == RefSite->ByteOffset, "mutator fallback error location");
    };
    const auto One = Value::Number(1);
    auto P = Machine.AddToRoot(Call(Machine, "MakePoint")), Ref = Interpreter.AddToRoot(Call(Interpreter, "MakePoint"));
    const auto& Shift = Function("Shift");
    auto Alias = [&](Vm& M, const RootHandle& Point, Value D) {
        return Call(M, "CallShift", {Point.Get(), Point.Get(), D});
    };
    Check(Alias(Machine, P, One).Equals(Alias(Interpreter, Ref, One)), "warm aliased field sites");
    for (auto D : {One, Value::Number(-3)}) {
        auto Expected = Call(Interpreter, "Shift", {Ref.Get(), Ref.Get(), D});
        Check(Replay(Shift, {P.Get(), P.Get(), D}) == Machine.ImportValue(Expected).Bits &&
              Member(P, "x").Equals(Member(Ref, "x")) && Member(P, "y").Equals(Member(Ref, "y")),
              "replayed branch must read the aliased store");
    }
    const auto Visits = NativeFrameProbe::Visits;
    Observe(Shift, 0, [&] {
        Check(Alias(Machine, P, One).Equals(Alias(Interpreter, Ref, One)), "warmed caller result");
    });
    Check(NativeFrameProbe::Visits == Visits, "warmed mutator entered a VM frame");
    auto Miss = [&](const FunctionRuntime& F, const RootHandle& Other, Value D) {
        auto X = Member(P, "x"), Y = Member(Other, "y");
        Check(Replay(F, {P.Get(), Other.Get(), D}) == Codegen::ReplayMiss &&
              Member(P, "x").Equals(X) && Member(Other, "y").Equals(Y), "entry miss committed a field store");
    };
    Miss(Shift, P, Value{});
    auto Q = Machine.AddToRoot(Call(Machine, "MakePoint")), RefQ = Interpreter.AddToRoot(Call(Interpreter, "MakePoint"));
    for (auto Bad : {Value{}, Value::String("bad")}) {
        for (auto* Point : {&Q, &RefQ}) Point->Get().AsScriptObject()->SetRaw(Value::String("x"), Bad);
        Miss(Shift, Q, One);
        SameError(Call(Machine, "CallShift", {P.Get(), Q.Get(), One}),
                  Call(Interpreter, "CallShift", {Ref.Get(), RefQ.Get(), One}));
        Check(Member(P, "x").Equals(Member(Ref, "x")), "failed VM call must commit its prefix exactly once");
    }
    auto Other = Machine.AddToRoot(Call(Machine, "MakeOtherPoint"));
    Miss(Shift, Other, One);
    Observe(Shift, 0, [&] {
        Check(Call(Machine, "CallShift", {P.Get(), Other.Get(), One}).AsNumber() == 3, "different class fallback");
    });
    Check(NativeFrameProbe::Visits > Visits, "wrong-shape call must enter the callee frame");
    Check(Member(Other, "y").AsNumber() == 2 && Member(P, "x").AsNumber() == Member(Ref, "x").AsNumber() + 1,
          "different class must use its own slots exactly once");

    auto Text = Machine.AddToRoot(Call(Machine, "MakeTextPoint"));
    auto RefText = Interpreter.AddToRoot(Call(Interpreter, "MakeTextPoint"));
    const auto& Write = Function("WritePair");
    for (auto [M, A, B] : {std::tuple{&Machine, &P, &Text}, std::tuple{&Interpreter, &Ref, &RefText}})
        Check(!Call(*M, "CallWritePair", {A->Get(), B->Get(), Value::String("warm")}).IsError(), "warm string store");
    auto Store = std::ranges::find_if(Write.Body->Code, [](auto& I) { return I.Code == Op::SetField && I.BC.B == 1; });
    Check(Store != Write.Body->Code.end(), "missing string store in fixture");
    auto& Binding = Write.ShapeCache[Write.FieldBinding(static_cast<uint32_t>(Store - Write.Body->Code.begin()))];
    Check(Binding.Shape && Binding.AcceptedTypes == TypeBit(ValueType::String), "string field contract must be warm");
    Miss(Write, Text, One);
    auto Before = Member(P, "x");
    SameError(Call(Machine, "CallWritePair", {P.Get(), Text.Get(), One}),
              Call(Interpreter, "CallWritePair", {Ref.Get(), RefText.Get(), One}));
    Check(Member(P, "x").AsNumber() == Before.AsNumber() + 1 && Member(Text, "y").AsString() == "warm",
          "rejected store must leave the VM prefix intact");

    Check(!Call(Machine, "CallWritePair", {P.Get(), P.Get(), One}).IsError(), "warm numeric write binding");
    auto Index = std::exchange(Binding.Index, UINT32_MAX);
    Miss(Write, P, One);
    Binding.Index = Index;
    auto& Join = Function("JoinedStore");
    Check(Codegen::ClassifyReplay(*Join.Body, *Join.Function->GetOwner()).Kind == Codegen::ReplayKind::None,
          "a boolean incoming edge cannot prove a numeric store");
    Check(!Call(Machine, "ScalarBranch", {P.Get(), One}).IsError(), "warm scalar branch");
    for (double N : {-0., 0., -2., double(NAN), double(INFINITY)}) {
        auto Input = Value::Number(N);
        auto Expected = Call(Interpreter, "ScalarBranch", {Ref.Get(), Input});
        Check(Replay(Function("ScalarBranch"), {P.Get(), Input}) == Machine.ImportValue(Expected).Bits &&
              Machine.ImportValue(Member(P, "y")).Bits == Interpreter.ImportValue(Member(Ref, "y")).Bits,
              "scalar equality, truth and canonical numeric store");
    }
#ifndef FEATHER_TYPE_CONTRACTS
    Check(Call(Machine, "CallStep", {Other.Get(), One}).AsNumber() == 3, "warm mutating method");
    const auto& Caller = Function("CallStep");
    auto Resolve = std::ranges::find(Caller.Body->Code, Op::ResolveMethod, &Instruction::Code);
    const auto& Method = *Caller.MethodCache.at(Resolve - Caller.Body->Code.begin()).Entries[0].Target.NativeBox()->Script;
    const auto MethodVisits = NativeFrameProbe::Visits;
    Observe(Method, 0, [&] {
        Check(Call(Machine, "CallStep", {Other.Get(), Value::Number(-1)}).AsNumber() == 0, "warmed method branch");
    });
    Check(NativeFrameProbe::Visits == MethodVisits, "warmed method entered a VM frame");
#endif
}

// Instrument a real activation. Reaching Return from PC zero in one native
// entry proves the site committed and continued without an interpreter step.
template<class WithProbe>
void TestSiteOperations(Vm& Machine, WithProbe Observe) {
    auto Call = [&](const char* Name, std::vector<Value> Args = {}) {
        return Machine.Call(Machine.GetGlobal(Name), std::move(Args));
    };
    auto Check = [](bool Ok, const char* Message) {
        if (!Ok) throw std::runtime_error(Message);
    };
    auto Direct = [&](const char* Name, std::vector<Value> Args, bool Collect = false) {
        const auto& F = FunctionObject::FromObject(Machine.GetGlobal(Name).AsObject())->Runtime;
        NativeFrameProbe::Exit = FEATHER_NATIVE_TRANSFER;
        NativeFrameProbe::CollectAtEntry = Collect;
        Value Result;
        Observe(F, 0, [&] { Result = Call(Name, std::move(Args)); });
        NativeFrameProbe::CollectAtEntry = false;
        Check(NativeFrameProbe::Exit < F.Body->Code.size() && F.Code[NativeFrameProbe::Exit].Code == Op::Return, Name);
        Check(!Collect || NativeFrameProbe::Collected, "allocating site did not service pending GC");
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
    Check(Invalid.IsError() && static_cast<ErrorObject*>(Invalid.AsObject())->GetMessage() == "invalid class construction",
          "class callable accepted constructor arguments");

    const std::string Prefix(96, 'p');
    std::vector<Value> Strings{Value::String(Prefix), Value::String("left"), Value::String("right")};
    Call("JoinThree", Strings);
    Check(Direct("JoinThree", Strings, true).AsString() == Prefix + "leftright", "concat roots and interior resume");

    auto Dictionary = Machine.AddToRoot(Value::FromScript(Machine.CreateScriptObject()));
    auto* Map = Dictionary.Get().AsScriptObject();
    for (unsigned N = 0; N <= ObjectShape::MaxFields; ++N)
        Map->SetRaw(Value::String(std::to_string(N)), Value::Number(N));
    // The operand-only ABI also works without an active frame or published register window.
    Machine.CollectGarbage();
    ExecutionState State;
    NativeContext Context{Machine, State};
    FeatherNativeActivation Activation{&Context, 0};
    auto& Leaf = FeatherGetRuntimeAbi()->Strings;
    auto Bits = [&](const Value& V) { return Machine.ImportValue(V).Bits; };
    auto Left = Bits(Value::String("leaf.")), Right = Bits(Value::String("probe"));
    Check(Leaf[FeatherConcat](&Activation, Left, Right, 0) == UINT64_MAX, "intern miss must defer allocation");
    auto Joined = Bits(Value::String("leaf.probe"));
    Check(Leaf[FeatherConcat](&Activation, Left, Right, 0) == Joined, "intern hit");
    auto Receiver = Bits(Dictionary.Get()), ZeroKey = Bits(Value::String("0"));
    Check(Leaf[FeatherStringIndexSet](&Activation, Receiver, Joined, Bits(Value::Number(1))) == UINT64_MAX &&
          !Map->GetRaw(Value::String("leaf.probe")), "leaf inserted a dictionary key");
    auto Child = Bits(Value::FromScript(Machine.CreateScriptObject()));
    Check(Leaf[FeatherStringIndexSet](&Activation, Receiver, ZeroKey, Child) == UINT64_MAX &&
          Map->GetRaw(Value::String("0"))->AsNumber() == 0, "leaf committed a store requiring a barrier");
    auto One = Bits(Value::Number(1));
    Check(Leaf[FeatherStringIndexSet](&Activation, Receiver, ZeroKey, One) == One &&
          Leaf[FeatherStringIndexGet](&Activation, Receiver, ZeroKey, 0) == One, "existing dictionary slot");

    auto Key = Value::String("new key");
    Call("StoreAndRead", {Dictionary.Get(), Value::String("warm"), Value::Number(0)});
    for (double N : {12., 34.})
        Check(Direct("StoreAndRead", {Dictionary.Get(), Key, Value::Number(N)}).AsNumber() == N &&
              Map->GetRaw(Key)->AsNumber() == N, "dictionary insert and overwrite");
    const auto Absent = Value::String("absent");
    auto MissArgs = std::vector<Value>{Dictionary.Get(), Key, Absent};
    Call("StoreThenMiss", MissArgs);
    const auto& Faulting = FunctionObject::FromObject(Machine.GetGlobal("StoreThenMiss").AsObject())->Runtime;
    auto Read = std::ranges::find(Faulting.Body->Code, Op::GetIndex, &Instruction::Code);
    Check(Read != Faulting.Body->Code.end(), "missing dictionary read in fault fixture");
    Map->SetRaw(Key, Value::Number(0));
    Value Missing;
    Observe(Faulting, 0, [&] { Missing = Call("StoreThenMiss", MissArgs); });
    Check(NativeFrameProbe::Exit == FEATHER_NATIVE_TRANSFER && !NativeFrameProbe::Fault.empty() &&
          NativeFrameProbe::Fault.front().second == static_cast<size_t>(Read - Faulting.Body->Code.begin()) &&
          Map->GetRaw(Key)->AsNumber() == 42 && !Map->GetRaw(Absent), "fault after committed dictionary store");
    Check(Missing.IsError() && static_cast<ErrorObject*>(Missing.AsObject())->GetMessage() == "member does not exist" &&
          Machine.GetErrorLocation(Missing).has_value(), "dictionary miss fault and source");
    Check(Call("StoreAndRead", {Dictionary.Get(), Value::Number(9), Value::Number(71)}).AsNumber() == 71,
          "numeric dictionary fallback");
    Check(Call("ReadKey", {Value::Number(7), Key}).IsError(), "non-object getter fallback");
    Check(Call("StoreAndRead", {Value::Bool(true), Key, Value::Number(1)}).IsError(), "non-object setter fallback");

    auto Array = Machine.AddToRoot(Value::FromScript(Machine.CreateArray()));
    auto* Items = Array.Get().AsScriptObject();
    Items->AppendArray(Value::Number(0));
    Call("AppendAt", {Array.Get(), Value::Number(0), Value::Number(1)});
    for (unsigned N = 2; N <= 65; ++N) {
        Check(Direct("AppendAt", {Array.Get(), Value::Number(N - 1), Value::Number(N)}).AsNumber() == 2 * N - 1 &&
              Items->GetArrayLength() == N + 1, "append once and reload array bounds and data");
    }
    Call("AddResult", {Array.Get(), Value::Number(1)});
    Check(Direct("AddResult", {Array.Get(), Value::Number(2)}).AsBool(), "prepared Add result");
    auto Other = Machine.AddToRoot(Call("MakeOtherAdd"));
    Check(Call("AddResult", {Other.Get(), Value::Number(5)}).AsNumber() == 5 &&
          Other.Get().AsScriptObject()->GetRaw(Value::String("count"))->AsNumber() == 5, "shadowed Add");
    auto Holder = Machine.AddToRoot(Value::FromScript(Machine.CreateScriptObject()));
    Holder.Get().AsScriptObject()->SetRaw(Value::String("Add"), *Items->GetRaw(Value::String("RemoveAt")));
    const auto Length = Items->GetArrayLength();
    Check(Call("AddResult", {Holder.Get(), Value::Number(0)}).AsBool() &&
          Items->GetArrayLength() == Length - 1, "callable field Add must run exactly once");
}

// Run on independent receivers so a barrier on one store cannot hide a missing barrier on another.
template<class WithProbe>
void TestGenerationalStores(Vm& Machine, WithProbe Observe) {
    auto Call = [&](const char* Name, std::vector<Value> Args = {}) {
        return Machine.Call(Machine.GetGlobal(Name), std::move(Args));
    };
    for (auto Kind : {"dynamic", "class", "index", "dictionary", "append"}) {
        const auto Path = std::string_view(Kind);
        const bool Indexed = Path == "index" || Path == "append";
        auto Receiver = Machine.AddToRoot(Path == "class" ? Call("MakeHolder") :
            Value::FromScript(Indexed ? Machine.CreateArray() : Machine.CreateScriptObject()));
        auto* Object = Receiver.Get().AsScriptObject();
        if (Indexed) Object->AppendArray({});
        if (Path == "dictionary")
            for (unsigned I = 0; I <= ObjectShape::MaxFields; ++I) Object->SetRaw(Value::Number(I), {});
        auto Name = Path == "append" ? "AddResult" : Indexed || Path == "dictionary" ? "StoreAndRead" : "StoreChild";
        auto Key = Indexed ? Value::Number(0) : Value::String("child");
        auto Args = [&](Value Child) {
            if (Path == "index" || Path == "dictionary") return std::vector<Value>{Receiver.Get(), Key, Child};
            return std::vector<Value>{Receiver.Get(), Child};
        };
        if (Call(Name, Args(Call("MakeBase"))).IsError()) throw std::runtime_error("GC store warmup");
        Machine.CollectGarbage();
        auto Child = Call("MakeBase");
        auto Store = [&] {
            if (Call(Name, Args(Child)).IsError()) throw std::runtime_error(Kind);
        };
        if constexpr (std::is_same_v<WithProbe, std::nullptr_t>) Store();
        else {
            const auto& F = FunctionObject::FromObject(Machine.GetGlobal(Name).AsObject())->Runtime;
            NativeFrameProbe::Exit = FEATHER_NATIVE_TRANSFER;
            Observe(F, 0, Store);
            if (NativeFrameProbe::Exit >= F.Body->Code.size() || F.Code[NativeFrameProbe::Exit].Code != Op::Return)
                throw std::runtime_error(std::string("GC store left native code: ") + Kind);
        }
        auto Before = Machine.GetGcStatistics();
        while (Machine.GetScriptObjectCount() < Before.NextCollectionObjectCount) Machine.CreateScriptObject();
        Call("Loop");
        if (Machine.GetGcStatistics().MinorCollectionCount != Before.MinorCollectionCount + 1)
            throw std::runtime_error("store test missed minor collection");
        Machine.ValidateOwnedValue(Child);
        auto Actual = Path == "append" ? Object->GetArrayElement(Object->GetArrayLength() - 1) : Object->GetRaw(Key).value();
        if (!Child.Equals(Actual)) throw std::runtime_error(Kind);
    }
}

template<class WithProbe>
void TestNativeFrames(Vm& Machine, Vm& Reference, WithProbe Observe) {
    auto Require = [](bool Ok, const char* Message) {
        if (!Ok) throw std::runtime_error(Message);
    };
    auto Run = [](Vm& M, const char* Name, std::vector<Value> Args) {
        return M.Call(M.GetGlobal(Name), std::move(Args));
    };
    auto Function = [&](const char* Name) -> const FunctionRuntime& {
        return FunctionObject::FromObject(Machine.GetGlobal(Name).AsObject())->Runtime;
    };
    Run(Machine, "FrameOwner", {Value::Number(1)});
    const auto& Owner = Function("FrameOwner");
    auto New = std::ranges::find(Owner.Body->Code, Op::NewInstance, &Instruction::Code);
    Require(New != Owner.Body->Code.end(), "missing frame owner allocation");
    NativeFrameProbe::Exit = FEATHER_NATIVE_TRANSFER;
    Observe(Owner, 0, [&] {
        Require(Run(Machine, "FrameOwner", {Value::Number(50)}).AsNumber() == 276, "caller heap root after GC");
    });
    Require(NativeFrameProbe::Exit < Owner.Body->Code.size() && Owner.Code[NativeFrameProbe::Exit].Code == Op::Return,
            "native caller did not resume at return");
    Require(NativeFrameProbe::Grew, "nested frames did not grow the register window");
    Require(NativeFrameProbe::Collected, "nested allocations did not collect");

    std::vector<Value> Args(12, Value::Number(0));
    for (Vm* M : {&Reference, &Machine}) {
        Args[0] = Value::Number(FrameStack::Limit - 1);
        Require(Run(*M, "FrameDeep", Args).AsNumber() == 192 + FrameStack::Limit - 1, "1024 real frames");
    }
    auto Overflow = [&](Vm& M) {
        Args[0] = Value::Number(FrameStack::Limit);
        try { Run(M, "FrameDeep", Args); }
        catch (const std::runtime_error& E) {
            Require(std::string_view(E.what()) == "VM call depth exceeded", "real frame overflow");
            return M.GetFaultLocation().value().ByteOffset;
        }
        throw std::runtime_error("accepted 1025 real frames");
    };
    Require(Overflow(Machine) == Overflow(Reference), "real frame overflow location");

    auto Error = Value::String("framed");
    Require(Run(Machine, "FrameCatch", {Error}).AsString() == "framed", "native caller catch");
#if FEATHER_ENABLE_DEBUGGER
    struct ErrorTrace final : VmDebugController {
        FrameTrace Frames;
        void OnSafePoint(const VmDebugContext&) override {}
        void OnExecutionFinished(bool) override {}
        void OnError(const VmDebugContext& C, const Value&, DebugErrorOrigin) override {
            for (size_t I = 0; I < C.GetFrameCount(); ++I) {
                auto F = C.GetFrame(I, false);
                Frames.emplace_back(F.FunctionName, F.Pc);
            }
        }
    };
    auto Trace = std::make_shared<ErrorTrace>();
    Reference.SetDebugController(Trace);
    auto Expected = Run(Reference, "FrameThrowOuter", {Error});
    Reference.SetDebugController(nullptr);
    Observe(Function("FrameThrowOuter"), 0, [&] {
        auto Actual = Run(Machine, "FrameThrowOuter", {Error});
        Require(Actual.IsError() && Machine.GetErrorLocation(Actual).value().ByteOffset ==
                Reference.GetErrorLocation(Expected).value().ByteOffset, "uncaught framed throw location");
    });
    Require(Trace->Frames.size() == 3 && Trace->Frames == NativeFrameProbe::Fault, "uncaught framed stack trace");
#endif

    for (unsigned N = 0; N < 2; ++N) {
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
}
