// 实现对外暴露的公共值类型 Feather::Value 的构造、拷贝/移动语义、类型转换、真值判定与相等比较。
#include <Feather/Runtime.h>
#include <Feather/Utf8.hpp>

#include <memory>
#include <cmath>
#include <type_traits>
#include <utility>

namespace Feather
{

Value Value::Error(std::string Message)
{
    auto Result = FromObject(std::make_shared<ErrorObject>(std::move(Message)));
    Result.Raised = true;
    return Result;
}

Value::Value() = default;

Value::Value(ValueType NewType) : Type(NewType)
{
}

Value::Value(const Value& Other)
{
    InitFrom(Other);
}

Value::Value(Value&& Other) noexcept
{
    InitFrom(std::move(Other));
}

Value& Value::operator=(const Value& Other)
{
    if (this != &Other)
    {
        Value Copy(Other);
        *this = std::move(Copy);
    }
    return *this;
}

Value& Value::operator=(Value&& Other) noexcept
{
    if (this != &Other)
    {
        Destroy();
        InitFrom(std::move(Other));
    }
    return *this;
}

Value::~Value()
{
    Destroy();
}

// 按当前活跃联合体成员显式析构托管引用（std::shared_ptr），并将 Value 重置为 Null。
void Value::Destroy() noexcept
{
    if (Type == ValueType::String)
        std::destroy_at(&Data.Text);
    if (Type == ValueType::Object && !ScriptReference)
        std::destroy_at(&Data.Reference);
    Type = ValueType::Null;
    ScriptReference = false;
    Raised = false;
}

// 统一的拷贝/移动构造内核：按 ValueType 构造联合体成员，移动源会在转移后立即重置。
template <class T> void Value::InitFrom(T&& Other) noexcept
{
    Type = Other.Type;
    ScriptReference = Other.ScriptReference;
    Raised = Other.Raised;
    switch (Type)
    {
    case ValueType::Null:
        break;
    case ValueType::Bool:
        Data.Boolean = Other.Data.Boolean;
        break;
    case ValueType::Number:
        Data.Numeric = Other.Data.Numeric;
        break;
    case ValueType::Byte:
        Data.ByteValue = Other.Data.ByteValue;
        break;
    case ValueType::String:
        std::construct_at(&Data.Text, std::forward<T>(Other).Data.Text);
        break;
    case ValueType::Object:
        if (ScriptReference)
            Data.Script = Other.Data.Script;
        else
            std::construct_at(&Data.Reference, std::forward<T>(Other).Data.Reference);
        break;
    }
    if constexpr (std::is_rvalue_reference_v<T&&>)
        Other.Destroy();
}

Value Value::Bool(bool Input)
{
    Value Result(ValueType::Bool);
    Result.Data.Boolean = Input;
    return Result;
}

Value Value::Number(double Input)
{
    Value Result(ValueType::Number);
    Result.Data.Numeric = Input;
    return Result;
}

Value Value::Byte(double Input)
{
    if (!std::isfinite(Input) || Input < 0 || Input > 255 || std::trunc(Input) != Input)
        throw std::invalid_argument("byte requires an integer in [0, 255]");
    Value Result(ValueType::Byte);
    Result.Data.ByteValue = static_cast<std::uint8_t>(Input);
    return Result;
}

std::uint8_t Value::AsByte() const
{
    if (Type != ValueType::Byte)
        throw std::logic_error("value is not byte");
    return Data.ByteValue;
}

// 构造字符串值前强制校验 UTF-8 合法性，并以不可变 shared_ptr 共享底层存储。
Value Value::String(std::string Input)
{
    ValidateUtf8(Input);
    auto Text = std::make_shared<const std::string>(std::move(Input));
    Value Result(ValueType::String);
    std::construct_at(&Result.Data.Text, std::move(Text));
    return Result;
}

Value Value::FromObject(std::shared_ptr<NativeObject> Input)
{
    if (!Input)
        throw std::invalid_argument("null object reference");
    if (Input->GetObjectType() == ObjectType::Script)
        throw std::invalid_argument("ScriptObject must come from a VM heap");
    Value Result(ValueType::Object);
    std::construct_at(&Result.Data.Reference, std::move(Input));
    return Result;
}

// 包装托管在 VM GC 堆上的脚本对象引用，同时记录 AllocationId 供悬垂引用校验。
Value Value::FromScript(ScriptObject* Input)
{
    if (!Input)
        throw std::invalid_argument("null ScriptObject reference");
    Value Result(ValueType::Object);
    Result.ScriptReference = true;
    Result.Data.Script = {Input, Input->AllocationId};
    return Result;
}

bool Value::AsBool() const
{
    if (Type != ValueType::Bool)
        throw std::logic_error("value is not bool");
    return Data.Boolean;
}

double Value::AsNumber() const
{
    if (Type == ValueType::Byte)
        return Data.ByteValue;
    if (Type != ValueType::Number)
        throw std::logic_error("value is not number");
    return Data.Numeric;
}

const std::string& Value::AsString() const
{
    if (Type != ValueType::String)
        throw std::logic_error("value is not string");
    return *Data.Text;
}

Object* Value::AsObject() const
{
    if (Type != ValueType::Object)
        throw std::logic_error("value is not object");
    return ScriptReference ? static_cast<Object*>(Data.Script.Pointer) : Data.Reference.get();
}

ObjectType Value::GetObjectType() const
{
    return AsObject()->GetObjectType();
}

bool Value::IsError() const
{
    return Raised;
}

ScriptObject* Value::AsScriptObject() const
{
    if (Type != ValueType::Object || !ScriptReference)
        throw std::logic_error("value is not ScriptObject");
    return Data.Script.Pointer;
}

const std::shared_ptr<NativeObject>& Value::AsNativeObject() const
{
    if (Type != ValueType::Object || ScriptReference)
        throw std::logic_error("value is not NativeObject");
    return Data.Reference;
}

bool Value::IsTruthy() const
{
    switch (Type)
    {
    case ValueType::Null:
        return false;
    case ValueType::Bool:
        return Data.Boolean;
    case ValueType::Number:
        return Data.Numeric != 0;
    case ValueType::Byte:
        return Data.ByteValue != 0;
    case ValueType::String:
        return !Data.Text->empty();
    case ValueType::Object:
        return true;
    }
    return false;
}

// 值相等比较：Number 与 Byte 按数值跨类型相等，其余类型严格要求类型一致，对象按指针身份比较。
bool Value::Equals(const Value& Right) const
{
    const auto& Left = *this;
    if (Left.IsNumeric() && Right.IsNumeric())
        return Left.AsNumber() == Right.AsNumber();
    if (Left.GetType() != Right.GetType())
        return false;
    switch (Left.GetType())
    {
    case ValueType::Null:
        return true;
    case ValueType::Bool:
        return Left.AsBool() == Right.AsBool();
    case ValueType::Number:
        return Left.AsNumber() == Right.AsNumber();
    case ValueType::Byte:
        return Left.AsByte() == Right.AsByte();
    case ValueType::String:
        return Left.AsString() == Right.AsString();
    case ValueType::Object:
        return Left.AsObject() == Right.AsObject();
    }
    return false;
}
} // namespace Feather
