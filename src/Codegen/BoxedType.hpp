// 定义 NaN-boxing 值的位段区间与静态类型契约辅助判断，
// 供 Codegen 阶段生成内联类型检查（如 IsType / TypeGuard）与数组元素契约掩码。
#pragma once
#include "../Vm/VmValue.hpp"
#include <algorithm>

namespace Feather::Codegen
{
// NaN-boxing 原始类型占据连续的位区间，通过无符号减法可将上下界检查合并为一次比较。
// Limit 为 0 表示该类型需要依赖模块上下文进行解析。
struct BoxedTypeRange
{
    uint64_t First, Limit;

    bool Contains(VmValue Value) const
    {
        return Value.Bits - First < Limit - First;
    }
};

// 判断名称是否为未被模块内 class/enum 遮蔽的开放 object 契约。
inline bool IsOpenObjectContract(const Module& Owner, std::string_view Name)
{
    return Name == "object" && std::ranges::find(Owner.Classes, Name, &ClassLayout::Name) == Owner.Classes.end() &&
           std::ranges::find(Owner.Enums, Name, &EnumLayout::Name) == Owner.Enums.end();
}

// 返回 Array 类型契约的元素掩码：0 表示未特化的 Array，
// 非零值表示由四种原始类型（number/byte/bool/string）构成的精确不可变元素描述符。
inline std::optional<uint8_t> ArrayContractMask(const Module& Owner, const TypeExpression& Type)
{
    const auto Applied = Type.Kind == TypeKind::Apply;
    if (Applied && Type.Children.size() != 2)
        return {};
    const auto& Base = Applied ? Owner.Types[Type.Children[0]] : Type;
    if ((Base.Kind != TypeKind::DeclRef && Base.Kind != TypeKind::Primitive) || Base.Name != "Array" ||
        std::ranges::find(Owner.Classes, Base.Name, &ClassLayout::Name) != Owner.Classes.end() ||
        std::ranges::find(Owner.Enums, Base.Name, &EnumLayout::Name) != Owner.Enums.end())
        return {};
    if (!Applied)
        return 0;
    const auto& Element = Owner.Types[Type.Children[1]];
    if (Element.Kind != TypeKind::Primitive ||
        (Element.Name != "number" && Element.Name != "byte" && Element.Name != "bool" && Element.Name != "string"))
        return {};
    return PrimitiveTypeMask(Element.Name);
}

// 返回原始类型名称对应的 NaN-boxing 连续位区间。
inline BoxedTypeRange PrimitiveRange(std::string_view Name)
{
    switch (PrimitiveTypeMask(Name))
    {
    case UINT8_MAX:
        return {0, VmValue::RaisedTag};
    case TypeBit(ValueType::Number):
        return {0, VmValue::NullTag};
    case TypeBit(ValueType::Null):
        return {VmValue::NullTag, VmValue::NullTag + 1};
    case TypeBit(ValueType::Bool):
        return {VmValue::BoolTag, VmValue::BoolTag + 2};
    case TypeBit(ValueType::Byte):
        return {VmValue::ByteTag, VmValue::ByteTag + 256};
    case TypeBit(ValueType::String):
        return {VmValue::StringTag, VmValue::StringTag + VmValue::Payload + 1};
    default:
        return {};
    }
}
} // namespace Feather::Codegen
