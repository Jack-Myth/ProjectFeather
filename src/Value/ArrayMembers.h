// 定义数组（Array<T>）内置成员方法的元数据表与操作码，供编译器类型检查与 VM 运行时分发共享。
#pragma once
#include <string_view>

namespace Feather::ArrayMembers
{
enum class Operation
{
    Add,
    Remove,
    RemoveAt,
    Pop,
    Insert,
    Clear,
    Reserve,
    SetLength,
    Slice,
    Contains,
    IndexOf,
    Join
};

// 数组内置方法描述：包含必填/总参数数、泛型占位类型签名及写操作元素类型检查判定。
struct Method
{
    Operation Action;
    std::string_view Name;
    unsigned Required, Count;
    const char* Parameters[2];
    const char* Result;

    bool AcceptsCount(std::size_t N) const
    {
        return N >= Required && N <= Count;
    }

    bool ChecksElement(std::size_t N) const
    {
        return Action == Operation::Add || Action == Operation::Insert || (Action == Operation::SetLength && N == 2);
    }
};

inline constexpr Method Methods[] = {
    {Operation::Add, "Add", 1, 1, {"T"}, "bool"},
    {Operation::Remove, "Remove", 1, 1, {"T"}, "bool"},
    {Operation::RemoveAt, "RemoveAt", 1, 1, {"number"}, "bool"},
    {Operation::Pop, "Pop", 0, 0, {}, "T"},
    {Operation::Insert, "Insert", 2, 2, {"number", "T"}, "bool"},
    {Operation::Clear, "Clear", 0, 0, {}, "void"},
    {Operation::Reserve, "Reserve", 1, 1, {"number"}, "void"},
    {Operation::SetLength, "SetLength", 1, 2, {"number", "T"}, "void"},
    {Operation::Slice, "Slice", 1, 2, {"number", "number"}, "Array<T>"},
    {Operation::Contains, "Contains", 1, 1, {"T"}, "bool"},
    {Operation::IndexOf, "IndexOf", 1, 1, {"T"}, "number"},
    {Operation::Join, "Join", 0, 1, {"string"}, "string"},
};

inline const Method* Find(std::string_view Name)
{
    for (const auto& M : Methods)
        if (M.Name == Name)
            return &M;
    return nullptr;
}
} // namespace Feather::ArrayMembers
