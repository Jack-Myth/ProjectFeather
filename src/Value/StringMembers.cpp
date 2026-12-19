// 实现字符串内置成员方法（UTF-8 边界安全的 Substring、查询、分割、裁剪、大小写转换与替换）及绑定方法对象。
#include "StringMembers.h"
#include <algorithm>
#include <cmath>

namespace Feather::StringMembers
{
namespace
{
// 判断字节偏移是否位于合法的 UTF-8 码点边界（非续字节 0b10xxxxxx 或位于字符串末尾）。
bool Boundary(std::string_view Text, size_t Index)
{
    return Index == Text.size() || (static_cast<unsigned char>(Text[Index]) & 0xc0) != 0x80;
}

bool InRange(double N, size_t Size)
{
    return N >= 0 && N <= static_cast<double>(Size) && std::trunc(N) == N;
}

VmValue Query(Op Action, std::string_view Text, std::string_view Needle, std::optional<double> Start) noexcept
{
    if (Start && !InRange(*Start, Text.size()))
        return {};
    switch (Action)
    {
    case Op::Equals:
        return VmValue::FromBool(Text == Needle);
    case Op::Contains:
        return VmValue::FromBool(Text.find(Needle) != Text.npos);
    case Op::StartsWith:
        return VmValue::FromBool(Text.starts_with(Needle));
    case Op::EndsWith:
        return VmValue::FromBool(Text.ends_with(Needle));
    case Op::IndexOf:
    case Op::LastIndexOf:
    {
        auto Pos = Action == Op::IndexOf ? Text.find(Needle, Start ? size_t(*Start) : 0)
                                         : Text.rfind(Needle, Start ? size_t(*Start) : Text.size());
        return VmValue::FromNumber(Pos == Text.npos ? -1 : static_cast<double>(Pos));
    }
    default:
        return {};
    }
}

// 绑定了字符串 receiver 的可调用方法对象；通过 weak_ptr 检测所属 VM 生命周期，防止悬垂调用。
class BoundMethod final : public TypedNativeCallable
{
public:
    BoundMethod(Vm& Machine, std::weak_ptr<void> Lifetime, Value Receiver, const Method& M)
        : Machine(Machine), Lifetime(std::move(Lifetime)), Receiver(std::move(Receiver)), M(M)
    {
    }

    Vm* SignatureVm() const override
    {
        return Lifetime.expired() ? nullptr : &Machine;
    }

    bool Matches(const TypeDescriptor& T) const override
    {
        return SignatureVm() && MatchesBuiltin(M, T);
    }

