// 定义基于 ValueType 的基础类型位掩码工具，用于数组元素与参数守卫的快速类型匹配。
#pragma once

#include <Feather/Runtime.h>
#include <bit>
#include <cmath>

namespace Feather
{

constexpr std::uint8_t TypeBit(ValueType Type)
{
    return static_cast<std::uint8_t>(1u << static_cast<unsigned>(Type));
}

// 返回基础类型名对应的位掩码；返回 0 表示复合/用户类型，需交由 Module::Accepts 执行完整检查。
inline std::uint8_t PrimitiveTypeMask(std::string_view Type)
{
    if (Type == "dynamic")
        return UINT8_MAX;
    if (Type == "number")
        return TypeBit(ValueType::Number);
    if (Type == "byte")
        return TypeBit(ValueType::Byte);
    if (Type == "bool")
        return TypeBit(ValueType::Bool);
    if (Type == "string")
        return TypeBit(ValueType::String);
    if (Type == "null" || Type == "void")
        return TypeBit(ValueType::Null);
    return 0;
}

} // namespace Feather
