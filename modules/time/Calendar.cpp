// time 原生模块的日历与时区子集：提供 DateTime 拆解、UTC/本地时间互转及 ISO 8601 解析与格式化。
#include "Time.h"
#include <Feather/NativeModule.h>
#include <chrono>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <ctime>

namespace Feather
{
namespace
{
using namespace std::chrono;
using T = NativeValueType;
using Stamp = sys_time<milliseconds>;
constexpr sys_days First = year{1} / January / 1;
constexpr sys_days End = year{10000} / January / 1;

int Field(double N, int Low, int High)
{
    if (!(N >= Low && N <= High) || N != std::trunc(N))
        throw std::invalid_argument("calendar field outside valid integer range");
    return static_cast<int>(N);
}

Stamp Civil(int Y, int M, int D, int H, int Min, int S, int Ms)
{
    year_month_day Date{year{Y}, month{unsigned(M)}, day{unsigned(D)}};
    if (!Date.ok())
        throw std::invalid_argument("invalid Gregorian date");
    return sys_days{Date} + hours{H} + minutes{Min} + seconds{S} + milliseconds{Ms};
}

Stamp Timestamp(double N)
{
    if (!(N >= duration<double>(First.time_since_epoch()).count() &&
          N < duration<double>(End.time_since_epoch()).count()))
        throw std::invalid_argument("timestamp outside years 0001..9999");
    // 缩放前先拆分整数与小数秒，避免大时间戳乘以 1000 时损失亚秒精度。
    double Whole = std::floor(N);
    auto Result = Stamp{seconds{static_cast<long long>(Whole)} + milliseconds{std::lround((N - Whole) * 1000)}};
    if (Result >= End)
        throw std::invalid_argument("timestamp rounds outside calendar range");
    return Result;
}

double Unix(Stamp Time)
{
    return duration<double>(Time.time_since_epoch()).count();
}

#ifndef _WIN32
std::tm LocalTm(std::time_t Raw)
{
    std::tm Result{};
    if (!localtime_r(&Raw, &Result))
        throw std::invalid_argument("local time unavailable");
    return Result;
}
#endif

seconds Offset(Stamp Time)
{
#ifdef _WIN32
    return current_zone()->get_info(Time).offset;
#else
    auto Whole = floor<seconds>(Time);
    auto Raw = static_cast<std::time_t>(Whole.time_since_epoch().count());
    if (Raw != Whole.time_since_epoch().count())
        throw std::invalid_argument("timestamp outside time_t range");
    auto Tm = LocalTm(Raw);
    auto Local = Civil(Tm.tm_year + 1900, Tm.tm_mon + 1, Tm.tm_mday, Tm.tm_hour, Tm.tm_min, Tm.tm_sec, 0);
    return duration_cast<seconds>(Local - Whole);
#endif
}

// 将本地墙钟时间转换为 UTC 时间戳（拒绝夏令时跳变不存在的时刻，重叠时刻取较早者）。
Stamp FromLocal(Stamp Wall)
{
#ifdef _WIN32
    local_time<milliseconds> Local{Wall.time_since_epoch()};
    auto Zone = current_zone();
    if (Zone->get_info(Local).result == local_info::nonexistent)
        throw std::invalid_argument("nonexistent local time");
    return Zone->to_sys(Local, choose::earliest);
#else
    auto Date = year_month_day{floor<days>(Wall)};
    hh_mm_ss Clock{Wall - floor<days>(Wall)};
    std::optional<Stamp> Earliest;
    for (int Dst : {-1, 0, 1})
    {
        std::tm Tm{};
        Tm.tm_year = int(Date.year()) - 1900;
        Tm.tm_mon = int(unsigned(Date.month())) - 1;
        Tm.tm_mday = int(unsigned(Date.day()));
        Tm.tm_hour = static_cast<int>(Clock.hours().count());
        Tm.tm_min = static_cast<int>(Clock.minutes().count());
        Tm.tm_sec = static_cast<int>(Clock.seconds().count());
        Tm.tm_isdst = Dst;
        auto Raw = std::mktime(&Tm);
        Stamp Candidate{seconds{Raw} + Clock.subseconds()};
        if (Candidate + Offset(Candidate) == Wall && (!Earliest || Candidate < *Earliest))
            Earliest = Candidate;
    }
    if (!Earliest)
        throw std::invalid_argument("nonexistent or unsupported local time");
    return *Earliest;
#endif
}

struct Calendar
{
    int Year, Month, Day, Hour, Minute, Second, Millisecond, DayOfWeek, DayOfYear, OffsetSeconds;
};

Calendar BreakDown(Stamp Time, bool Local)
{
    auto Delta = Local ? Offset(Time) : seconds{0};
    auto Wall = Time + Delta;
    if (Wall < First || Wall >= End)
        throw std::invalid_argument("local date outside calendar range");
    auto Date = floor<days>(Wall);
    year_month_day Parts{Date};
    hh_mm_ss Clock{Wall - Date};
    return {int(Parts.year()),
            int(unsigned(Parts.month())),
            int(unsigned(Parts.day())),
            int(Clock.hours().count()),
            int(Clock.minutes().count()),
            int(Clock.seconds().count()),
            int(Clock.subseconds().count()),
            int(weekday{Date}.c_encoding()),
            int((Date - sys_days{Parts.year() / January / 1}).count()) + 1,
            int(Delta.count())};
}

std::string Format(Calendar C, bool Utc)
{
    char Buffer[64];
    std::snprintf(Buffer, sizeof Buffer, "%04d-%02d-%02dT%02d:%02d:%02d", C.Year, C.Month, C.Day, C.Hour, C.Minute,
                  C.Second);
    std::string Text = Buffer;
    if (C.Millisecond)
    {
        std::snprintf(Buffer, sizeof Buffer, ".%03d", C.Millisecond);
        Text += Buffer;
    }
    if (Utc)
        return Text + "Z";
    if (C.OffsetSeconds % 60)
        throw std::invalid_argument("ISO offset requires whole minutes");
    int N = std::abs(C.OffsetSeconds) / 60;
    std::snprintf(Buffer, sizeof Buffer, "%c%02d:%02d", C.OffsetSeconds < 0 ? '-' : '+', N / 60, N % 60);
    return Text + Buffer;
}

// 严格解析 ISO 8601 日期时间字符串（含可选小数秒与 Z/±HH:MM 时区偏移）为 Unix 秒数。
double Parse(std::string_view Text)
{
    std::size_t Pos = 0;
    auto Take = [&](char Ch)
    {
        if (Pos == Text.size() || Text[Pos] != Ch)
            return false;
        ++Pos;
        return true;
    };
    auto Need = [&](char Ch)
    {
        if (!Take(Ch))
            throw std::invalid_argument("invalid ISO 8601 separator");
    };
    auto Digit = [&]()
    {
        return Pos < Text.size() && Text[Pos] >= '0' && Text[Pos] <= '9';
    };
    auto Digits = [&](int Count, int Low, int High)
    {
        int Value = 0;
        while (Count--)
        {
            if (!Digit())
                throw std::invalid_argument("expected ISO 8601 digit");
            Value = Value * 10 + (Text[Pos++] - '0');
        }
        return Field(Value, Low, High);
    };
    int Y = Digits(4, 1, 9999);
    Need('-');
    int M = Digits(2, 1, 12);
    Need('-');
    int D = Digits(2, 1, 31);
    Need('T');
    int H = Digits(2, 0, 23);
    Need(':');
    int Min = Digits(2, 0, 59);
    Need(':');
    int S = Digits(2, 0, 59);
    std::string_view Fraction;
    if (Take('.'))
    {
        if (!Digit())
            throw std::invalid_argument("expected fractional seconds");
        auto Start = Pos;
        while (Digit())
            ++Pos;
        Fraction = Text.substr(Start, Pos - Start);
        auto Last = Fraction.find_last_not_of('0');
        Fraction = Fraction.substr(0, Last == Fraction.npos ? 0 : Last + 1);
    }
    int Delta = 0;
    if (!Take('Z') && !Take('z'))
    {
        bool Negative = Take('-');
        if (!Negative)
            Need('+');
        int Hours = Digits(2, 0, 23);
        Need(':');
        Delta = (Hours * 60 + Digits(2, 0, 59)) * (Negative ? -60 : 60);
    }
    if (Pos != Text.size())
        throw std::invalid_argument("trailing ISO 8601 text");
    auto Time = Civil(Y, M, D, H, Min, S, 0) - seconds{Delta};
    if (Time < First || Time >= End)
        throw std::invalid_argument("UTC date outside calendar range");
    if (Fraction.empty())
        return Unix(Time);
    // 先拼装完整带符号十进制串再一次性舍入为 binary64：
    // 对于 1970 年之前的负时间戳，-1 + .999 必须与字面量 -.001 精确等价。
    auto Whole = floor<seconds>(Time).time_since_epoch().count();
    std::string Decimal = Whole < 0 ? "-" + std::to_string(-Whole - 1) : std::to_string(Whole);
    Decimal += '.';
    auto Start = Decimal.size();
    Decimal += Fraction;
    if (Whole < 0)
    {
        for (auto I = Start; I < Decimal.size(); ++I)
            Decimal[I] = char('9' - Decimal[I] + '0');
        ++Decimal.back(); // 末尾零已提前裁剪，直接补码加 1 即可。
    }
    double Result = 0;
    auto Parsed = std::from_chars(Decimal.data(), Decimal.data() + Decimal.size(), Result, std::chars_format::fixed);
    if (Parsed.ec == std::errc::result_out_of_range)
        return Whole < 0 ? -0.0 : 0.0; // 下溢归零。
    if (Parsed.ec != std::errc{})
        throw std::invalid_argument("invalid fractional seconds");
    return Result;
}
} // namespace

// 注册 DateTime 类型及 ToUtc/ToLocal/FromUtc/FromLocal/ISO 8601 编解码函数。
void ExportCalendar(NativeRegistry& Module)
{
    auto DateTime = Module.Class<Calendar>("DateTime");
    DateTime.Property("Year", T::Number, [](const Calendar& C) { return Value::Number(C.Year); });
    DateTime.Property("Month", T::Number, [](const Calendar& C) { return Value::Number(C.Month); });
    DateTime.Property("Day", T::Number, [](const Calendar& C) { return Value::Number(C.Day); });
    DateTime.Property("Hour", T::Number, [](const Calendar& C) { return Value::Number(C.Hour); });
    DateTime.Property("Minute", T::Number, [](const Calendar& C) { return Value::Number(C.Minute); });
    DateTime.Property("Second", T::Number, [](const Calendar& C) { return Value::Number(C.Second); });
    DateTime.Property("Millisecond", T::Number, [](const Calendar& C) { return Value::Number(C.Millisecond); });
    DateTime.Property("DayOfWeek", T::Number, [](const Calendar& C) { return Value::Number(C.DayOfWeek); });
    DateTime.Property("DayOfYear", T::Number, [](const Calendar& C) { return Value::Number(C.DayOfYear); });
    DateTime.Property("OffsetSeconds", T::Number, [](const Calendar& C) { return Value::Number(C.OffsetSeconds); });
    NativeParameter TimestampArg{"unixSeconds", T::Number};
    for (bool Local : {false, true})
    {
        Module.Function(Local ? "ToLocal" : "ToUtc", {DateTime.Key.Id, {TimestampArg}},
                        [Local, Key = DateTime.Key](NativeCallFrame& F)
                        { return Key.In(F.Machine()).New(BreakDown(Timestamp(F.Argument(0).AsNumber()), Local)); });
        Module.Function(Local ? "FromLocal" : "FromUtc",
                        {T::Number,
                         {{"year", T::Number},
                          {"month", T::Number},
                          {"day", T::Number},
                          {"hour", T::Number, Value::Number(0)},
                          {"minute", T::Number, Value::Number(0)},
                          {"second", T::Number, Value::Number(0)},
                          {"millisecond", T::Number, Value::Number(0)}}},
                        [Local](NativeCallFrame& F)
                        {
                            auto Arg = [&](int I, int Lo, int Hi)
                            {
                                return Field(F.ArgumentOrDefault(I).AsNumber(), Lo, Hi);
                            };
                            auto Wall = Civil(Arg(0, 1, 9999), Arg(1, 1, 12), Arg(2, 1, 31), Arg(3, 0, 23),
                                              Arg(4, 0, 59), Arg(5, 0, 59), Arg(6, 0, 999));
                            auto Time = Local ? FromLocal(Wall) : Wall;
                            if (Time < First || Time >= End)
                                return Value::Error("UTC date outside calendar range");
                            return Value::Number(Unix(Time));
                        });
    }
    Module.Function(
        "LocalOffsetSeconds", {T::Number, {{"unixSeconds", T::Number, Value{}}}},
        [](NativeCallFrame& F)
        {
            auto& Input = F.ArgumentOrDefault(0);
            double N;
            if (Input.GetType() == ValueType::Null)
                N = std::any_cast<std::shared_ptr<TimeHost>>(F.Machine().ModuleState(TimeModuleGuid))->UnixTime();
            else if (Input.IsNumeric())
                N = Input.AsNumber();
            else
                return Value::Error("expected Unix seconds or null");
            return Value::Number(static_cast<double>(Offset(Timestamp(std::floor(N))).count()));
        });
    Module.Function("FormatIso8601", {T::String, {TimestampArg, {"utc", T::Bool, Value::Bool(true)}}},
                    [](NativeCallFrame& F)
                    {
                        bool Utc = F.ArgumentOrDefault(1).AsBool();
                        return Value::String(Format(BreakDown(Timestamp(F.Argument(0).AsNumber()), !Utc), Utc));
                    });
    Module.Function("ParseIso8601", {T::Number, {{"text", T::String}}},
                    [](NativeCallFrame& F) { return Value::Number(Parse(F.Argument(0).AsString())); });
}
} // namespace Feather