    Value Call(std::span<const Value> Args) override
    {
        if (Lifetime.expired())
            return Value::Error("string method VM is no longer available");
        return Invoke(Machine, Receiver, M, Args);
    }

private:
    Vm& Machine;
    std::weak_ptr<void> Lifetime;
    Value Receiver;
    const Method& M;
};
} // namespace

std::variant<uint8_t, const char*> ByteAt(std::string_view Text, std::optional<double> Index)
{
    if (!Index)
        return "string.ByteAt expects a number argument";
    if (!InRange(*Index, Text.size()) || *Index >= static_cast<double>(Text.size()))
        return "string.ByteAt byte range out of bounds";
    return static_cast<uint8_t>(Text[static_cast<size_t>(*Index)]);
}

// 按字节偏移切片并强制起止位置均为 UTF-8 码点边界，避免切出非法 UTF-8 序列。
std::variant<std::string_view, const char*> Substring(std::string_view Text, double First, std::optional<double> Count)
{
    if (!InRange(First, Text.size()) || (Count && !InRange(*Count, Text.size())))
        return "string.Substring byte range out of bounds";
    const auto Start = static_cast<size_t>(First), Remaining = Text.size() - Start;
    const auto Length = Count ? static_cast<size_t>(*Count) : Remaining;
    if (Length > Remaining || !Boundary(Text, Start) || !Boundary(Text, Start + Length))
        return "string.Substring requires an in-range UTF-8 byte range";
    return Text.substr(Start, Length);
}

// 供解释器与 JIT 直接调用的 NaN-boxing 位级快速查询入口，类型或越界不匹配时返回 UINT64_MAX 回退慢路径。
uint64_t QueryBits(uint32_t Method, uint64_t Receiver, uint64_t Needle, uint64_t Start) noexcept
{
    VmValue Text{Receiver}, Part{Needle};
    if (!Text.IsString() || !Part.IsString())
        return UINT64_MAX;
    std::optional<double> Index;
    if (Start != UINT64_MAX)
    {
        if (!VmValue{Start}.IsNumber())
            return UINT64_MAX;
        Index = VmValue{Start}.AsNumber();
    }
    auto Result = Query(Op(Method), Text.AsString(), Part.AsString(), Index);
    return Result.IsNull() ? UINT64_MAX : Result.Bits;
}

// 执行字符串内置方法通用分发，统一校验参数数量与类型。
Value Invoke(Vm& Machine, const Value& Receiver, const Method& M, std::span<const Value> Args)
{
    auto Error = [&](const char* Message)
    {
        return Value::Error("string." + std::string(M.Name) + Message);
    };
    if (!M.AcceptsCount(Args.size()))
        return Error(" received the wrong number of arguments");
    const std::string_view Text = Receiver.AsString();
    if (M.Action == Op::ByteAt)
    {
        std::optional<double> Index;
        if (Args[0].GetType() == ValueType::Number)
            Index = Args[0].AsNumber();
        if (Args[0].GetType() == ValueType::Byte)
            Index = Args[0].AsByte();
        auto Result = ByteAt(Text, Index);
        if (auto* Byte = std::get_if<uint8_t>(&Result))
            return Value::Byte(*Byte);
        return Value::Error(std::get<const char*>(Result));
    }
    if (M.Action == Op::Substring)
    {
        if (Args[0].GetType() != ValueType::Number || (Args.size() == 2 && Args[1].GetType() != ValueType::Number))
            return Error(" expects a number argument");
        auto Result =
            Substring(Text, Args[0].AsNumber(), Args.size() == 2 ? std::optional(Args[1].AsNumber()) : std::nullopt);
        if (auto* Slice = std::get_if<std::string_view>(&Result))
            return Value::String(std::string(*Slice));
        return Value::Error(std::get<const char*>(Result));
    }
    if (M.IsQuery())
    {
        if (Args[0].GetType() != ValueType::String)
            return Error(" expects a string argument");
        std::optional<double> Start;
        if (Args.size() == 2)
        {
            if (Args[1].GetType() != ValueType::Number)
                return Error(" expects a number argument");
            Start = Args[1].AsNumber();
        }
        auto Result = Query(M.Action, Text, Args[0].AsString(), Start);
        if (Result.IsNull())
            return Error(" byte range out of bounds");
        return Vm::ExportValue(Result);
    }
    for (const auto& Arg : Args)
        if (Arg.GetType() != ValueType::String)
            return Error(" expects a string argument");
    switch (M.Action)
    {
    case Op::Split:
    {
        const auto& Separator = Args[0].AsString();
        if (Separator.empty())
            return Error(" requires a nonempty separator");
        auto* Parts = Machine.CreateArray();
        size_t Start = 0;
        for (;;)
        {
            auto End = Text.find(Separator, Start);
            Parts->AppendArray(Value::String(std::string(Text.substr(Start, End - Start))));
            if (End == Text.npos)
                break;
            Start = End + Separator.size();
        }
        return Value::FromScript(Parts);
    }
    case Op::Trim:
    case Op::TrimStart:
    case Op::TrimEnd:
    {
        constexpr auto Space = " \t\n\r\f\v";
        auto Result = Text;
        if (M.Action != Op::TrimEnd)
            Result.remove_prefix(std::min(Result.find_first_not_of(Space), Result.size()));
        if (M.Action != Op::TrimStart)
            Result = Result.substr(0, Result.find_last_not_of(Space) + 1);
        return Value::String(std::string(Result));
    }
    case Op::ToLower:
    case Op::ToUpper:
    {
        std::string Result(Text);
        for (char& C : Result)
        {
            if (M.Action == Op::ToLower && C >= 'A' && C <= 'Z')
                C += 'a' - 'A';
            else if (M.Action == Op::ToUpper && C >= 'a' && C <= 'z')
                C -= 'a' - 'A';
        }
        return Value::String(std::move(Result));
    }
    case Op::Replace:
    {
        const auto& Old = Args[0].AsString();
        if (Old.empty())
            return Error(" requires a nonempty old value");
        std::string Result;
        size_t Start = 0;
        for (auto At = Text.find(Old); At != Text.npos; At = Text.find(Old, Start))
        {
            Result.append(Text.substr(Start, At - Start));
            Result.append(Args[1].AsString());
            Start = At + Old.size();
        }
        Result.append(Text.substr(Start));
        return Value::String(std::move(Result));
    }
    default:
        throw std::logic_error("invalid string method");
    }
}

Value Get(Vm& Machine, std::weak_ptr<void> Lifetime, Value Receiver, std::string_view Name)
{
    if (Name == "Length")
        return Value::Number(static_cast<double>(Receiver.AsString().size()));
    if (auto* M = Find(Name))
        return Value::FromObject(std::make_shared<BoundMethod>(Machine, std::move(Lifetime), std::move(Receiver), *M));
    return Value::Error("unknown string member");
}
} // namespace Feather::StringMembers
