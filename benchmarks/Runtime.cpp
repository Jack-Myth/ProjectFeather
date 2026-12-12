#include <Feather/Compiler.h>
#include <Feather/Import.h>
#if FEATHER_ENABLE_AOT
#include <Feather/Aot.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <stdexcept>

using namespace Feather;

namespace {
using Clock = std::chrono::steady_clock;
using Milliseconds = std::chrono::duration<double, std::milli>;

// Each workload returns the duration of its measured region. Compilation,
// module initialization and construction of the GC backlog happen outside it.
template<class Sample>
void Report(const char* Name, Sample Run) {
    Run(); // Warm up.
    std::array<double, 7> Times;
    for (auto& Time : Times) Time = Run().count();
    std::sort(Times.begin(), Times.end());
    std::cout << Name << ',' << Times[Times.size() / 2] << ',' << Times.back() << '\n';
}

void MeasureFunction(const char* Name, Vm& Machine, std::uint32_t Entry, double Expected) {
    Report(Name, [&] {
        auto Start = Clock::now();
        auto Result = Machine.Run(Entry);
        Milliseconds Elapsed = Clock::now() - Start;
        if (Result.AsNumber() != Expected) throw std::runtime_error(Name);
        return Elapsed;
    });
}

class Temporary final : public NativeObject {
public:
    ObjectType GetObjectType() const override { return ObjectType::Host; }
};
}

int main(int ArgCount, char** Arguments) {
    try {
        const auto Child = Compile(R"(
            export def arithmetic() {
                var i = 0;
                while (i < 500000) { i = i + 1; }
                return i;
            }
        )");
        auto Program = Compile(R"(
            import child;
            export def arithmetic() {
                var i = 0;
                while (i < 500000) { i = i + 1; }
                return i;
            }
            def numeric_loop() {
                var n = 0;
                var sum = 0;
                while (n < 500000) { sum = sum + n; n = n + 1; }
                return sum;
            }
            def members() {
                var item = object();
                item.width = 0;
                var i = 0;
                while (i < 200000) { item.width = (item.width as number) + 1; i = i + 1; }
                return item.width as number;
            }
            def module_loop() { return child.arithmetic(); }
            interface Incrementable {
                def Increment(): void;
            }
            class Counter implement Incrementable {
                var width: number = 0;
                def Increment(): void { this.width = this.width + 1; }
            }
            def class_members() {
                var item = Counter();
                var i = 0;
                while (i < 200000) { item.width = item.width + 1; i = i + 1; }
                return item.width;
            }
            def class_calls() {
                var item = Counter();
                var i = 0;
                while (i < 200000) { item.Increment(); i = i + 1; }
                return item.width;
            }
            def increment(item: Counter) { item.width = item.width + 1; }
            def function_calls() {
                var item = Counter();
                var i = 0;
                while (i < 200000) { increment(item); i = i + 1; }
                return item.width;
            }
            def increment_void(item: Counter): void { item.width = item.width + 1; }
            def function_calls_void() {
                var item = Counter();
                var i = 0;
                while (i < 200000) { increment_void(item); i = i + 1; }
                return item.width;
            }
            def array_function_calls() {
                var items = array();
                items.Add(Counter());
                var i = 0;
                while (i < 200000) { increment_void(items[0] as Counter); i = i + 1; }
                return (items[0] as Counter).width;
            }
            def array_method_calls() {
                var items = array();
                items.Add(Counter());
                var i = 0;
                while (i < 200000) { (items[0] as Counter).Increment(); i = i + 1; }
                return (items[0] as Counter).width;
            }
            def interface_calls() {
                var item = Counter();
                var target: Incrementable = item;
                var i = 0;
                while (i < 200000) { target.Increment(); i = i + 1; }
                return item.width;
            }
        )", [&](std::string_view Name) -> std::optional<CompiledProgram> {
            if (Name == "child") return Child;
            return std::nullopt;
        });
#if FEATHER_ENABLE_AOT
        std::shared_ptr<const Aot::NativeImage> Native;
        if (ArgCount == 3 && std::string_view(Arguments[1]) == "--aot") {
            Native = Aot::NativeImage::Load(Arguments[2]);
            Program = Native->Program;
        }
