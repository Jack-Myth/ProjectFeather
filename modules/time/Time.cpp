// time 原生模块核心实现：提供单调时钟、Unix 时间、基于 VM Idle 协作休眠的 Sleep/SleepUntil 及 Clock 计时器。
#include "Time.h"
#include <Feather/NativeModule.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <stdexcept>
#include <thread>
#include <utility>

namespace Feather
{
namespace
{

double Duration(const Value& Input, const char* Call)
{
    if (!Input.IsNumeric() || !std::isfinite(Input.AsNumber()) || Input.AsNumber() < 0)
        throw std::invalid_argument(std::string(Call) + " expects a finite non-negative number of seconds");
    return Input.AsNumber();
}

// 基于单调时钟的增量计时器，Tick 返回距上次调用经过的非负秒数。
class Clock final
{
public:
    explicit Clock(std::shared_ptr<TimeHost> Host) : Host(std::move(Host))
    {
        Reset();
    }

    double Tick()
    {
        auto Now = Host->Monotonic();
        auto Result = std::max(0.0, Now - Last);
        Last = Now;
        return Result;
    }

    void Reset()
    {
        Last = Host->Monotonic();
    }

private:
    std::shared_ptr<TimeHost> Host;
    double Last = 0;
};

template <class ClockType> double ClockSeconds() noexcept
{
    return std::chrono::duration<double>(ClockType::now().time_since_epoch()).count();
}

// 默认系统时钟宿主实现，直接委托给 std::chrono 与 std::this_thread::sleep_for。
class SystemTimeHost final : public TimeHost
{
public:
    double Monotonic() override
    {
        return ClockSeconds<std::chrono::steady_clock>();
    }

    double UnixTime() override
    {
        return ClockSeconds<std::chrono::system_clock>();
    }

    void Sleep(double Seconds) override
    {
        std::this_thread::sleep_for(std::chrono::duration<double>(Seconds));
    }

    void SleepUntil(double Deadline) override
    {
        auto Remaining = Deadline - Monotonic();
        if (Remaining > 0)
            Sleep(Remaining);
    }
};

} // namespace

std::shared_ptr<TimeHost> CreateSystemTimeHost()
{
    return std::make_shared<SystemTimeHost>();
}

TimeLibrary::TimeLibrary(Vm& Machine) : TimeLibrary(Machine, CreateSystemTimeHost())
{
}

// 导出 time 模块的 Clock 类型、时钟查询、协作休眠及日历绑定（系统时钟模式下启用 FastFunction）。
void ExportTime(NativeRegistry& Registry, bool SystemClock)
{
    ExportCalendar(Registry);
    using Type = NativeValueType;
    auto Clocks = Registry.Class<Clock>("Clock");
    Clocks.Method<&Clock::Tick>("Tick");
    Clocks.Method<&Clock::Reset>("Reset");
    auto HostFor = [](NativeCallFrame& Frame)
    {
        return std::any_cast<std::shared_ptr<TimeHost>>(Frame.Machine().ModuleState(TimeModuleGuid));
    };
    if (SystemClock)
    {
        Registry.FastFunction("Monotonic", &ClockSeconds<std::chrono::steady_clock>);
        Registry.FastFunction("UnixTime", &ClockSeconds<std::chrono::system_clock>);
    }
    else
    {
        Registry.Function("Monotonic", {Type::Number, {}},
                          [HostFor](NativeCallFrame& Frame) { return Value::Number(HostFor(Frame)->Monotonic()); });
        Registry.Function("UnixTime", {Type::Number, {}},
                          [HostFor](NativeCallFrame& Frame) { return Value::Number(HostFor(Frame)->UnixTime()); });
    }
    Registry.Function("Sleep", {Type::Void, {{"seconds", Type::Number}}},
                      [HostFor](NativeCallFrame& Frame)
                      {
                          auto Host = HostFor(Frame);
                          return Frame.Machine().Idle(
                              Duration(Frame.Argument(0), "Sleep"), [Host] { return Host->Monotonic(); },
                              [Host](double Seconds) { Host->Sleep(Seconds); });
                      });
    Registry.Function("SleepUntil", {Type::Void, {{"deadline", Type::Number}}},
                      [HostFor](NativeCallFrame& Frame)
                      {
                          auto Host = HostFor(Frame);
                          return Frame.Machine().Idle(
                              std::max(0.0, Duration(Frame.Argument(0), "SleepUntil") - Host->Monotonic()),
                              [Host] { return Host->Monotonic(); }, [Host](double Seconds) { Host->Sleep(Seconds); });
                      });
    Registry.Function("CreateClock", {Clocks.Key.Id, {}}, [Key = Clocks.Key, HostFor](NativeCallFrame& Frame)
                      { return Key.In(Frame.Machine()).New(HostFor(Frame)); });
}

TimeLibrary::TimeLibrary(Vm& Machine, std::shared_ptr<TimeHost> Host)
{
    if (!Host)
        throw std::invalid_argument("time requires a host clock");
    NativeRegistry Registry(TimeModuleGuid, "time");
    ExportTime(Registry, dynamic_cast<SystemTimeHost*>(Host.get()) != nullptr);
    ModuleObject = Registry.Install(Machine);
    Machine.ModuleState(TimeModuleGuid) = std::move(Host);
}

TimeLibrary::~TimeLibrary() = default;

Value TimeLibrary::GetModule() const
{
    return ModuleObject;
}

} // namespace Feather
