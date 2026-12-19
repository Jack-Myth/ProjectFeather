// 定义字符串（string）内置成员方法的元数据表、操作码及快速查询/调用接口。
#pragma once
#include "BuiltinMethod.h"
#include <array>
#include <variant>

namespace Feather::StringMembers
{
enum class Op
{
    Equals,
    Contains,
    StartsWith,
    EndsWith,
    IndexOf,
    LastIndexOf,
    ByteAt,
    Substring,
    Split,
    Trim,
    TrimStart,
    TrimEnd,
    ToLower,
    ToUpper,
    Replace
};

struct Method
{
    Op Action;
    std::string_view Name;
    const char* Result;
    std::array<const char*, 2> Parameters{};
    unsigned Required, Count;

    constexpr Method(Op Action, std::string_view Name, const char* Result, std::array<const char*, 2> Params = {},
                     bool OptionalLast = false)
        : Action(Action), Name(Name), Result(Result), Parameters(Params),
          Required(unsigned(Params[0] != nullptr) + unsigned(Params[1] != nullptr) - OptionalLast),
          Count(Required + OptionalLast)
    {
    }

    bool IsQuery() const
    {
        return Action <= Op::LastIndexOf;
    }

    bool AcceptsCount(size_t N) const
    {
        return N >= Required && N <= Count;
    }
};

// 字节码直接编码方法在表中的下标，而非通过常量池存储方法名。
inline constexpr Method Methods[] = {
    {Op::Equals, "Equals", "bool", {"string"}},
    {Op::Contains, "Contains", "bool", {"string"}},
    {Op::StartsWith, "StartsWith", "bool", {"string"}},
    {Op::EndsWith, "EndsWith", "bool", {"string"}},
    {Op::IndexOf, "IndexOf", "number", {"string", "number"}, true},
    {Op::LastIndexOf, "LastIndexOf", "number", {"string", "number"}, true},
    {Op::ByteAt, "ByteAt", "byte", {"number"}},
    {Op::Substring, "Substring", "string", {"number", "number"}, true},
    {Op::Split, "Split", "Array", {"string"}},
    {Op::Trim, "Trim", "string"},
    {Op::TrimStart, "TrimStart", "string"},
    {Op::TrimEnd, "TrimEnd", "string"},
    {Op::ToLower, "ToLower", "string"},
    {Op::ToUpper, "ToUpper", "string"},
    {Op::Replace, "Replace", "string", {"string", "string"}},
};

static_assert(
    []
    {
        for (unsigned I = 0; I < std::size(Methods); ++I)
            if (unsigned(Methods[I].Action) != I)
                return false;
        return true;
    }());

inline const Method* Find(std::string_view Name)
{
    for (const auto& M : Methods)
        if (M.Name == Name)
            return &M;
    return nullptr;
}

std::variant<uint8_t, const char*> ByteAt(std::string_view Text, std::optional<double> Index);
std::variant<std::string_view, const char*> Substring(std::string_view Text, double First, std::optional<double> Count);
// JIT/快速路径查询接口：入参 Start 为 UINT64_MAX 表示省略起始偏移；返回 UINT64_MAX 表示需回退到 VM 慢速路径。
uint64_t QueryBits(uint32_t Method, uint64_t Receiver, uint64_t Needle, uint64_t Start) noexcept;
Value Invoke(Vm& Machine, const Value& Receiver, const Method& M, std::span<const Value> Args);
Value Get(Vm& Machine, std::weak_ptr<void> Lifetime, Value Receiver, std::string_view Name);
} // namespace Feather::StringMembers
