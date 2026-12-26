// 实现宿主原生类（NativeClassBase）的类型校验、签名验证、成员绑定调用，
// 以及暴露给脚本层的类对象、静态方法与实例方法代理包装。
#include <Feather/NativeClass.h>
#include "NativeEnum.hpp"
#include <cmath>
#include <Feather/Config.h>
#ifdef FEATHER_ENABLE_FFI
#include <Feather/Ffi.h>
#endif
#include <Feather/ByteBuffer.h>

namespace Feather
{
NativeClassBase* NativeObject::GetInstanceClass() const noexcept
{
    if (!HasFlag(Flag::NativeInstance))
        return nullptr;
    return static_cast<NativeClassBase*>(GetNativeObjectType());
}

// 检查运行时 Value 是否满足原生类型契约（涵盖基础类型、枚举、数组、指针、ByteBuffer 及原生类继承链）。
bool NativeValueType::Accepts(const Value& V) const
{
    switch (Tag)
    {
    case Dynamic:
        return true;
    case Expression:
    {
        auto Open = Class->Name.find('<');
        if (Open == std::string::npos)
            return true;
        auto Base = Class->Name.substr(0, Open);
        static const Module Builtins;
        if (Builtins.Accepts(Base, V))
            return true;
        auto* Actual =
            V.GetType() == ValueType::Object && !V.IsScriptObject() ? V.AsNativeObject()->GetInstanceClass() : nullptr;
        return Actual && Actual->IsA({Class->Module, Base});
    }
    case Void:
        return V.GetType() == ValueType::Null;
    case Number:
        return V.GetType() == ValueType::Number;
    case Enumeration:
        return V.GetType() == ValueType::Number && V.AsNumber() >= INT32_MIN && V.AsNumber() <= INT32_MAX &&
               V.AsNumber() == std::trunc(V.AsNumber());
    case Byte:
        return V.GetType() == ValueType::Byte;
    case Bool:
        return V.GetType() == ValueType::Bool;
    case String:
        return V.GetType() == ValueType::String;
    case Array:
        return V.IsScriptObject() && V.AsScriptObject()->IsArray();
    case Pointer:
#ifdef FEATHER_ENABLE_FFI
        return Foreign::IsPointer(V);
#else
        return V.GetType() == ValueType::Null;
#endif
    case Buffer:
        return V.GetType() == ValueType::Null || ByteBufferData(V);
    case Instance:
        if (V.GetType() == ValueType::Null)
            return true;
        if (V.GetType() != ValueType::Object || V.IsScriptObject())
            return false;
        if (auto* Type = V.AsNativeObject()->GetInstanceClass())
        {
            auto Open = Class->Name.find('<');
            return Open == std::string::npos ? Type->IsA(*Class)
                                             : Type->IsA({Class->Module, Class->Name.substr(0, Open)});
        }
    }
    return false;
}

bool NativeValueType::Accepts(const Value& V, const Vm& Machine) const
{
    if (Tag != Enumeration)
        return Accepts(V);
    auto* Type = dynamic_cast<NativeEnumType*>(Machine.FindNativeObjectType(*Class));
    return Type && Type->Owner->Accepts(Class->Name, V);
}

std::string NativeValueType::Name() const
{
    if (Class)
        return Class->Name;
    if (Tag == Pointer)
        return "pointer";
    if (Tag == Array)
        return "Array";
    constexpr const char* Names[] = {"void", "bool", "number", "byte", "string", "dynamic", "ByteBuffer"};
    return Names[Tag];
}

// 校验原生函数签名的合法性：禁止重名或 void 参数，默认参数后不得出现必填参数，可变参数不可有默认值。
void NativeSignature::Validate() const
{
    std::unordered_set<std::string> Names;
    bool Optional = false;
    auto Check = [&](const NativeParameter& P)
    {
        if (P.Name.empty() || !Names.emplace(P.Name).second || P.Type.Tag == NativeValueType::Void)
            throw std::invalid_argument("invalid native parameter: " + P.Name);
    };
    for (const auto& P : Parameters)
    {
        Check(P);
        if (P.Default)
        {
            bool OptionalValue = P.Default->GetType() == ValueType::Null &&
                                 (P.Type.Tag == NativeValueType::Array || P.Type.Tag == NativeValueType::Expression ||
                                  P.Type.Tag == NativeValueType::Number);
            if (P.Default->GetType() == ValueType::Object || (!OptionalValue && !P.Type.Accepts(*P.Default)))
                throw std::invalid_argument("invalid native parameter default: " + P.Name);
            Optional = true;
        }
        else if (Optional)
            throw std::invalid_argument("required parameter follows a default");
    }
    if (Rest)
    {
        Check(*Rest);
        if (Rest->Default)
            throw std::invalid_argument("rest parameter cannot have a default");
    }
}

NativeBinding::NativeBinding(NativeSignature Signature, Callback Action, NativeCallMode Mode, RawNativeEntry Raw)
    : Declaration(std::move(Signature)), Raw(Raw), Body(std::move(Action)), Mode(Mode)
{
    Declaration.Validate();
    if (!Body)
        throw std::invalid_argument("missing native implementation");
}

Value NativeBinding::Call(Vm& Machine, const Value& Self, std::span<const Value> Args) const
{
    return CallMember(Machine, Self, Args, {});
}

// 执行原生函数或成员方法调用：校验参数个数、泛型契约与类型匹配，捕获 C++ 异常并转为脚本 Error（放行
// IdleCallbackFault）。
Value NativeBinding::CallMember(Vm& Machine, const Value& Self, std::span<const Value> Args,
                                std::string_view Name) const
{
    auto* Env = Self.GetType() == ValueType::Null ? Machine.GetNativeTypeEnvironment() : Machine.TypeOfInstance(Self);
    auto* Contract = Env && !Name.empty() ? Machine.NativeMemberType(*Env, Name) : nullptr;
    const auto& Params = Declaration.Parameters;
    if ((Args.size() < Params.size() && !Params[Args.size()].Default) ||
        (Args.size() > Params.size() && !Declaration.Rest))
        return Value::Error("wrong native argument count");
    for (std::size_t I = 0; I < Args.size(); ++I)
    {
        const auto& P = I < Params.size() ? Params[I] : *Declaration.Rest;
        bool Numeric = P.Type.Tag == NativeValueType::Number && Args[I].IsNumeric();
        bool NullDefault = Args[I].GetType() == ValueType::Null && P.Default && P.Default->GetType() == ValueType::Null;
        if (!NullDefault && Contract && I < Params.size() && P.Type.Tag == NativeValueType::Expression &&
            !Machine.Accepts(*Contract->Children.at(I), Args[I]))
            return Value::Error(P.Name + " expects " + Contract->Children.at(I)->Text());
        if (!NullDefault && !Numeric && !P.Type.Accepts(Args[I], Machine))
            return Value::Error(P.Name + " expects " + P.Type.Name());
    }
    NativeCallFrame Frame(Machine, Self, Args, Declaration);
    try
    {
        auto Result = Body(Frame);
        if (!Result.IsError() && Contract && Declaration.Result.Tag == NativeValueType::Expression &&
            !Machine.Accepts(*Contract->Children.back(), Result))
            return Value::Error("invalid generic native result");
        if (!Result.IsError() && !Declaration.Result.Accepts(Result, Machine))
            return Value::Error("native return value expects " + Declaration.Result.Name());
        return Result;
    }
    catch (const IdleCallbackFault&)
    {
        throw;
    }
    catch (const std::exception& E)
    {
        return Value::Error(E.what());
    }
}

namespace
{
// 实例方法的未绑定可调用目标：要求首个参数为匹配类继承链的 receiver 实例。
class MethodTarget final : public NativeObject
{
public:
    MethodTarget(std::shared_ptr<NativeClassBase> Owner, const NativeBinding& Binding, std::string Name)
        : NativeObject(*Owner, Binding.CallMode()), Owner(std::move(Owner)), Binding(Binding), Name(std::move(Name))
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    RawNativeEntry GetRawNativeEntry() const noexcept override
    {
        return Binding.RawEntry();
    }

