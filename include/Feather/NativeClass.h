#pragma once
// 定义 C++ 原生类、方法签名、调用帧及成员反射绑定模板，用于向 Feather VM 暴露宿主类型。

#include <Feather/Runtime.h>
#include <tuple>

namespace Feather
{

// 原生函数/属性的类型约束描述符，用于参数校验与类型声明生成。
struct NativeValueType
{
    enum Kind
    {
        Void,
        Bool,
        Number,
        Byte,
        String,
        Dynamic,
        Buffer,
        Instance,
        Array,
        Enumeration,
        Pointer,
        Expression
    } Tag;

    std::optional<NativeTypeId> Class;

    NativeValueType(Kind Tag) : Tag(Tag)
    {
        if (Tag == Instance || Tag == Enumeration || Tag == Expression)
            throw std::invalid_argument("native class ID required");
    }

    NativeValueType(NativeTypeId Id) : Tag(Instance), Class(std::move(Id))
    {
        if (Class->Name.empty())
            throw std::invalid_argument("empty native type name");
    }

    static NativeValueType Generic(NativeModuleGuid Module, std::string Spelling)
    {
        NativeValueType Type(NativeTypeId{Module, std::move(Spelling)});
        Type.Tag = Expression;
        return Type;
    }

    bool operator==(const NativeValueType&) const = default;
    FEATHER_API bool Accepts(const Value& Input) const;
    FEATHER_API bool Accepts(const Value& Input, const Vm& Machine) const;
    FEATHER_API std::string Name() const;
};

// 单个原生函数参数声明（名称、类型与可选默认值）。
struct NativeParameter
{
    std::string Name;
    NativeValueType Type;
    std::optional<Value> Default;

    bool operator==(const NativeParameter& Other) const
    {
        return Name == Other.Name && Type == Other.Type && Default.has_value() == Other.Default.has_value() &&
               (!Default || Default->Equals(*Other.Default));
    }
};

// 原生函数或方法的完整类型签名，支持必需参数、默认参数与可选可变参数（Rest）。
struct NativeSignature
{
    NativeValueType Result;
    std::vector<NativeParameter> Parameters;
    std::optional<NativeParameter> Rest;
    bool operator==(const NativeSignature&) const = default;
    FEATHER_API void Validate() const;
};

// 传递给原生回调的调用上下文，提供 VM 引用、接收者（Receiver）、泛型类型环境及实参访问。
class NativeCallFrame final
{
public:
    NativeCallFrame(const NativeCallFrame&) = delete;

    Vm& Machine() const
    {
        return Owner;
    }

    const Value& Receiver() const
    {
        return Self;
    }

    const TypeDescriptor* GetTypeEnvironment() const
    {
        return Self.GetType() == ValueType::Null ? Owner.GetNativeTypeEnvironment() : Owner.TypeOfInstance(Self);
    }

    ScriptObject* CreateArrayOfParameter(std::size_t Index) const
    {
        auto* Env = GetTypeEnvironment();
        return Owner.CreateArray(Env && Env->Kind == TypeKind::Apply ? Env->Children.at(Index + 1) : nullptr);
    }

    std::span<const Value> Arguments() const
    {
        return Args;
    }

    const Value& Argument(std::size_t Index) const
    {
        if (Index >= Args.size())
            throw std::out_of_range("missing native argument");
        return Args[Index];
    }

    const Value& ArgumentOrDefault(std::size_t Index) const
    {
        if (Index < Args.size())
            return Args[Index];
        return Declaration.Parameters.at(Index).Default.value();
    }

private:
    friend class NativeBinding;

    NativeCallFrame(Vm& Owner, const Value& Self, std::span<const Value> Args, const NativeSignature& Declaration)
        : Owner(Owner), Self(Self), Args(Args), Declaration(Declaration)
    {
    }

    Vm& Owner;
    const Value& Self;
    std::span<const Value> Args;
    const NativeSignature& Declaration;
};

// 封装原生可调用体的签名、执行回调及可选的无帧标量快速调用入口。
class FEATHER_API NativeBinding final
{
public:
    using Callback = std::function<Value(NativeCallFrame&)>;
    NativeBinding(NativeSignature Signature, Callback Body, NativeCallMode Mode = NativeCallMode::Framed,
                  RawNativeEntry Raw = nullptr);
    // 构造免帧标量快速绑定；仅可注册不会重入 Feather 脚本、不触发 GC 且不抛异常的纯叶函数。
    template <class R, class... A>
    static NativeBinding Scalar(R (*Entry)(A...) noexcept, std::vector<std::string> Names);

