// 定义 ByteBuffer 内置成员方法的元数据表与操作码，供编译器和运行时共享。
#pragma once
#include <Feather/ByteBuffer.h>

namespace Feather::BufferMembers
{
enum class Op
{
    ToString,
    Get,
    Set,
    Fill,
    CopyFrom,
    Slice
};

struct Method
{
    Op Operation;
    const char* Name;
    const char* Result;
    unsigned Required, Count;
    const char* Parameters[4];
};

inline constexpr Method Methods[] = {
    {Op::ToString, "ToString", "string", 0, 0, {}},
    {Op::Get, "Get", "byte", 1, 1, {"number"}},
    {Op::Set, "Set", "void", 2, 2, {"number", "number"}},
    {Op::Fill, "Fill", "void", 1, 3, {"number", "number", "number"}},
    {Op::CopyFrom, "CopyFrom", "void", 1, 4, {"ByteBuffer", "number", "number", "number"}},
    {Op::Slice, "Slice", "ByteBuffer", 1, 2, {"number", "number"}},
};
// 保证 Methods 数组顺序与 Op 枚举值严格一致，支持按枚举下标 O(1) 索引。
static_assert(
    []
    {
        for (unsigned I = 0; I < std::size(Methods); ++I)
            if (unsigned(Methods[I].Operation) != I)
                return false;
        return true;
    }());
const ByteBufferStorage* Storage(NativeObject* Object);
Value Invoke(ByteBufferView& Owner, const Method& Member, std::span<const Value> Args);

inline const Method* Find(std::string_view Name)
{
    for (const auto& M : Methods)
        if (Name == M.Name)
            return &M;
    return nullptr;
}
} // namespace Feather::BufferMembers