    bool IsCallable() const override
    {
        return true;
    }

    Value Call(std::span<const Value> Args) override
    {
        if (Args.empty() || Args[0].GetType() != ValueType::Object || Args[0].IsScriptObject() ||
            !Args[0].AsNativeObject()->GetInstanceClass() ||
            !Args[0].AsNativeObject()->GetInstanceClass()->IsA(Owner->GetId()))
            return Value::Error("expected receiver of type " + Owner->GetId().Name);
        return Binding.CallMember(Owner->GetVm(), Args.front(), Args.subspan(1), Name);
    }

private:
    std::shared_ptr<NativeClassBase> Owner;
    const NativeBinding& Binding;
    std::string Name;
};

// 类对象上访问实例方法时返回的中间引用，脚本需通过 `.Invoke(receiver, ...)` 显式调用。
class ClassMemberReference final : public NativeObject
{
public:
    explicit ClassMemberReference(Value Target) : Target(std::move(Target))
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    Value GetMember(const Value& Key) override
    {
        if (Key.GetType() == ValueType::String && Key.AsString() == "Invoke")
            return Target;
        return Value::Error("member method requires Invoke");
    }

private:
    Value Target;
};

// 暴露给脚本的原生类元对象：提供构造调用（转发至静态 New）、嵌套成员、静态方法与实例方法查找。
class ClassObject final : public NativeObject
{
public:
    bool IsCallable() const override
    {
        const auto& Id = Owner->GetId();
        auto* Factory = Owner->FindStaticMethod("New");
        if (Id.Name.find('.') == Id.Name.npos || !Factory)
            return false;
        const auto& Result = Factory->GetSignature().Result;
        return Result.Tag == NativeValueType::Instance && Result.Class->Module == Id.Module &&
               Result.Class->Name.substr(0, Result.Class->Name.find('<')) == Id.Name;
    }

