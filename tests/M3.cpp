#include <Feather/Compiler.h>
#include <Feather/ByteBuffer.h>
#include "../src/Vm/VmValue.hpp"

#include <chrono>
#include <iostream>
#include <memory>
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
    catch (const std::exception&)
    {
        return;
    }
    throw std::runtime_error(Message);
}

std::shared_ptr<Module> Program()
{
    auto ModuleValue = std::make_shared<Module>();
    auto Body = std::make_shared<FunctionPrototype>();
    Body->ReturnType = "dynamic";
    Builder Code;
    Code.ABC(Op::LoadNull, 0);
    Code.ABC(Op::Return, 0);
    Body->MaxRegisters = 2;
    Body->Code = std::move(Code).Finish();
    ModuleValue->AddFunction(Body);
    return ModuleValue;
}

class HostNative final : public NativeObject
{
public:
    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }
};

class GcDuringCall final : public NativeObject
{
public:
    explicit GcDuringCall(Vm& Owner) : Owner(Owner)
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
        if (Owner.GetNativeCallDepth() != 1)
            return Value::Bool(false);
        try
        {
            Owner.CollectGarbage();
        }
        catch (const std::logic_error&)
        {
            return Value::Bool(true);
        }
        return Value::Bool(false);
    }

private:
    Vm& Owner;
};

class AllocateDuringCall final : public NativeObject
{
public:
    explicit AllocateDuringCall(Vm& Owner) : Owner(Owner)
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
        Value Last;
        for (int I = 0; I < 7; ++I)
            Last = Value::FromScript(Owner.CreateScriptObject());
        return Last;
    }

private:
    Vm& Owner;
};

void CyclesAndRoots()
{
    Vm Machine(Program());
    auto A = Machine.CreateScriptObject();
    auto B = Machine.CreateScriptObject();
    A->SetRaw(Value::String("peer"), Value::FromScript(B));
    B->SetRaw(Value::String("peer"), Value::FromScript(A));
    Check(Machine.GetScriptObjectCount() == 2, "cycle allocations");
    auto BeforeGc = Machine.GetGcStatistics();
    Check(BeforeGc.ScriptObjectCount == 2 && BeforeGc.ScriptMemberCount == 2 &&
              BeforeGc.EstimatedScriptBytes >= 3 * sizeof(void*),
          "GC statistics before collection");
    Check(Machine.CollectGarbage() == 2, "unrooted cycle should collect");
    Check(Machine.GetScriptObjectCount() == 0, "all objects collected");
    Check(Machine.GetGcStatistics().ScriptMemberCount == 0, "GC statistics after collection");

    auto Array = Machine.CreateArray();
    auto EmptyBytes = Machine.GetGcStatistics().EstimatedScriptBytes;
    for (int I = 0; I < 4; ++I)
        Array->AppendArray(Value::Number(I));
    Check(Machine.GetGcStatistics().EstimatedScriptBytes == EmptyBytes, "small array allocated an external buffer");
    for (int I = 4; I < 256; ++I)
        Array->AppendArray(Value::Number(I));
    Check(Array->GetArrayElement(3).AsNumber() == 3, "inline elements lost on growth");
    Check(Machine.GetGcStatistics().EstimatedScriptBytes >= EmptyBytes + 256 * sizeof(VmValue),
          "array storage missing from GC statistics");
    Machine.CollectGarbage();

    A = Machine.CreateScriptObject();
    A->SetRaw(Value::String("self"), Value::FromScript(A));
    auto Handle = Machine.AddToRoot(Value::FromScript(A));
    Check(Machine.CollectGarbage() == 0, "RootHandle should retain object");
    Check(Handle.Get().AsScriptObject() == A, "RootHandle Get");
    Handle.Reset();
    Reject([&] { Handle.Reset(); }, "double RootHandle release accepted");
    Check(Machine.CollectGarbage() == 1, "released root should collect");
}

void NativeVisibilityAndBoundaries()
{
    Vm Machine(Program());
    auto Native = std::make_shared<HostNative>();
    for (int I = 0; I < 64; ++I)
        Machine.RegisterNativeObject(std::make_shared<HostNative>());
    Machine.RegisterNativeObject(Native);
    for (int I = 0; I < 64; ++I)
        Machine.RegisterNativeObject(std::make_shared<HostNative>());
    auto Script = Machine.CreateScriptObject();
    auto Borrowed = Value::FromScript(Script);
    Native->SetGcVisibleMember("held", Borrowed);
    Check(Machine.CollectGarbage() == 0, "registered NativeObject member should retain");
    Native->RemoveGcVisibleMember("held");
    Check(Machine.CollectGarbage() == 1, "cleared native member should release");
    auto Next = Machine.AddToRoot(Value::FromScript(Machine.CreateScriptObject()));
    Reject([&] { Machine.ValidateOwnedValue(Borrowed); }, "host validation accepted a collected object");
    Native->SetGcVisibleMember("stale", Borrowed);
    Reject([&] { Machine.CollectGarbage(); }, "native GC member retained a collected object");
    Native->RemoveGcVisibleMember("stale");

    auto Foreign = std::make_unique<Vm>(Program());
    auto ForeignScript = Foreign->CreateScriptObject();
    Reject([&] { Machine.ValidateOwnedValue(Value::FromScript(ForeignScript)); },
           "host validation accepted a foreign object");
    Reject([&] { Machine.SetGlobal("foreign", Value::FromScript(ForeignScript)); },
           "imported a foreign script pointer");
    Native->SetGcVisibleMember("foreign", Value::FromScript(ForeignScript));
    Reject([&] { Machine.CollectGarbage(); }, "foreign native GC member accepted");
    Native->RemoveGcVisibleMember("foreign");
    Check(Machine.CollectGarbage() == 0, "GC should recover after rejected foreign member");

    RootHandle Old;
    {
        auto Temporary = std::make_unique<Vm>(Program());
        Old = Temporary->AddToRoot(Value::FromScript(Temporary->CreateScriptObject()));
    }
    Reject([&] { Old.Get(); }, "RootHandle usable after VM destruction");
    Old.Reset();

    auto CallbackProgram = std::make_shared<Module>();
    auto Body = std::make_shared<FunctionPrototype>();
    Body->ReturnType = "dynamic";
    Builder Code;
    Code.ABC(Op::Move, 1, 0);
    Code.ABC(Op::Call, 1, 1, 0);
    Code.ABC(Op::Return, 1);
    Body->MaxRegisters = 2;
    Body->Code = std::move(Code).Finish();
    Body->ParameterCount = 1;
    Body->LocalCount = 1;
    Body->ParameterTypes.assign(1, "dynamic");
    Body->Defaults.resize(1);
    auto Id = CallbackProgram->AddFunction(Body);
    Vm CallbackVm(CallbackProgram);
    Check(CallbackVm.Run(Id, {Value::FromObject(std::make_shared<GcDuringCall>(CallbackVm))}).AsBool(),
          "GC during active VM call should reject");
    Check(CallbackVm.GetNativeCallDepth() == 0, "native call depth must unwind");
}