    const FastNativeTarget* FastTarget() const
    {
        return Fast.Entry ? &Fast : nullptr;
    }

    RawNativeEntry RawEntry() const noexcept
    {
        return Raw;
    }

    NativeCallMode CallMode() const
    {
        return Mode;
    }

    const NativeSignature& GetSignature() const
    {
        return Declaration;
    }

    Value Call(Vm& Machine, const Value& Self, std::span<const Value> Args) const;
    Value CallMember(Vm& Machine, const Value& Self, std::span<const Value> Args, std::string_view Name) const;

private:
    NativeSignature Declaration;
    FastNativeTarget Fast;
    RawNativeEntry Raw = nullptr;
    Callback Body;
    NativeCallMode Mode;
};

// 原生类的非模板基类，管理继承链、实例方法、静态方法与字段元数据。
class FEATHER_API NativeClassBase : public NativeObjectType
{
public:
    NativeClassBase(Vm& Machine, NativeModuleGuid Module, std::string Name);

    NativeClassBase* GetParent() const
    {
        return Parent.get();
    }

    void Method(std::string Name, NativeSignature Signature, NativeBinding::Callback Body,
                NativeCallMode Mode = NativeCallMode::Framed, RawNativeEntry Raw = nullptr);

    const std::map<std::string, NativeBinding>& GetMethods() const
    {
        return Methods;
    }

protected:
    void Field(std::string Name, NativeValueType Type);

public:
    const auto& GetFields() const
    {
        return Fields;
    }

    void StaticMethod(std::string Name, NativeSignature Signature, NativeBinding::Callback Body);
    void StaticMethod(std::string Name, NativeBinding Binding);
    template <class R, class... A>
    void FastStaticMethod(std::string Name, R (*Entry)(A...) noexcept, std::vector<std::string> Parameters = {});

    const auto& GetStaticMethods() const
    {
        return StaticMethods;
    }

    const NativeBinding* FindStaticMethod(const std::string& Name) const
    {
        auto It = StaticMethods.find(Name);
        if (It != StaticMethods.end())
            return &It->second;
        return Parent ? Parent->FindStaticMethod(Name) : nullptr;
    }

    bool IsA(const NativeTypeId& Id) const
    {
        for (auto* Type = this; Type; Type = Type->Parent.get())
            if (Type->GetId() == Id)
                return true;
        return false;
    }

    bool HasMethod(const std::string& Name) const
    {
        return Methods.contains(Name) || (Parent && Parent->HasMethod(Name));
    }

