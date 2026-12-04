#include "StringMembers.hpp"
#include <algorithm>
#include <cmath>

namespace Feather::StringMembers {
namespace {
constexpr Method Methods[] = {
    {Op::Equals, "Equals", "bool", {"string"}},
    {Op::Contains, "Contains", "bool", {"string"}},
    {Op::StartsWith, "StartsWith", "bool", {"string"}},
    {Op::EndsWith, "EndsWith", "bool", {"string"}},
    {Op::IndexOf, "IndexOf", "number", {"string", "number"}, true},
    {Op::LastIndexOf, "LastIndexOf", "number", {"string", "number"}, true},
    {Op::Substring, "Substring", "string", {"number", "number"}, true},
    {Op::Split, "Split", "Array", {"string"}},
    {Op::Trim, "Trim", "string"},
    {Op::TrimStart, "TrimStart", "string"},
    {Op::TrimEnd, "TrimEnd", "string"},
    {Op::ToLower, "ToLower", "string"},
    {Op::ToUpper, "ToUpper", "string"},
    {Op::Replace, "Replace", "string", {"string", "string"}},
};

bool Boundary(std::string_view Text, size_t Index) {
    return Index == Text.size() || (static_cast<unsigned char>(Text[Index]) & 0xc0) != 0x80;
}

class BoundMethod final : public NativeObject {
public:
    BoundMethod(Vm& Machine, std::weak_ptr<void> Lifetime, Value Receiver, const Method& M)
        : Machine(Machine), Lifetime(std::move(Lifetime)), Receiver(std::move(Receiver)), M(M) {}
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    bool IsCallable() const override { return true; }
    Value Call(const std::vector<Value>& Args) override {
        if (Lifetime.expired()) return Value::Error("string method VM is no longer available");
        auto Error = [&](const char* Message) { return Value::Error("string." + std::string(M.Name) + Message); };
        if (!M.AcceptsCount(Args.size())) return Error(" received the wrong number of arguments");
        const std::string_view Text = Receiver.AsString();
        std::array<size_t, 2> Numbers{};
        for (size_t I = 0; I < Args.size(); ++I) {
            if (std::string_view(M.Parameters[I]) == "string") {
                if (Args[I].GetType() != ValueType::String) return Error(" expects a string argument");
            } else {
                if (Args[I].GetType() != ValueType::Number) return Error(" expects a number argument");
                const double N = Args[I].AsNumber();
                if (!(N >= 0 && N <= static_cast<double>(Text.size()) && std::trunc(N) == N))
                    return Error(" byte range out of bounds");
                Numbers[I] = static_cast<size_t>(N);
            }
        }
        switch (M.Action) {
        case Op::Equals: return Value::Bool(Receiver.Equals(Args[0]));
        case Op::Contains: return Value::Bool(Text.find(Args[0].AsString()) != Text.npos);
        case Op::StartsWith: return Value::Bool(Text.starts_with(Args[0].AsString()));
        case Op::EndsWith: return Value::Bool(Text.ends_with(Args[0].AsString()));
        case Op::IndexOf: case Op::LastIndexOf: {
            const auto& Needle = Args[0].AsString();
            auto Pos = M.Action == Op::IndexOf ? Text.find(Needle, Numbers[1])
                : Text.rfind(Needle, Args.size() == 2 ? Numbers[1] : Text.size());
            return Value::Number(Pos == Text.npos ? -1 : static_cast<double>(Pos));
        }
        case Op::Substring: {
            auto Start = Numbers[0], Remaining = Text.size() - Start;
            auto Length = Args.size() == 2 ? Numbers[1] : Remaining;
            if (Length > Remaining || !Boundary(Text, Start) || !Boundary(Text, Start + Length))
                return Error(" requires an in-range UTF-8 byte range");
            return Value::String(std::string(Text.substr(Start, Length)));
        }
        case Op::Split: {
            const auto& Separator = Args[0].AsString();
            if (Separator.empty()) return Error(" requires a nonempty separator");
            auto* Parts = Machine.CreateArray();
            size_t Start = 0;
            for (;;) {
                auto End = Text.find(Separator, Start);
                Parts->AppendArray(Value::String(std::string(Text.substr(Start, End - Start))));
                if (End == Text.npos) break;
                Start = End + Separator.size();
            }
            return Value::FromScript(Parts);
        }
        case Op::Trim: case Op::TrimStart: case Op::TrimEnd: {
            constexpr auto Space = " \t\n\r\f\v";
            auto Result = Text;
            if (M.Action != Op::TrimEnd) Result.remove_prefix(std::min(Result.find_first_not_of(Space), Result.size()));
            if (M.Action != Op::TrimStart) Result = Result.substr(0, Result.find_last_not_of(Space) + 1);
            return Value::String(std::string(Result));
        }
        case Op::ToLower: case Op::ToUpper: {
            std::string Result(Text);
            for (char& C : Result) {
                if (M.Action == Op::ToLower && C >= 'A' && C <= 'Z') C += 'a' - 'A';
                else if (M.Action == Op::ToUpper && C >= 'a' && C <= 'z') C -= 'a' - 'A';
            }
            return Value::String(std::move(Result));
        }
        case Op::Replace: {
            const auto& Old = Args[0].AsString();
            if (Old.empty()) return Error(" requires a nonempty old value");
            std::string Result;
            size_t Start = 0;
            for (auto At = Text.find(Old); At != Text.npos; At = Text.find(Old, Start)) {
                Result.append(Text.substr(Start, At - Start));
                Result.append(Args[1].AsString());
                Start = At + Old.size();
            }
            Result.append(Text.substr(Start));
            return Value::String(std::move(Result));
        }
        }
        throw std::logic_error("invalid string method");
    }
private:
    Vm& Machine;
    std::weak_ptr<void> Lifetime;
    Value Receiver;
    const Method& M;
};
}

const Method* Find(std::string_view Name) {
    for (const auto& M : Methods) if (M.Name == Name) return &M;
    return nullptr;
}

Value Get(Vm& Machine, std::weak_ptr<void> Lifetime, Value Receiver, std::string_view Name) {
    if (Name == "Length") return Value::Number(static_cast<double>(Receiver.AsString().size()));
    if (auto* M = Find(Name))
        return Value::FromObject(std::make_shared<BoundMethod>(Machine, std::move(Lifetime), std::move(Receiver), *M));
    return Value::Error("unknown string member");
}
}