void NativeRegistryChurn()
{
    auto Source = Compile(R"(
        def read(buffer: ByteBuffer, count: number) {
            var i = 0;
            while (i < count) { var get = buffer.Get; get(0); i = i + 1; }
            return buffer.Get(0);
        }
    )");
    Vm Machine(Source.Program);
    Source.Initialize(Machine);
    auto Native = std::make_shared<HostNative>();
    Machine.RegisterNativeObject(Native);
    Native->SetGcVisibleMember("held", Value::FromScript(Machine.CreateScriptObject()));
    auto Buffer = ByteBufferLibrary(Machine).Create("x");
    const auto Before = Machine.GetGcStatistics();
    auto Result = Machine.Run(Source.Functions.at("read"), {Buffer, Value::Number(100'000)});
    Check(Result.AsByte() == 'x', "buffer read failed during registry churn");
    const auto After = Machine.GetGcStatistics();
    Check(After.CollectionCount > Before.CollectionCount, "native box churn missed automatic GC");
    Check(After.NativeRegistryEntries <= Before.NativeRegistryEntries + 1024,
          "short-lived native method registrations accumulated");
    Check(Machine.CollectGarbage() == 0, "registry pruning lost a live native root");
    Native.reset();
    Check(Machine.CollectGarbage() == 1, "expired native registration retained a script object");
}

void BoxedValues()
{
    auto Source = Compile("def negate(x: number) { return -x; } def multiply(x: number, y: number) { return x * y; }");
    Vm Machine(Source.Program);
    constexpr std::uint64_t Canonical = 0x7ff8'0000'0000'0000ULL;
    for (auto Bits : {0x7ff0'0000'0000'0001ULL, 0xfff0'0000'0000'0001ULL, 0xfff8'0000'0000'0000ULL,
                      0xfffc'0000'0000'1234ULL, 0xfffe'0000'0000'1234ULL, 0xffff'ffff'ffff'ffffULL})
    {
        auto NaN = Value::Number(std::bit_cast<double>(Bits));
        auto Boxed = Machine.ImportValue(NaN);
        Check(Boxed.IsNumber() && Boxed.Bits == Canonical && !Boxed.Equals(Boxed), "NaN ingress");
        auto Negated = Machine.Run(Source.Functions.at("negate"), {NaN});
        Check(std::bit_cast<std::uint64_t>(Negated.AsNumber()) == Canonical, "NaN numeric store");
    }
    auto Infinity = Value::Number(std::numeric_limits<double>::infinity());
    auto Product = Machine.Run(Source.Functions.at("multiply"), {Infinity, Value::Number(0)});
    Check(std::bit_cast<std::uint64_t>(Product.AsNumber()) == Canonical, "arithmetic NaN store");
    auto Zero = VmValue::FromNumber(-0.0);
    Check(std::signbit(Zero.AsNumber()) && !Zero.IsTruthy(), "negative zero");

    auto Text = Value::String("shared text");
    auto Exported = Machine.ExportValue(Machine.ImportValue(Text));
    Check(Text.AsString() == Exported.AsString(), "export altered the string");
    auto Error = Value::Error("failed");
    auto Raised = Machine.ImportValue(Error);
    auto Ordinary = Machine.ImportValue(Value::FromObject(Error.AsNativeObject()));
    Check(Raised.IsRaised() && !Ordinary.IsRaised() && Raised.NativeBox() == Ordinary.NativeBox(),
          "raised and ordinary error must share a box");

    auto BeforeStringGc = Machine.GetGcStatistics().CollectionCount;
    for (unsigned I = 0; I < 5000; ++I)
        Machine.ImportValue(Value::String(std::to_string(I)));
    Machine.Run(Source.Functions.at("negate"), {Value::Number(1)});
    Check(Machine.GetGcStatistics().CollectionCount > BeforeStringGc && Exported.AsString() == "shared text",
          "string-only collection");
}

void ShortStringReuse()
{
    auto Source = Compile("def join(a: string, b: string) { return a + b; }");
    Vm Machine(Source.Program);
    const auto Join = Source.Functions.at("join");
    // Use all 32 bytes, including an embedded zero, and split at different positions.
    std::string Key(32, 'x');
    Key[15] = '\0';
    Machine.SetGlobal("key", Value::String(Key));
    auto Interned = Machine.ImportValue(Value::String(Key));
    auto Before = Machine.GetGcStatistics().CollectionCount;
    for (unsigned I = 0; I < 2048; ++I)
    {
        auto Split = I % (Key.size() + 1);
        auto Joined = Machine.Run(Join, {Value::String(Key.substr(0, Split)), Value::String(Key.substr(Split))});
        Check(Joined.AsString() == Key, "short concatenation result mismatch");
    }
    Check(Machine.GetGcStatistics().CollectionCount == Before, "repeated concatenation scheduled GC");
    Machine.CollectGarbage();
    Check(Machine.ImportValue(Value::String(Key)).StringBox() == Interned.StringBox(),
          "GC lost a live interned string");
    Machine.SetGlobal("key", {});
    Machine.CollectGarbage();

    // One byte (including NUL) is distinct from an empty string. A full
    // general intern table must not displace the direct byte entries.
    for (unsigned I = 0; I < 4200; ++I)
        Machine.ImportValue(Value::String("intern-" + std::to_string(I)));
    const std::string Zero(1, '\0');
    Machine.SetGlobal("byte", Value::String(Zero));
    auto Byte = Machine.ImportValue(Value::String(Zero));
    Check(Byte.StringBox() != Machine.ImportValue(Value::String("")).StringBox(), "NUL matched empty text");
    Machine.CollectGarbage();
    Check(Machine.ImportValue(Value::String(Zero)).StringBox() == Byte.StringBox(), "live byte lost its intern entry");
    Machine.SetGlobal("byte", {});
    Machine.CollectGarbage();
    Check(Machine.ImportValue(Value::String(Zero)).AsString() == Zero, "dangling byte entry after sweep");
    Check(Machine.Run(Join, {Value::String(Key), Value::String("x")}).AsString() == Key + "x",
          "concatenation above the reuse limit");
}

void SubstringStorageAndWrapperPressure()
{
    auto Source = Compile("def slice(s: string, n: number) { return s.Substring(n); } def idle() {}");
    Vm Machine(Source.Program);
    auto Long = Value::String(std::string(64, 'a') + "abc");
    auto Short = Value::String("abc");
    auto Root = Machine.AddToRoot(Value::FromScript(Machine.CreateArray()));
    for (unsigned I = 0; I < 4096; ++I)
        Root.Get().AsScriptObject()->AppendArray(Value::FromScript(Machine.CreateScriptObject()));
    Machine.SetGlobal("short", Short);
    Machine.CollectGarbage();
    auto Slice = Source.Functions.at("slice");
    auto Full = Machine.Run(Slice, {Long, Value::Number(0)});
    Check(Full.AsString() == Long.AsString(), "full slice altered string content");
    auto Tail = Machine.Run(Slice, {Long, Value::Number(64)});
    Check(Tail.AsString() == Machine.GetGlobal("short").AsString(), "short slice content mismatch");

    auto BeforeMinor = Machine.GetGcStatistics().MinorCollectionCount;
    auto BeforeMajor = Machine.GetGcStatistics().MajorCollectionCount;
    for (unsigned Batch = 0; Batch < 24; ++Batch)
    {
        for (unsigned I = 0; I < 1024; ++I)
            Machine.ImportValue(Value::String(std::string(50, 'x')));
        Machine.Run(Source.Functions.at("idle"));
    }
    const auto Minors = Machine.GetGcStatistics().MinorCollectionCount - BeforeMinor;
    const auto Majors = Machine.GetGcStatistics().MajorCollectionCount - BeforeMajor;
    Check(Minors >= 2 && Majors == 0, "temporary young strings should be swept by minor GC without major GC");
    Check(Root.Get().AsScriptObject()->GetArrayLength() == 4096, "wrapper sweep lost the old graph");
}

void GlobalRoots()
{
    auto ModuleValue = std::make_shared<Module>();
    ModuleValue->DeclareBinding("saved", BindingKind::Var, ModuleValue->AddType("dynamic"));
    auto Name = ModuleValue->AddString("saved");
    auto Store = std::make_shared<FunctionPrototype>();
    Store->ReturnType = "void";
    Builder StoreCode;

    StoreCode.ABx(Op::SetGlobal, 0, Name);
    StoreCode.ABC(Op::LoadNull, 0);
    StoreCode.ABC(Op::Return, 0);
    Store->MaxRegisters = 1;
    Store->Code = std::move(StoreCode).Finish();
    Store->ParameterCount = 1;
    Store->LocalCount = 1;
    Store->Defaults.resize(1);
    Store->ParameterTypes.assign(1, "dynamic");
    auto StoreId = ModuleValue->AddFunction(Store);
    auto Clear = std::make_shared<FunctionPrototype>();
    Clear->ReturnType = "void";
    Builder ClearCode;
    ClearCode.ABC(Op::LoadNull, 0);
    ClearCode.ABx(Op::SetGlobal, 0, Name);
    ClearCode.ABC(Op::Return, 0);
    Clear->MaxRegisters = 1;
    Clear->Code = std::move(ClearCode).Finish();
    auto ClearId = ModuleValue->AddFunction(Clear);
    Vm Machine(ModuleValue);
    auto Script = Machine.CreateScriptObject();
    Machine.Run(StoreId, {Value::FromScript(Script)});
    Check(Machine.CollectGarbage() == 0, "global value should retain ScriptObject");
    Machine.Run(ClearId);
    Check(Machine.CollectGarbage() == 1, "cleared global should release ScriptObject");
}

void AutomaticCollection()
{
    auto Source = Compile(R"(
        def churn(n: number) {
            var i = 0;
            while (i < n) { object(); i = i + 1; }
        }
        def keepLocal(n: number) {
            var kept = object();
            kept.answer = 42;
            churn(n);
            return kept.answer as number;
        }
        def first(a: object, b: dynamic) { return a; }
        def keepOnStack(n: number) { return first(object(), churn(n)); }
    )");
    Vm Machine(Source.Program, 8);
    Source.Initialize(Machine);
    Check(Machine.Run(Source.Functions.at("keepLocal"), {Value::Number(100)}).AsNumber() == 42,
          "automatic GC lost a local root");
    auto Stacked = Machine.Run(Source.Functions.at("keepOnStack"), {Value::Number(100)});
    Check(Stacked.IsScriptObject(), "automatic GC lost an expression stack root");
    auto Root = Machine.AddToRoot(Stacked);
    (void)Machine.CollectGarbage();
    Check(Root.Get().AsScriptObject() == Stacked.AsScriptObject(), "automatic GC result could not be rooted");
    auto Statistics = Machine.GetGcStatistics();
    Check(Statistics.CollectionCount > 1 && Statistics.TotalCollectedScriptObjects >= 200 &&
              Statistics.TotalAllocatedScriptObjects > Statistics.ScriptObjectCount &&
              Statistics.NextCollectionObjectCount <= 8,
          "automatic GC statistics are incomplete");
}

void GenerationalCollection()
{
    auto Source = Compile("def idle() { return 0; }");
    Vm Machine(Source.Program);
    auto Minor = [&]
    {
        const auto Before = Machine.GetGcStatistics();
        while (Machine.GetScriptObjectCount() < Before.NextCollectionObjectCount)
            Machine.CreateScriptObject();
        Machine.Run(Source.Functions.at("idle"));
        const auto After = Machine.GetGcStatistics();
        Check(After.MinorCollectionCount == Before.MinorCollectionCount + 1 &&
                  After.MajorCollectionCount == Before.MajorCollectionCount,
              "expected one automatic minor GC");
        return After.OldScriptObjectCount;
    };
    const auto Key = Value::String("peer");
    auto Root = Machine.AddToRoot(Value::FromScript(Machine.CreateScriptObject()));
    Check(Minor() == 0, "first survival must stay young");
    auto Child = Value::FromScript(Machine.CreateScriptObject());
    auto* Parent = Root.Get().AsScriptObject();
    Parent->SetRaw(Key, Child);
    Check(Minor() == 1, "only the parent should be promoted");
    Check(Machine.GetGcStatistics().RememberedObjectCount == 1, "promotion missed the remembered edge");
    Check(Minor() == 2, "newly promoted parent lost its younger child");
    Check(Machine.GetGcStatistics().RememberedObjectCount == 0, "promoted child left a stale remembered edge");
    Machine.ValidateOwnedValue(Child);
    Check(Parent->GetRaw(Key)->Equals(Child), "promotion moved the child");
    auto Grandchild = Value::FromScript(Machine.CreateScriptObject());
    Child.AsScriptObject()->SetRaw(Key, Grandchild);
    Minor();
    Machine.ValidateOwnedValue(Grandchild);
    Child.AsScriptObject()->SetRaw(Key, Root.Get());
    Minor();
    Reject([&] { Machine.ValidateOwnedValue(Grandchild); }, "overwritten young child still alive");

    auto Native = std::make_shared<HostNative>();
    auto NativeChild = Value::FromScript(Machine.CreateScriptObject());
    Parent->SetRaw(Value::String("wrapper"), Value::FromObject(Native));
    Native->SetGcVisibleMember("child", NativeChild);
    Native.reset();
    Minor();
    Machine.ValidateOwnedValue(NativeChild);
    Root.Reset();
    Minor();
    Check(Machine.CollectGarbage() == 3 && Machine.GetScriptObjectCount() == 0, "major GC retained an old cycle");

    auto Array = Machine.AddToRoot(Value::FromScript(Machine.CreateArray()));
    Machine.CollectGarbage();
    auto Item = Value::FromScript(Machine.CreateScriptObject());
    Array.Get().AsScriptObject()->AppendArray(Item);
    Minor();
    Machine.ValidateOwnedValue(Item);
    Machine.CollectGarbage();
    Item = Value::FromScript(Machine.CreateScriptObject());
    Array.Get().AsScriptObject()->SetRaw(Value::Number(0), Item);
    Minor();
    Machine.ValidateOwnedValue(Item);
    Machine.CollectGarbage();
    Check(Machine.GetGcStatistics().RememberedObjectCount == 0, "major collection left remembered objects");

    for (unsigned I = 0; I < 2100; ++I)
        Array.Get().AsScriptObject()->AppendArray(Value::FromScript(Machine.CreateScriptObject()));
    Minor();
    auto Before = Machine.GetGcStatistics();
    while (Machine.GetScriptObjectCount() < Before.NextCollectionObjectCount)
        Machine.CreateScriptObject();
    Machine.Run(Source.Functions.at("idle"));
    auto After = Machine.GetGcStatistics();
    Check(After.MajorCollectionCount == Before.MajorCollectionCount + 1 &&
              After.MinorCollectionCount == Before.MinorCollectionCount,
          "promotion pressure should need only one full scan");
    Check(After.OldScriptObjectCount == Before.ScriptObjectCount && After.ScriptObjectCount == Before.ScriptObjectCount,
          "combined sweep lost survivors or promoted dead objects");
}

void MajorCollectionAfterBatch()
{
    auto Source = Compile("def idle() {}");
    Vm Machine(Source.Program);
    auto Graph = Machine.AddToRoot(Value::FromScript(Machine.CreateArray()));
    const auto Batch = Machine.GetGcStatistics().NextCollectionObjectCount + 100;
    for (size_t I = 0; I < Batch; ++I)
    {
        Graph.Get().AsScriptObject()->AppendArray(Value::FromScript(Machine.CreateScriptObject()));
        Machine.ImportValue(Value::Error("x"));
    }
    Machine.Run(Source.Functions.at("idle"));
    const auto Before = Machine.GetGcStatistics();
    Check(Before.MajorCollectionCount == 1 && Before.OldScriptObjectCount >= Batch, "expected batch promotion");
    for (int Round = 0; Round < 2; ++Round)
    {
        Machine.CreateScriptObject();
        for (size_t I = 0; I < Batch; ++I)
            Machine.CreateScriptObject();
        Machine.Run(Source.Functions.at("idle"));
    }
    Check(Machine.GetGcStatistics().CollectionCount == Before.CollectionCount,
          "major promotion discarded the live batch's nursery growth");
    Graph.Reset();
    Machine.CollectGarbage();
    Check(Machine.GetScriptObjectCount() == 0, "released batch survived collection");
}

void WrapperPressure()
{
    auto Source = Compile("def idle() {}");
    Vm Machine(Source.Program);
    auto Root = Machine.AddToRoot(Value::FromScript(Machine.CreateArray()));
    for (unsigned I = 0; I < 4096; ++I)
        Root.Get().AsScriptObject()->AppendArray(Value::FromScript(Machine.CreateScriptObject()));
    Machine.CollectGarbage();
    auto Batch = [&]
    {
        for (unsigned I = 0; I < 3000; ++I)
            Machine.ImportValue(Value::Error("x"));
        Machine.Run(Source.Functions.at("idle"));
        return Machine.GetGcStatistics().MajorCollectionCount;
    };
    Check(Batch() == 1, "short-lived wrappers caused an early full heap scan");
    Check(Batch() == 2, "wrapper pressure failed to trigger collection");
}

void SparseOwnershipAfterCollection()
{
    Vm Machine(Program());
    auto Keep = [&]
    {
        return Machine.AddToRoot(Value::FromScript(Machine.CreateScriptObject()));
    };
    auto First = Keep();
    auto Middle = Keep();
    auto Gap = Value::FromScript(Machine.CreateScriptObject());
    auto Last = Keep();
    Machine.CollectGarbage();
    Machine.ValidateOwnedValue(First.Get());
    Machine.ValidateOwnedValue(Middle.Get());
    Machine.ValidateOwnedValue(Last.Get());
    auto Fresh = Keep();
    Machine.ValidateOwnedValue(Fresh.Get());
    Reject([&] { Machine.ValidateOwnedValue(Gap); }, "collected ID in a compacted heap passed validation");
}

void AdaptiveNursery()
{
    auto Source = Compile("def idle() {}");
    constexpr size_t Limit = 5000;
    Vm Machine(Source.Program, Limit);
    const auto Initial = Machine.GetGcStatistics().NextCollectionObjectCount;
    auto Graph = Machine.AddToRoot(Value::FromScript(Machine.CreateArray()));
    auto* Parent = Graph.Get().AsScriptObject();
    while (Machine.GetScriptObjectCount() < Initial)
        Parent->AppendArray(Value::FromScript(Machine.CreateScriptObject()));
    Machine.Run(Source.Functions.at("idle"));
    const auto Live = Machine.GetGcStatistics();
    Check(Live.OldScriptObjectCount == 0 && Live.NextCollectionObjectCount <= Limit &&
              Live.NextCollectionObjectCount - Live.ScriptObjectCount > Initial,
          "nursery did not give surviving young objects more allocation headroom");
    Graph.Reset();
    while (Machine.GetScriptObjectCount() < Live.NextCollectionObjectCount)
        Machine.CreateScriptObject();
    Machine.Run(Source.Functions.at("idle"));
    const auto Dead = Machine.GetGcStatistics();
    Check(Dead.ScriptObjectCount == 0 && Dead.MajorCollectionCount == 0 &&
              Dead.NextCollectionObjectCount < Live.NextCollectionObjectCount - Live.ScriptObjectCount,
          "transient graph survived or its nursery allowance did not decay");
}

void LargeOldGeneration()
{
    auto Source = Compile("def idle() { return 0; }");
    auto Measure = [&](bool ForceMajor)
    {
        Vm Machine(Source.Program);
        auto Root = Machine.AddToRoot(Value::FromScript(Machine.CreateArray()));
        auto* Items = Root.Get().AsScriptObject();
        for (unsigned I = 0; I < 50000; ++I)
            Items->AppendArray(Value::FromScript(Machine.CreateScriptObject()));
        Machine.CollectGarbage();
        auto First = Items->GetArrayElement(0), Last = Items->GetArrayElement(49999);
        const auto Start = std::chrono::steady_clock::now();
        for (unsigned Batch = 0; Batch < 40; ++Batch)
        {
            for (unsigned I = 0; I < 1250; ++I)
                Machine.CreateScriptObject();
            if (ForceMajor)
                Machine.CollectGarbage();
            Machine.Run(Source.Functions.at("idle"));
        }
        const auto Milliseconds =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - Start).count();
        auto Stats = Machine.GetGcStatistics();
        Check(Stats.MinorCollectionCount == (ForceMajor ? 0 : 40) &&
                  Stats.MajorCollectionCount == (ForceMajor ? 41 : 1),
              "unexpected large-heap collection schedule");
        Check(Stats.ScriptObjectCount == 50001 && Stats.OldScriptObjectCount == 50001 &&
                  Stats.TotalCollectedScriptObjects == 50000,
              "large-heap allocation accounting");
        Machine.ValidateOwnedValue(First);
        Machine.ValidateOwnedValue(Last);
        Check(Items->GetArrayElement(0).Equals(First) && Items->GetArrayElement(49999).Equals(Last),
              "old array corruption");
        Root.Reset();
        Check(Machine.CollectGarbage() == 50001, "large-heap teardown");
        return Milliseconds;
    };
    const auto Minor = Measure(false), Major = Measure(true);
    std::cout << "50000 old / 50000 temporary objects: " << Minor << " ms minor, " << Major << " ms forced major, "
              << Major / Minor << "x speedup\n";
}

void CollectionPendingAtThreshold()
{
    auto Source = Compile("def idle() { return 7; }");
    auto Idle = Source.Functions.at("idle");
    Vm Machine(Source.Program, 2);
    Machine.Run(Idle);
    Check(Machine.GetGcStatistics().CollectionCount == 0, "root creation requested a premature GC");

    Machine.CreateScriptObject();
    Machine.CreateScriptObject();
    Check(Machine.GetGcStatistics().CollectionCount == 0, "host allocation collected while idle");
    Machine.Run(Idle);
    Check(Machine.GetGcStatistics().ScriptObjectCount == 0, "idle allocation missed the next safe point");

    auto Kept = Machine.AddToRoot(Value::FromScript(Machine.CreateScriptObject()));
    {
        auto Temporary = Machine.AddToRoot(Value::FromScript(Machine.CreateScriptObject()));
        Check(Machine.CollectGarbage() == 0, "rooted objects must survive collection at the limit");
    }
    Machine.Run(Idle);
    Check(Machine.GetGcStatistics().ScriptObjectCount == 1,
          "full live heap lost its pending collection when the threshold was recomputed");
}

void CollectionAfterWindowReuse(JitMode Mode)
{
    auto Source = Compile("def fresh() { return object(); }");
    auto Ignore = std::make_shared<FunctionPrototype>();
    Ignore->ReturnType = "void";
    Ignore->ParameterCount = Ignore->LocalCount = 1;
    Ignore->ParameterTypes.assign(1, "dynamic");
    Ignore->Defaults.resize(1);
    Ignore->MaxRegisters = 5;
    Builder Copy;
    Copy.ABC(Op::Move, 4, 0);
    Copy.ABC(Op::ReturnNull, 0);
    Ignore->Code = std::move(Copy).Finish();

    auto Caller = std::make_shared<FunctionPrototype>();
    Caller->ReturnType = "object";
    Caller->MaxRegisters = 3;
    Builder Calls;
    Calls.ABx(Op::LoadConst, 0, Source.Program->AddFunction(Ignore));
    Calls.ABx(Op::LoadConst, 1, Source.Functions.at("fresh"));
    Calls.ABC(Op::Call, 1, 1, 0);
    Calls.ABC(Op::Call, 0, 0, 1);
    // The object has copies both inside and above the resumed caller's extent.
    Calls.ABx(Op::LoadConst, 0, Source.Functions.at("fresh"));
    Calls.ABC(Op::Call, 0, 0, 0);
    Calls.ABC(Op::Return, 0);
    Caller->Code = std::move(Calls).Finish();
    auto Id = Source.Program->AddFunction(Caller);
    Vm Machine(Source.Program, 1);
    Machine.SetJitMode(Mode);
    Check(Machine.Run(Id).IsScriptObject() && Machine.GetGcStatistics().TotalCollectedScriptObjects == 1,
          "retired argument survived collection in a reused register window");
}

void NativeCollectionDeferral()
{
    auto ModuleValue = std::make_shared<Module>();
    auto Body = std::make_shared<FunctionPrototype>();
    Body->ReturnType = "dynamic";
    Builder Code;
    Code.ABC(Op::Move, 1, 0);
    Code.ABC(Op::Call, 1, 1, 0);
    Code.ABC(Op::Return, 1);
    Body->MaxRegisters = 2;
    Body->Code = std::move(Code).Finish();
    Body->ParameterCount = 1;
    Body->LocalCount = 1;
    Body->ParameterTypes.assign(1, "dynamic");
    Body->Defaults.resize(1);
    auto Id = ModuleValue->AddFunction(Body);
    Vm Machine(ModuleValue, 7);
    auto Result = Machine.Run(Id, {Value::FromObject(std::make_shared<AllocateDuringCall>(Machine))});
    Check(Result.IsScriptObject(), "deferred GC lost the native result");
    auto Statistics = Machine.GetGcStatistics();
    Check(Statistics.CollectionCount == 1 && Statistics.TotalCollectedScriptObjects == 6 &&
              Statistics.ScriptObjectCount == 1,
          "native allocations were not collected at the next safe point");
}

void SparseRegisterRoots(JitMode Mode, bool UseBoth)
{
    auto ModuleValue = std::make_shared<Module>();
    auto Body = std::make_shared<FunctionPrototype>();
    Body->ReturnType = "dynamic";
    Builder Code;
    // Keep the only copy of the first allocation high in a sparse, proven
    // register window while the second native call fills the heap and forces collection.
    Code.ABC(Op::CallGlobal, 62, ModuleValue->AddString("allocate"), 0);
    Code.ABC(Op::CallGlobal, 63, ModuleValue->AddString("allocate"), 0);
    // Collection runs before the next instruction. Only its live inputs need roots.
    if (UseBoth)
        Code.ABC(Op::Equal, 61, 62, 63);
    Code.ABC(Op::Return, 62);
    Body->MaxRegisters = 64;
    Body->Code = std::move(Code).Finish();
    auto Entry = ModuleValue->AddFunction(Body);
    Vm Machine(ModuleValue, 14);
    Machine.SetJitMode(Mode);
    Machine.SetGlobal("allocate", Value::FromObject(std::make_shared<AllocateDuringCall>(Machine)));
    auto Result = Machine.Run(Entry);
    Machine.ValidateOwnedValue(Result);
    auto Stats = Machine.GetGcStatistics();
    const unsigned Live = UseBoth ? 2 : 1;
    Check(Result.IsScriptObject() && Stats.TotalCollectedScriptObjects == 14 - Live && Stats.ScriptObjectCount == Live,
          "incorrect sparse register roots at collection");
}

void CompactArrayAccounting()
{
    Vm Machine(Program());
    auto Compact =
        Machine.AddToRoot(Value::FromScript(Machine.CreateArray(Machine.PrimitiveDescriptor(ValueType::Bool))));
    auto Boxed = Machine.AddToRoot(Value::FromScript(Machine.CreateArray()));
    Machine.CollectGarbage();
    const auto Empty = Machine.GetGcStatistics();
    for (size_t I = 0; I < 50001; ++I)
        Compact.Get().AsScriptObject()->AppendArray(Value::Bool(I % 2 == 0));
    const auto Filled = Machine.GetGcStatistics();
    const auto Bytes = Filled.EstimatedScriptBytes - Empty.EstimatedScriptBytes;
    Check(Bytes >= 50001 && Bytes < 100002, "compact capacity accounting");
    Check(Filled.RememberedObjectCount == Empty.RememberedObjectCount, "scalar append remembered its owner");
    for (size_t I = 0; I < 50001; ++I)
        Boxed.Get().AsScriptObject()->AppendArray(Value::Bool(false));
    Check(Machine.GetGcStatistics().EstimatedScriptBytes - Filled.EstimatedScriptBytes == Bytes * sizeof(VmValue),
          "boxed capacity accounting");
    Machine.CollectGarbage();
    Check(Compact.Get().AsScriptObject()->GetArrayElement(50000).AsBool(), "compact payload after major collection");
}

void InstanceStorage()
{
    std::string Source = R"(
        class Empty {}
        class Base { var flag:bool = true; var code:byte = byte(9); }
        class Row<T> extend Base {
            var item:T;
            var score:number = 41;
            var peer:Empty;
            var label:string = "row";
        }
        def empty():Empty { return Empty(); }
        def wide():Row<number> { return Row<number>(); }
        def narrow():Row<byte> { return Row<byte>(); }
        class Large {
    )";
    for (int I = 0; I < 64; ++I)
        Source += "var n" + std::to_string(I) + ":number = " + std::to_string(I) + ";";
    auto P = Compile(Source + "} def large():Large { return Large(); }");
    Vm Machine(P.Program);
    Check(!P.Initialize(Machine).IsError(), "instance storage initialization");
    auto Make = [&](const char* Name)
    {
        auto V = Machine.Run(P.Functions.at(Name));
        Check(V.IsScriptObject(), "instance storage allocation");
        return Machine.AddToRoot(V);
    };
    auto Bytes = [&]
    {
        return Machine.GetGcStatistics().EstimatedScriptBytes;
    };
    const auto Baseline = Bytes();
    for (int Round = 0; Round < 3; ++Round)
    {
        auto Empty = Make("empty");
        auto Header = Bytes() - Baseline;
        Check(Header == sizeof(ScriptObject), "empty class allocated a field prefix");
        auto Narrow = Make("narrow");
        auto Compact = Bytes() - Baseline - Header;
        auto Wide = Make("wide");
        auto Full = Bytes() - Baseline - Header - Compact;
        Check(Compact == Header + 4 * sizeof(VmValue) && Full == Compact + sizeof(VmValue),
              "closed generic field sizes");
        auto Large = Make("large");
        Check(Bytes() == Baseline + Header * 2 + Compact + Full + 64 * sizeof(VmValue), "large instance accounting");
        auto* Row = Narrow.Get().AsScriptObject();
        Check(Row->GetRaw(Value::String("flag"))->AsBool() && Row->GetRaw(Value::String("code"))->AsByte() == 9 &&
                  Row->GetRaw(Value::String("item"))->AsByte() == 0 &&
                  Wide.Get().AsScriptObject()->GetRaw(Value::String("item"))->AsNumber() == 0 &&
                  Large.Get().AsScriptObject()->GetRaw(Value::String("n63"))->AsNumber() == 63,
              "instance defaults");
        Check(!Row->SetRawString("peer", Empty.Get()).IsError(), "reference store");
        Empty.Reset();
        auto* Open = Machine.CreateScriptObject();
        for (int I = 0; I < 80; ++I)
            Open->SetRaw(Value::Number(I), Value::Number(I));
        Machine.CollectGarbage();
        Check(Row->GetRaw(Value::String("peer"))->IsScriptObject() &&
                  Row->GetRaw(Value::String("score"))->AsNumber() == 41 &&
                  Row->GetRaw(Value::String("label"))->AsString() == "row",
              "traced fields after sweep");
        Machine.ValidateOwnedValue(*Row->GetRaw(Value::String("peer")));
        Large.Reset();
        Wide.Reset();
        Narrow.Reset();
        Machine.CollectGarbage();
        Check(Bytes() == Baseline, "instance storage after sweep");
    }
}

void RecycledBuffers()
{
    Vm Machine(Program());
    const auto* Bool = Machine.PrimitiveDescriptor(ValueType::Bool);
    // Mix byte arrays, boxed arrays and six-slot fields in the same pool. Keep one
    // array live across sweeps, and cross the pooled/global boundary in both rounds.
    auto Root = Machine.AddToRoot(Value::FromScript(Machine.CreateArray()));
    for (int Round = 0; Round < 2; ++Round)
    {
        for (int I = 0; I < 300; ++I)
        {
            auto* Bits = Machine.CreateArray(Bool);
            auto* Items = Machine.CreateArray();
            auto* Fields = Machine.CreateScriptObject();
            for (int J = 0; J < 6; ++J)
                Fields->SetRaw(Value::Number(J), Value::Number(I + J));
            for (int J = 0; J <= I % 80; ++J)
            {
                Bits->AppendArray(Value::Bool(J % 2 == 0));
                Items->AppendArray(Value::FromScript(Fields));
            }
            if (I == 79)
            {
                Root.Get().AsScriptObject()->AppendArray(Value::FromScript(Bits));
                Root.Get().AsScriptObject()->AppendArray(Value::FromScript(Items));
            }
        }
        Machine.CollectGarbage();
        for (int I = 0; I <= Round; ++I)
        {
            auto* Bits = Root.Get().AsScriptObject()->GetArrayElement(2 * I).AsScriptObject();
            auto* Items = Root.Get().AsScriptObject()->GetArrayElement(2 * I + 1).AsScriptObject();
            auto* Fields = Items->GetArrayElement(79).AsScriptObject();
            Check(Bits->GetArrayElement(78).AsBool() && !Bits->GetArrayElement(79).AsBool() &&
                      Fields->GetRaw(Value::Number(5)).value().AsNumber() == 84,
                  "recycled storage overlaps live payload");
        }
    }
}

void FatalAllocationPath()
{
    auto ModuleValue = std::make_shared<Module>();
    auto Body = std::make_shared<FunctionPrototype>();
    Body->ReturnType = "object";
    Builder Code;
    Code.ABC(Op::NewObject, 0);
    Code.ABC(Op::Return, 0);
    Body->MaxRegisters = 2;
    Body->Code = std::move(Code).Finish();
    auto Id = ModuleValue->AddFunction(Body);
    Vm Limited(ModuleValue, 1);
    auto Full = Limited.AddToRoot(Value::FromScript(Limited.CreateScriptObject()));
    try
    {
        Limited.Run(Id);
    }
    catch (const std::bad_alloc&)
    {
        return;
    }
    throw std::runtime_error("allocation limit did not reach fatal host path");
}

void BlockExternalResourcesAcrossGenerations()
{
    auto Source = Compile("def idle() { return 0; }");
    Vm Machine(Source.Program);
    auto TriggerMinor = [&]
    {
        const auto Before = Machine.GetGcStatistics();
        while (Machine.GetScriptObjectCount() < Before.NextCollectionObjectCount)
            Machine.CreateScriptObject();
        Machine.Run(Source.Functions.at("idle"));
        Check(Machine.GetGcStatistics().MinorCollectionCount > Before.MinorCollectionCount,
              "expected automatic minor GC");
    };
    auto Root = Machine.AddToRoot(Value::FromScript(Machine.CreateArray()));

    // 1) Inline Array -> External Array, 2) Open Object -> External Slots, 3) Open Object -> Dictionary.
    auto* ExtArr = Machine.CreateArray();
    for (int I = 0; I < 96; ++I)
        ExtArr->AppendArray(Value::Number(I * 3));
    auto* ExtObj = Machine.CreateScriptObject();
    for (int I = 0; I < 16; ++I)
        ExtObj->SetRaw(Value::String("f" + std::to_string(I)), Value::Number(I + 100));
    auto* DictObj = Machine.CreateScriptObject();
    for (int I = 0; I < 80; ++I)
        DictObj->SetRaw(Value::String("k" + std::to_string(I)), Value::Number(I * 7));

    Root.Get().AsScriptObject()->AppendArray(Value::FromScript(ExtArr));
    Root.Get().AsScriptObject()->AppendArray(Value::FromScript(ExtObj));
    Root.Get().AsScriptObject()->AppendArray(Value::FromScript(DictObj));

    // Also create dead external-resource objects in the same nursery blocks to verify dead-object sweep.
    for (int I = 0; I < 64; ++I)
    {
        auto* DeadArr = Machine.CreateArray();
        for (int J = 0; J < 40; ++J)
            DeadArr->AppendArray(Value::Number(J));
        auto* DeadDict = Machine.CreateScriptObject();
        for (int J = 0; J < 48; ++J)
            DeadDict->SetRaw(Value::String("d" + std::to_string(J)), Value::Number(J));
    }

    auto VerifyPayload = [&]()
    {
        Check(ExtArr->GetArrayLength() == 96 && ExtArr->GetArrayElement(95).AsNumber() == 285,
              "external array payload corrupted across GC");
        Check(ExtObj->GetRaw(Value::String("f15")).value().AsNumber() == 115,
              "external slots object corrupted across GC");
        Check(DictObj->GetRaw(Value::String("k79")).value().AsNumber() == 553,
              "dictionary object corrupted across GC");
    };

    // New -> Survival -> Old -> Major GC.
    TriggerMinor();
    VerifyPayload();
    TriggerMinor();
    VerifyPayload();
    Machine.CollectGarbage();
    VerifyPayload();

    // Drop roots and collect so external buffers/dictionaries are reclaimed cleanly without double-free.
    Root.Reset();
    Machine.CollectGarbage();
    Check(Machine.GetScriptObjectCount() == 0, "external-resource objects leaked after major GC");
}

void DirtyRootClosureAndNativeVisibility()
{
    auto Compiled = Compile(R"(
        def idle() { return 0; }
        def makeClosure(seed: number): () -> number {
            var box = [seed, seed + 1];
            var tag = "y" + "o" + "u" + "n" + "g";
            return @[box, tag](): number {
                if (tag == "young") { return box[0] + box[1]; }
                return -1;
            };
        }
        def callClosure(fn: () -> number): number { return fn(); }
    )");
    Vm Machine(Compiled.Program);
    Check(!Compiled.Initialize(Machine).IsError(), "closure dirty-root init failed");
    auto TriggerMinor = [&]
    {
        const auto Before = Machine.GetGcStatistics();
        while (Machine.GetScriptObjectCount() < Before.NextCollectionObjectCount)
            Machine.CreateScriptObject();
        Machine.Run(Compiled.Functions.at("idle"));
        Check(Machine.GetGcStatistics().MinorCollectionCount > Before.MinorCollectionCount,
              "expected automatic minor GC");
    };

    // Promote a container to Old generation first.
    auto OldHolder = Machine.AddToRoot(Value::FromScript(Machine.CreateArray()));
    TriggerMinor();
    TriggerMinor();

    // Create a young closure capturing a young array + young concatenated string, store into OldHolder.
    auto Closure = Machine.Run(Compiled.Functions.at("makeClosure"), {Value::Number(20)});
    Check(!Closure.IsError(), "makeClosure failed");
    OldHolder.Get().AsScriptObject()->AppendArray(Closure);

    // Also attach a young ScriptObject and young string to a NativeObject AFTER registration.
    auto Host = std::make_shared<HostNative>();
    Machine.RegisterNativeObject(Host);
    auto HostValue = Machine.AddToRoot(Value::FromObject(Host));
    TriggerMinor();
    auto* YoungObj = Machine.CreateScriptObject();
    YoungObj->SetRaw(Value::String("v"), Value::Number(777));
    auto YoungObjVal = Value::FromScript(YoungObj);
    Host->SetGcVisibleMember("youngObj", YoungObjVal);
    Host->SetGcVisibleMember("youngStr", Value::String("short_y"));

    // Run two Minor GCs so everything must survive New -> Survival -> Old via dirty/native roots.
    TriggerMinor();
    TriggerMinor();

    auto Out = Machine.Run(Compiled.Functions.at("callClosure"),
                           {OldHolder.Get().AsScriptObject()->GetArrayElement(0)});
    Check(!Out.IsError() && Out.AsNumber() == 41, "young closure captures lost across minor GC");
    Machine.ValidateOwnedValue(YoungObjVal);
    Check(YoungObj->GetRaw(Value::String("v")).value().AsNumber() == 777,
          "late NativeObject GC-visible member lost across minor GC");
    HostValue.Reset();
}

void StaleBorrowedPointerAfterBlockReuseAndTrim()
{
    auto Source = Compile("def idle() { return 0; }");
    Vm Machine(Source.Program);
    auto TriggerMinor = [&]
    {
        const auto Before = Machine.GetGcStatistics();
        while (Machine.GetScriptObjectCount() < Before.NextCollectionObjectCount)
            Machine.CreateScriptObject();
        Machine.Run(Source.Functions.at("idle"));
    };

    // Phase 1: Fill several 16KB blocks, record an unrooted raw pointer, sweep & reuse blocks.
    ScriptObject* Stale = nullptr;
    for (int I = 0; I < 1200; ++I)
    {
        auto* Obj = Machine.CreateScriptObject();
        if (I == 10)
            Stale = Obj;
    }
    auto StaleVal = Value::FromScript(Stale);
    Machine.ValidateOwnedValue(StaleVal);
    TriggerMinor();
    Reject([&] { Machine.ValidateOwnedValue(StaleVal); }, "reclaimed object still reported as owned");

    // Reallocate to reuse the exact recycled nursery block slots with new AllocationIds.
    auto Live = Machine.AddToRoot(Value::FromScript(Machine.CreateArray()));
    for (int I = 0; I < 1200; ++I)
        Live.Get().AsScriptObject()->AppendArray(Value::FromScript(Machine.CreateScriptObject()));
    Reject([&] { Machine.ValidateOwnedValue(StaleVal); }, "stale pointer aliased recycled slot");
    Live.Reset();
    Machine.CollectGarbage();

    // Phase 2: Allocate a large spike (> 100 blocks), drop all, then run multiple light Minor GCs
    // so adaptive FreeBlocks trimming destroys blocks back to the OS.
    ScriptObject* TrimmedStale = nullptr;
    for (int I = 0; I < 40000; ++I)
    {
        auto* Obj = Machine.CreateScriptObject();
        if (I == 35000)
            TrimmedStale = Obj;
    }
    auto TrimmedStaleVal = Value::FromScript(TrimmedStale);
    auto Survivor = Machine.AddToRoot(Value::FromScript(Machine.CreateScriptObject()));
    Survivor.Get().AsScriptObject()->SetRaw(Value::String("ok"), Value::Number(99));
    for (int I = 0; I < 10; ++I)
        TriggerMinor();
    // ValidateOwnedValue must safely reject without dereferencing freed OS memory.
    Reject([&] { Machine.ValidateOwnedValue(TrimmedStaleVal); }, "trimmed block pointer still reported as owned");
    Machine.ValidateOwnedValue(Survivor.Get());
    Check(Survivor.Get().AsScriptObject()->GetRaw(Value::String("ok")).value().AsNumber() == 99,
          "survivor corrupted after adaptive FreeBlocks trimming");
}

void SmallObjectLimitFastPathClamping()
{
    auto Compiled = Compile(R"(
        def churn(n: number): number {
            var last: Array<number> = [];
            for (var i = 0; i < n; i += 1) {
                last = [i];
            }
            return last[0];
        }
    )");
    // Limit smaller than a single 16KB nursery block (~250 ScriptObjects).
    Vm Limited(Compiled.Program, 80);
    Check(!Compiled.Initialize(Limited).IsError(), "small-limit init failed");
    auto Res = Limited.Run(Compiled.Functions.at("churn"), {Value::Number(500)});
    Check(!Res.IsError() && Res.AsNumber() == 499, "small ScriptObjectLimit failed to trigger GC cleanly");
    Check(Limited.GetScriptObjectCount() <= 80, "small ScriptObjectLimit exceeded");
}
} // namespace

int RunM3Tests(int, char**)
{
    try
    {
        CyclesAndRoots();
        NativeVisibilityAndBoundaries();
        GlobalRoots();
        GenerationalCollection();
        MajorCollectionAfterBatch();
        WrapperPressure();
        SparseOwnershipAfterCollection();
        AdaptiveNursery();
        LargeOldGeneration();
        CompactArrayAccounting();
        InstanceStorage();
        RecycledBuffers();
        AutomaticCollection();
        CollectionPendingAtThreshold();
        NativeCollectionDeferral();
        CollectionAfterWindowReuse(JitMode::Off);
        for (bool Both : {false, true})
            SparseRegisterRoots(JitMode::Off, Both);
#if FEATHER_ENABLE_JIT
        CollectionAfterWindowReuse(JitMode::Eager);
        for (bool Both : {false, true})
            SparseRegisterRoots(JitMode::Eager, Both);
#endif
        FatalAllocationPath();
        BlockExternalResourcesAcrossGenerations();
        DirtyRootClosureAndNativeVisibility();
        StaleBorrowedPointerAfterBlockReuseAndTrim();
        SmallObjectLimitFastPathClamping();
        NativeRegistryChurn();
        BoxedValues();
        ShortStringReuse();
        SubstringStorageAndWrapperPressure();
        std::cout << "M3 tests passed\n";
        return 0;
    }
    catch (const std::exception& Failure)
    {
        std::cerr << "M3 tests failed: " << Failure.what() << '\n';
        return 1;
    }
}