    Value Call(std::span<const Value> Args) override
    {
        if (!IsCallable())
            return Value::Error("native class has no constructor");
        return Owner->FindStaticMethod("New")->CallMember(Owner->GetVm(), {}, Args, "New");
    }

    NativeClassBase* GetRepresentedClass() const override
    {
        return Owner.get();
    }

    explicit ClassObject(std::shared_ptr<NativeClassBase> Owner) : NativeObject(*Owner), Owner(std::move(Owner))
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    Value GetMember(const Value& Key) override
    {
        if (Key.GetType() != ValueType::String)
            return Value::Error("expected method name");
        if (const auto* Nested = FindGcVisibleMember(Key.AsString()))
            return *Nested;
        if (auto* Static = Owner->FindStaticMethod(Key.AsString()))
        {
            class Function final : public NativeObject
            {
            public:
                Function(std::shared_ptr<NativeClassBase> Type, const NativeBinding& Binding, std::string Name)
                    : NativeObject(*Type), Type(std::move(Type)), Binding(Binding), Name(std::move(Name))
                {
                }

                ObjectType GetObjectType() const override
                {
                    return ObjectType::Host;
                }

                const FastNativeTarget* GetFastNativeTarget() const noexcept override
                {
                    return Binding.FastTarget();
                }

                RawNativeEntry GetRawNativeEntry() const noexcept override
                {
                    return Binding.RawEntry();
                }

                bool IsCallable() const override
                {
                    return true;
                }

                Value Call(std::span<const Value> Args) override
                {
                    return Binding.CallMember(Type->GetVm(), {}, Args, Name);
                }

            private:
                std::shared_ptr<NativeClassBase> Type;
                const NativeBinding& Binding;
                std::string Name;
            };

            return Value::FromObject(std::make_shared<Function>(Owner, *Static, Key.AsString()));
        }
        auto Target = Owner->FindMethod(Key.AsString());
        if (Target.IsError())
            return Target;
        return Value::FromObject(std::make_shared<ClassMemberReference>(std::move(Target)));
    }

private:
    std::shared_ptr<NativeClassBase> Owner;
};
} // namespace

NativeClassBase::NativeClassBase(Vm& Machine, NativeModuleGuid Module, std::string Name)
    : NativeObjectType(Machine, Module, std::move(Name))
{
}

void NativeClassBase::Method(std::string Name, NativeSignature Signature, NativeBinding::Callback Body,
                             NativeCallMode Mode, RawNativeEntry Raw)
{
    if (Name.empty() || Fields.contains(Name) || StaticMethods.contains(Name) ||
        !Methods.try_emplace(Name, std::move(Signature), std::move(Body), Mode, Raw).second)
        throw std::invalid_argument("invalid or duplicate native method: " + Name);
}

void NativeClassBase::Field(std::string Name, NativeValueType Type)
{
    if (Name.empty() || Methods.contains(Name) || StaticMethods.contains(Name) || Type.Tag == NativeValueType::Void ||
        !Fields.emplace(Name, std::move(Type)).second)
        throw std::invalid_argument("invalid or duplicate native field: " + Name);
}

void NativeClassBase::StaticMethod(std::string Name, NativeSignature Sig, NativeBinding::Callback Body)
{
    if (Name.empty() || Methods.contains(Name) || Fields.contains(Name) ||
        !StaticMethods.try_emplace(Name, std::move(Sig), std::move(Body)).second)
        throw std::invalid_argument("duplicate static method: " + Name);
}

void NativeClassBase::StaticMethod(std::string Name, NativeBinding Binding)
{
    if (Name.empty() || Methods.contains(Name) || Fields.contains(Name) ||
        !StaticMethods.try_emplace(Name, std::move(Binding)).second)
        throw std::invalid_argument("duplicate static method: " + Name);
}

Value NativeClassBase::ClassValue()
{
    return Value::FromObject(
        std::make_shared<ClassObject>(std::static_pointer_cast<NativeClassBase>(shared_from_this())));
}

Value NativeClassBase::FindMethod(std::string_view Name)
{
    auto It = Methods.find(std::string(Name));
    if (It == Methods.end() && Parent)
        return Parent->FindMethod(Name);
    if (It == Methods.end())
        return Value::Error("unknown method " + std::string(Name));
    return Value::FromObject(std::make_shared<MethodTarget>(
        std::static_pointer_cast<NativeClassBase>(shared_from_this()), It->second, std::string(Name)));
}
} // namespace Feather