    Value ClassValue();
    Value FindMethod(std::string_view Name);

private:
protected:
    std::shared_ptr<NativeClassBase> Parent;

private:
    std::map<std::string, NativeBinding> Methods, StaticMethods;
    std::map<std::string, NativeValueType> Fields;
};

namespace NativeDetail
{
template <class T> NativeValueType Type()
{
    using U = std::remove_cvref_t<T>;
    if constexpr (std::is_same_v<U, void>)
        return NativeValueType::Void;
    else if constexpr (std::is_same_v<U, double>)
        return NativeValueType::Number;
    else if constexpr (std::is_same_v<U, bool>)
        return NativeValueType::Bool;
    else if constexpr (std::is_same_v<U, std::string>)
        return NativeValueType::String;
    else if constexpr (std::is_same_v<U, std::uint8_t>)
        return NativeValueType::Byte;
    else if constexpr (std::is_same_v<U, Value>)
        return NativeValueType::Dynamic;
    else
        static_assert(!sizeof(U), "register a NativeCallFrame callback for this C++ type");
}

template <class T> decltype(auto) Read(const Value& V)
{
    using U = std::remove_cvref_t<T>;
    if constexpr (std::is_same_v<U, double>)
        return V.AsNumber();
    else if constexpr (std::is_same_v<U, bool>)
        return V.AsBool();
    else if constexpr (std::is_same_v<U, std::string>)
        return V.AsString();
    else if constexpr (std::is_same_v<U, std::uint8_t>)
        return V.AsByte();
    else if constexpr (std::is_same_v<U, Value>)
        return (V);
}

inline Value Write(double V)
{
    return Value::Number(V);
}

inline Value Write(bool V)
{
    return Value::Bool(V);
}

inline Value Write(std::uint8_t V)
{
    return Value::Byte(V);
}

inline Value Write(std::string V)
{
    return Value::String(std::move(V));
}

inline Value Write(Value V)
{
    return V;
}
template <class F> struct Member;

template <class C, class R, class... A> struct Member<R (C::*)(A...)>
{
    using Result = R;
    using Args = std::tuple<A...>;
};

template <class C, class R, class... A> struct Member<R (C::*)(A...) const> : Member<R (C::*)(A...)>
{
};

template <auto F> void ValidateMember(const NativeSignature& Sig)
{
    using Traits = Member<decltype(F)>;
    using A = typename Traits::Args;
    using R = typename Traits::Result;
    if (Sig.Rest || Sig.Parameters.size() != std::tuple_size_v<A>)
        throw std::invalid_argument("C++ member parameter count mismatch");
    [&]<std::size_t... I>(std::index_sequence<I...>)
    {
        auto Matches = [](NativeValueType Reflected, const NativeValueType& Declared)
        {
            return Reflected.Tag == NativeValueType::Dynamic || Reflected == Declared;
        };
        if (!(Matches(NativeDetail::Type<std::tuple_element_t<I, A>>(), Sig.Parameters[I].Type) && ...) ||
            !Matches(NativeDetail::Type<R>(), Sig.Result))
            throw std::invalid_argument("C++ member signature mismatch");
    }(std::make_index_sequence<std::tuple_size_v<A>>{});
}
} // namespace NativeDetail

template <class R, class... A>
NativeBinding NativeBinding::Scalar(R (*Entry)(A...) noexcept, std::vector<std::string> Names)
{
    constexpr auto IsScalar = []<class T>()
    {
        return std::is_same_v<T, double> || std::is_same_v<T, bool>;
    };
    static_assert(IsScalar.template operator()<R>() && (IsScalar.template operator()<A>() && ...));
    static_assert(sizeof...(A) <= NativeScalarAbi::MaxArguments);
    if (!Entry || Names.size() != sizeof...(A))
        throw std::invalid_argument("invalid native scalar binding");
    return [&]<size_t... I>(std::index_sequence<I...>)
    {
        NativeSignature Sig{NativeDetail::Type<R>(), {{std::move(Names[I]), NativeDetail::Type<A>()}...}};
        NativeBinding Binding(std::move(Sig), [Entry](NativeCallFrame& F)
                              { return NativeDetail::Write(Entry(NativeDetail::Read<A>(F.Argument(I))...)); });
        constexpr unsigned Mask =
            unsigned(std::is_same_v<R, bool>) | (0u | ... | (unsigned(std::is_same_v<A, bool>) << (I + 1)));
        Binding.Fast = {reinterpret_cast<FastNativeTarget::Pointer>(Entry), NativeScalarAbi::Encode(sizeof...(A), Mask),
                        [](FastNativeTarget::Pointer Ptr, const VmValue* Args, size_t Count, VmValue& Result) noexcept
                        {
                            if (Count != sizeof...(A) ||
                                !(... && (std::is_same_v<A, bool> ? Args[I].IsBool() : Args[I].IsNumeric())))
                                return false;
                            auto Read = []<class T>(VmValue V) -> T
                            {
                                if constexpr (std::is_same_v<T, bool>)
                                    return V.AsBool();
                                else
                                    return V.NumericValue();
                            };
                            auto Value =
                                reinterpret_cast<R (*)(A...) noexcept>(Ptr)(Read.template operator()<A>(Args[I])...);
                            if constexpr (std::is_same_v<R, bool>)
                                Result = VmValue::FromBool(Value);
                            else
                                Result = VmValue::FromNumber(Value);
                            return true;
                        }};
        return Binding;
    }(std::index_sequence_for<A...>{});
}

template <class R, class... A>
void NativeClassBase::FastStaticMethod(std::string Name, R (*Entry)(A...) noexcept, std::vector<std::string> Parameters)
{
    StaticMethod(std::move(Name), NativeBinding::Scalar(Entry, std::move(Parameters)));
}

// 原生类实例的公共基类标记。
class FEATHER_API NativeClassInstance : public NativeObject
{
public:
    const void* RawTypeTag() const noexcept
    {
        return TypeTag;
    }