#endif
        Vm Machine(Program.Program);
        if (ArgCount == 2 && std::string_view(Arguments[1]) == "--jit=off") Machine.SetJitMode(JitMode::Off);
        else if (ArgCount == 2 && std::string_view(Arguments[1]) == "--jit=auto") Machine.SetJitMode(JitMode::Auto);
        else if (ArgCount == 2 && std::string_view(Arguments[1]) == "--jit=eager") Machine.SetJitMode(JitMode::Eager);
#if FEATHER_ENABLE_AOT
        else if (Native) {
            Machine.SetJitMode(JitMode::Off);
            Native->Bind(Machine);
        }
#endif
        else if (ArgCount != 1) throw std::invalid_argument("usage: runtime-bench [--jit=off|auto|eager]");
        const auto* ChildModule = &Child;
#if FEATHER_ENABLE_AOT
        if (Native) ChildModule = &Program;
#endif
        ChildModule->LoadInto(Machine, "child");
#if FEATHER_ENABLE_AOT
        if (Native) Native->Bind(Machine, "child");
#endif
        RegisterModuleImport(Machine, [&](std::string_view, std::string_view) { return Machine.GetModuleNamespace("child"); });
        if (ChildModule->InitializeModule(Machine, "child").IsError() || Program.Initialize(Machine).IsError())
            throw std::runtime_error("benchmark initialization failed");

        std::cout << std::fixed << std::setprecision(3) << "workload,median_ms,max_ms\n";
        for (int Count : {16, 256, 2048}) {
            std::string Source;
            for (int I = 0; I < Count; ++I)
                Source += "def f" + std::to_string(I) + "(x: number){return x * 2 + 1;}\n";
            auto Image = DeserializeProgram(SerializeProgram(Compile(Source)));
            auto Name = "module-load-" + std::to_string(Count);
            Report(Name.c_str(), [&] {
                auto Start = Clock::now();
                Vm Loaded(Image.Program);
                return Milliseconds(Clock::now() - Start);
            });
        }
        MeasureFunction("local-arithmetic", Machine, Program.Functions.at("arithmetic"), 500000);
        MeasureFunction("numeric-loop", Machine, Program.Functions.at("numeric_loop"), 124999750000);
        MeasureFunction("module-arithmetic", Machine, Program.Functions.at("module_loop"), 500000);
        MeasureFunction("member-read-write", Machine, Program.Functions.at("members"), 200000);
        MeasureFunction("class-read-write", Machine, Program.Functions.at("class_members"), 200000);
        MeasureFunction("class-free-function", Machine, Program.Functions.at("function_calls"), 200000);
        MeasureFunction("class-free-function-void", Machine, Program.Functions.at("function_calls_void"), 200000);
        MeasureFunction("array-free-function-void", Machine, Program.Functions.at("array_function_calls"), 200000);
        MeasureFunction("array-method", Machine, Program.Functions.at("array_method_calls"), 200000);
        MeasureFunction("class-method", Machine, Program.Functions.at("class_calls"), 200000);
        MeasureFunction("interface-method", Machine, Program.Functions.at("interface_calls"), 200000);
        Machine.CollectGarbage();
        Report("gc-expired-native", [&] {
            for (int I = 0; I < 32768; ++I)
                Machine.RegisterNativeObject(std::make_shared<Temporary>());
            // A live registered object must still be traced past the expired entries.
            auto Keeper = std::make_shared<Temporary>();
            Machine.RegisterNativeObject(Keeper);
            Keeper->SetGcVisibleMember("held", Value::FromScript(Machine.CreateScriptObject()));
            Machine.CreateScriptObject();
            auto Start = Clock::now();
            auto Collected = Machine.CollectGarbage();
            Milliseconds Elapsed = Clock::now() - Start;
            if (Collected != 1) throw std::runtime_error("unexpected GC result");
            Keeper.reset();
            if (Machine.CollectGarbage() != 1) throw std::runtime_error("GC retained the released object");
            return Elapsed;
        });
        return 0;
    } catch (const std::exception& Failure) {
        std::cerr << Failure.what() << '\n';
        return 1;
    }
}
