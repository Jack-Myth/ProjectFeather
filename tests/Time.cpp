#include "../modules/time/Time.h"
#include <Feather/Compiler.h>
#include <Feather/Import.h>
#include <Feather/NativeModule.h>

#include <cmath>
#include <iostream>
#include <span>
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

class Host final : public TimeHost
{
public:
    double Monotonic() override
    {
        return Now;
    }

    double UnixTime() override
    {
        return Wall;
    }

    void Sleep(double Seconds) override
    {
        Now += Seconds;
    }

    void SleepUntil(double Deadline) override
    {
        Now = std::max(Now, Deadline);
    }

    double Now = 10;
    double Wall = 1000;
};

Value Call(const Value& Module, const char* Name, std::vector<Value> Arguments = {})
{
    auto Native = dynamic_cast<NativeObject*>(Module.AsObject());
    auto Function = Native->GetMember(Value::String(Name));
    return dynamic_cast<NativeObject*>(Function.AsObject())->Call(Arguments);
}
} // namespace

int RunTimeTests(int, char**)
{
    try
    {
        auto Program = Compile("def main(): void {}");
        Vm Machine(Program.Program);
        auto Fake = std::make_shared<Host>();
        TimeLibrary Library(Machine, Fake);
        auto Time = Library.GetModule();

        auto ClockClass = Time.AsNativeObject()->GetMember(Value::String("Clock"));
        auto Method = [&](const char* Name, Value Self)
        {
            auto Ref = ClockClass.AsNativeObject()->GetMember(Value::String(Name));
            return Machine.Call(Ref.AsNativeObject()->GetMember(Value::String("Invoke")), {Self});
        };
        Check(Call(Time, "Monotonic").AsNumber() == 10, "monotonic time mismatch");
        Check(Call(Time, "UnixTime").AsNumber() == 1000, "Unix time mismatch");
        auto Utc = Call(Time, "ToUtc", {Value::Number(0)});
        Check(Utc.AsNativeObject()->GetInstanceClass()->GetId().Name == "DateTime", "UTC calendar type");
        Check(Utc.AsNativeObject()->SetMember(Value::String("Year"), Value::Number(0)).IsError(), "mutable calendar");
        auto Offset = Call(Time, "LocalOffsetSeconds", {Value::Number(Fake->Wall)});
        Check(!Offset.IsError() && Offset.Equals(Call(Time, "LocalOffsetSeconds")) &&
                  Offset.Equals(Call(Time, "LocalOffsetSeconds", {Value{}})),
              "current offset must use host clock");
        Check(Call(Time, "FromUtc", {Value::Number(1900), Value::Number(2), Value::Number(29)}).IsError(),
              "invalid leap day accepted");
        Check(Call(Time, "ParseIso8601", {Value::String("1969-12-31T23:59:59.500Z")}).AsNumber() == -0.5,
              "negative fractional Unix timestamp");
        auto Clock = Call(Time, "CreateClock");
        Check(!Call(Time, "Sleep", {Value::Number(0.25)}).IsError(), "sleep failed");
        Check(std::abs(Method("Tick", Clock).AsNumber() - 0.25) < 1e-9, "clock tick mismatch");
        Check(!Call(Time, "SleepUntil", {Value::Number(12)}).IsError() && Fake->Now == 12, "sleep until mismatch");
        Check(!Method("Reset", Clock).IsError(), "clock reset failed");
        Fake->Now += 0.5;
        Check(std::abs(Method("Tick", Clock).AsNumber() - 0.5) < 1e-9, "clock reset baseline mismatch");
        Check(Call(Time, "Sleep", {Value::Number(-1)}).IsError(), "negative sleep was accepted");
        Check(Method("Tick", Value{}).IsError(), "invalid Clock was accepted");

        NativeModuleGuid TestGuid{{0x52}};

        struct Counter
        {
            double Add(double N) const
            {
                return N + 1;
            }
        };

        using Type = NativeValueType;
        NativeModuleDeclaration Schema{TestGuid, "probe"};
        auto& Methods = Schema.Classes["Counter"].Methods;
        Methods.emplace("Add", NativeSignature{Type::Number, {{"n", Type::Number}}});
        Methods.emplace("Sum", NativeSignature{Type::Number,
                                               {{"start", Type::Number, Value::Number(4)}},
                                               NativeParameter{"values", Type::Number}});
        auto Decl = CompileNativeDeclarations(Schema.Describe());
        auto RegisterCounter = [&](NativeModuleBuilder& Builder) -> NativeClass<Counter>&
        {
            auto& C = Builder.Class<Counter>("Counter");
            C.Method<&Counter::Add>("Add", Methods.at("Add"));
            C.Method("Sum", Methods.at("Sum"),
                     [](NativeCallFrame& Frame)
                     {
                         double N = Frame.ArgumentOrDefault(0).AsNumber();
                         for (std::size_t I = 1; I < Frame.Arguments().size(); ++I)
                             N += Frame.Argument(I).AsNumber();
                         return Value::Number(N);
                     });
            return C;
        };
        NativeModuleBuilder Incomplete(Machine, Schema);
        Incomplete.Class<Counter>("Counter");
        bool Rejected = false;
        try
        {
            Incomplete.Build();
        }
        catch (const std::logic_error&)
        {
            Rejected = true;
        }
        Check(Rejected, "missing runtime method bindings were accepted");
        auto Resolve = [&](std::string_view) -> std::optional<CompiledProgram>
        {
            return Decl;
        };
        auto User = Compile(R"(
            import p from "probe";
            def Sum(c: p.Counter): number {
                var method = p.Counter.Sum;
                return c.Sum() + method.Invoke(c, 1, 2, 3) + c.Add(4);
            }
        )",
                            Resolve);
        for (const auto& P : {User, DeserializeProgram(SerializeProgram(User))})
        {
            Vm V(P.Program);
            NativeModuleBuilder B(V, Schema);
            auto& C = RegisterCounter(B);
            auto Module = B.Build();
            RegisterModuleImport(V, [&](auto, auto) { return Module; });
            Check(!P.Initialize(V).IsError(), "native module initialization failed");
            auto Result = V.Run(P.Functions.at("Sum"), {C.New()});
            Check(!Result.IsError() && Result.AsNumber() == 15, "native default/rest/method reference mismatch");
            Check(V.Run(P.Functions.at("Sum"), {Value::Number(1)}).IsError(), "wrong native class accepted");
        }
        for (auto Source : {"import p from \"probe\"; def F(c: p.Counter) { c.Sum(1, true); }",
                            "import p from \"probe\"; def F(c: p.Counter) { c.Add(); }",
                            "import p from \"probe\"; var c = p.Counter();"})
        {
            bool Failed = false;
            try
            {
                Compile(Source, Resolve);
            }
            catch (const std::exception&)
            {
                Failed = true;
            }
            Check(Failed, "invalid native call compiled");
        }

        std::cout << "Time tests passed\n";
        return 0;
    }
    catch (const std::exception& Failure)
    {
        std::cerr << "Time tests failed: " << Failure.what() << '\n';
        return 1;
    }
}