    void* RawData() noexcept
    {
        return DataPtr;
    }

    const void* RawData() const noexcept
    {
        return DataPtr;
    }

protected:
    explicit NativeClassInstance(NativeClassBase& Type, const void* Tag = nullptr, void* Data = nullptr) noexcept
        : NativeObject(Type), TypeTag(Tag), DataPtr(Data)
    {
        SetFlag(Flag::NativeInstance);
    }

private:
    const void* TypeTag = nullptr;
    void* DataPtr = nullptr;
};

// 面向具体 C++ 类型 T 的原生类绑定器，支持属性读写、成员函数自动反射与索引元方法（meta:index）。
template <class T> class NativeClass final : public NativeClassBase
{
    static const void* ClassTag() noexcept
    {
        static const char Tag = 0;
        return &Tag;
    }

    class Instance : public NativeClassInstance
    {
    public:
        template <class... Args>
        Instance(NativeObjectType& Type, Args&&... A)
            : NativeClassInstance(static_cast<NativeClassBase&>(Type), ClassTag(), &Data),
              Data(std::forward<Args>(A)...)
        {
        }

        ObjectType GetObjectType() const override
        {
            return ObjectType::Host;
        }

        Value GetMember(const Value& Key) override
        {
            auto& Class = static_cast<NativeClass&>(*GetNativeObjectType());
            if (Key.GetType() != ValueType::String)
                return Value::Error("expected property name");
            auto* Property = Class.FindProperty(Key.AsString());
            if (!Property)
                return Value::Error("unknown native property");
            auto V = Property->Read(Data);
            if (!V.IsError() && !Property->Type.Accepts(V, Class.GetVm()))
                return Value::Error("invalid native property value");
            return V;
        }

        Value SetMember(const Value& Key, const Value& V) override
        {
            auto& Class = static_cast<NativeClass&>(*GetNativeObjectType());
            if (Key.GetType() != ValueType::String)
                return Value::Error("expected property name");
            auto* Property = Class.FindProperty(Key.AsString());
            if (!Property || !Property->Write)
                return Value::Error("property is not writable");
            auto& Machine = Class.GetVm();
            if (!Property->Type.Accepts(V, Machine))
                return Value::Error("invalid native property type");
            if (auto* Env = Machine.NativeInstanceEnvironment(*this))
            {
                auto* Contract = Machine.NativeMemberType(*Env, Key.AsString());
                if (Contract && !Machine.Accepts(*Contract, V))
                    return Value::Error("expected " + Contract->Text());
            }
            return Property->Write(Data, V);
        }

        T Data;
    };

    class IndexedInstance final : public Instance, public std::enable_shared_from_this<IndexedInstance>
    {
    public:
        using Instance::Instance;

        Value GetMember(const Value& Key) override
        {
            auto& Type = static_cast<NativeClass&>(*this->GetNativeObjectType());
            if (!Type.HasMethod("meta:index") ||
                (Key.GetType() == ValueType::String && Type.FindProperty(Key.AsString())))
                return Instance::GetMember(Key);
            Value Args[] = {Value::FromObject(this->shared_from_this()), Key};
            return Type.FindMethod("meta:index").AsNativeObject()->Call(Args);
        }

        Value SetMember(const Value& Key, const Value& Input) override
        {
            auto& Type = static_cast<NativeClass&>(*this->GetNativeObjectType());
            if (!Type.HasMethod("meta:index_set") ||
                (Key.GetType() == ValueType::String && Type.FindProperty(Key.AsString())))
                return Instance::SetMember(Key, Input);
            Value Args[] = {Value::FromObject(this->shared_from_this()), Key, Input};
            auto Result = Type.FindMethod("meta:index_set").AsNativeObject()->Call(Args);
            return Result.IsError() ? Result : Input;
        }
    };

public:
    using Getter = std::function<Value(T&)>;
    using Setter = std::function<Value(T&, const Value&)>;

    void Property(std::string Name, NativeValueType Type, Getter Read, Setter Write = {})
    {
        if (!Read)
            throw std::invalid_argument("missing property getter");
        Field(Name, Type);
        Properties.emplace(std::move(Name), PropertyBinding{Type, std::move(Read), std::move(Write)});
    }

    using NativeClassBase::NativeClassBase;

    NativeClass(Vm& Machine, NativeModuleGuid Id, std::string Name, NativeClass<T>& Base)
        : NativeClassBase(Machine, Id, std::move(Name))
    {
        Parent = std::static_pointer_cast<NativeClassBase>(Base.shared_from_this());
    }

    using NativeClassBase::Method;

    // 在所属 VM 中构造一个包装了 T 实例的原生对象；若注册了索引元方法则自动启用 IndexedInstance。
    template <class... Args> Value New(Args&&... A)
    {
        if (HasMethod("meta:index") || HasMethod("meta:index_set"))
            return Value::FromObject(CreateObject<IndexedInstance>(std::forward<Args>(A)...));
        return Value::FromObject(CreateObject<Instance>(std::forward<Args>(A)...));
    }

    // 零 dynamic_cast 快速解包当前原生类实例数据（不包含子类，未命中时返回 nullptr 供慢路径兜底）。
    static T* FastGet(VmValue Value) noexcept
    {
        if (!Value.IsNativeObject() || Value.IsRaised())
            return nullptr;
        auto* Obj = Value.AsNativeObject();
        if (!Obj->HasFlag(Object::Flag::NativeInstance))
            return nullptr;
        auto* Inst = static_cast<NativeClassInstance*>(Obj);
        return Inst->RawTypeTag() == ClassTag() ? static_cast<T*>(Inst->RawData()) : nullptr;
    }

    // 校验对象类型（含继承关系）并提取底层 C++ 对象引用；类型不匹配时抛出 std::invalid_argument。
    T& Get(const Value& V) const
    {
        if (V.GetType() != ValueType::Object || V.IsScriptObject() || !V.AsNativeObject()->GetInstanceClass() ||
            !V.AsNativeObject()->GetInstanceClass()->IsA(GetId()))
            throw std::invalid_argument("expected " + GetId().Name);
        return dynamic_cast<Instance&>(*V.AsNativeObject()).Data;
    }

    template <auto F>
    void Method(std::string Name, std::vector<std::string> Names = {}, NativeCallMode Mode = NativeCallMode::Framed)
    {
        using Traits = NativeDetail::Member<decltype(F)>;
        using A = typename Traits::Args;
        using R = typename Traits::Result;
        if (Names.size() != std::tuple_size_v<A>)
            throw std::invalid_argument("native parameter name count mismatch");
        [&]<std::size_t... I>(std::index_sequence<I...>)
        {
            NativeSignature Sig{NativeDetail::Type<R>(),
                                {{Names[I], NativeDetail::Type<std::tuple_element_t<I, A>>()}...}};
            Method<F>(std::move(Name), std::move(Sig), Mode);
        }(std::make_index_sequence<std::tuple_size_v<A>>{});
    }

    template <auto F>
    void Method(std::string Name, NativeSignature Sig, NativeCallMode Mode = NativeCallMode::Framed)
    {
        using Traits = NativeDetail::Member<decltype(F)>;
        using A = typename Traits::Args;
        using R = typename Traits::Result;
        NativeDetail::ValidateMember<F>(Sig);
        [&]<std::size_t... I>(std::index_sequence<I...>)
        {
            Method(
                std::move(Name), std::move(Sig),
                [this](NativeCallFrame& Frame)
                {
                    auto& Self = Get(Frame.Receiver());
                    if constexpr (std::is_void_v<R>)
                    {
                        (Self.*F)(NativeDetail::Read<std::tuple_element_t<I, A>>(Frame.ArgumentOrDefault(I))...);
                        return Value{};
                    }
                    else
                        return NativeDetail::Write((Self.*F)(
                            NativeDetail::Read<std::tuple_element_t<I, A>>(Frame.ArgumentOrDefault(I))...));
                },
                Mode);
        }(std::make_index_sequence<std::tuple_size_v<A>>{});
    }

private:
    struct PropertyBinding
    {
        NativeValueType Type;
        Getter Read;
        Setter Write;
    };

    const PropertyBinding* FindProperty(const std::string& Name) const
    {
        auto It = Properties.find(Name);
        if (It != Properties.end())
            return &It->second;
        return Parent ? static_cast<const NativeClass<T>*>(Parent.get())->FindProperty(Name) : nullptr;
    }

    std::map<std::string, PropertyBinding> Properties;
};

} // namespace Feather
