#pragma once
// 定义原生扩展模块的声明结构、构建器、无 VM 注册表（NativeRegistry）、Worker 宿主接口及动态库导出 ABI 入口。

#include <Feather/NativeClass.h>

#include <iosfwd>

namespace Feather
{

// 单个原生类的声明元数据（父类名、方法、静态方法与字段）。
struct NativeClassDeclaration
{
    std::string Parent;
    std::map<std::string, NativeSignature> Methods, StaticMethods;
    std::map<std::string, NativeValueType> Fields;
};

using NativeEnumEntries = std::vector<std::pair<std::string, std::int32_t>>;
using NativeEnums = std::map<std::string, NativeEnumEntries>;

// 原生模块的完整静态声明元数据；Describe() 用于生成供编译器检查的 Feather 原生声明文本。
struct NativeModuleDeclaration
{
    NativeModuleGuid Id;
    std::string Name;
    std::map<std::string, NativeClassDeclaration> Classes;
    std::map<std::string, NativeSignature> Functions;
    std::map<std::string, NativeValueType> Values;
    FEATHER_API std::string Describe() const;
    FEATHER_API std::string Describe(const NativeEnums& Enums) const;
};

// 在具体 VM 实例中组装原生模块命名空间（函数、类、常量与枚举）的构建器。
class FEATHER_API NativeModuleBuilder final
{
public:
    NativeModuleBuilder(Vm& Machine, NativeModuleGuid Id, std::string Name);
    NativeModuleBuilder(Vm& Machine, const NativeModuleDeclaration& Declaration);
    NativeModuleBuilder(Vm&, NativeModuleDeclaration&&) = delete;
    void BindFunction(std::string Name, NativeBinding::Callback Body, NativeCallMode Mode = NativeCallMode::Framed);
    void AddFunction(std::string Name, NativeSignature Signature, NativeBinding::Callback Body,
                     NativeCallMode Mode = NativeCallMode::Framed);
    void AddFunction(std::string Name, NativeBinding Binding);

    template <class T> NativeClass<T>& Class(std::string Name)
    {
        auto& Type = Machine.CreateNativeObjectType<NativeClass<T>>(Id, Name);
        AddClass(Type);
        return Type;
    }

    void AddValue(std::string Name, NativeValueType Type, Value Member);
    void AddClass(NativeClassBase& Type);
    void AddEnum(const std::string& Name, const NativeEnumEntries& Entries);
    Value Build() const;

private:
    friend class Vm;
    friend struct RuntimeBridge;
    void AddMember(std::string Name, Value Member);
    static bool IsNamespace(const NativeObject& Object);
    static void LinkEnums(const NativeObject& Object, const Feather::Module& Consumer, const std::string& Alias);
    class Namespace;
    Vm& Machine;
    NativeModuleGuid Id;
    std::shared_ptr<Namespace> Module;
    const NativeModuleDeclaration* Declaration = nullptr;
};

// 包含静态声明元数据与延迟 VM 安装器列表的已注册原生模块。
struct RegisteredNativeModule : NativeModuleDeclaration
{
    std::string Describe() const
    {
        return NativeModuleDeclaration::Describe(Enums);
    }

private:
    friend class NativeRegistry;
    std::vector<std::function<void(Vm&, NativeModuleBuilder&)>> Installers;
    NativeEnums Enums;
};

// 脱离 VM 实例记录原生类、函数、常量与枚举签名及 C++ 实现的注册表，可复用于编译期声明生成与多 VM 安装。
class NativeRegistry final
{
public:
    NativeRegistry(NativeModuleGuid Id, std::string Name)
    {
        Schema.Id = Id;
        Schema.Name = std::move(Name);
    }

    NativeRegistry(const NativeRegistry&) = delete;

    const RegisteredNativeModule& Declaration() const
    {
        return Schema;
    }

    // 跨 VM 标识某个已注册原生类 T 的键，通过 In(vm) 获取对应 VM 中的 NativeClass<T> 实例。
    template <class T> struct ClassKey
    {
        NativeTypeId Id;

        NativeClass<T>& In(Vm& Machine) const
        {
            auto* Type = dynamic_cast<NativeClass<T>*>(Machine.FindNativeObjectType(Id));
            if (!Type)
                throw std::logic_error("native class unavailable: " + Id.Name);
            return *Type;
        }
    };

    // 用于向已注册原生类继续声明方法、静态方法、属性、构造函数及嵌套类型的流式注册句柄。
    template <class T> class ClassRegistration
    {
    public:
        ClassKey<T> Key;

        template <class U> ClassRegistration<U> Class(std::string Name, std::vector<std::string> Parameters = {})
        {
            return Registry.Class<U>(Key.Id.Name + "." + Name, std::move(Parameters));
        }

        template <class U> NativeTypeId ResourceClass(std::string Name)
        {
            return Registry.ResourceClass<U>(Key.Id.Name + "." + Name);
        }

        NativeValueType Enum(std::string Name, NativeEnumEntries Entries)
        {
            return Registry.Enum(Key.Id.Name + "." + Name, std::move(Entries));
        }

        void Constructor(std::vector<NativeParameter> Parameters, NativeBinding::Callback Body)
        {
            if (Key.Id.Name.find('.') == std::string::npos)
                throw std::invalid_argument("Constructor requires a nested native class");
            auto Result = Key.Id;
            auto Prefix = Result.Name + "<";
            auto It = Registry.Schema.Classes.lower_bound(Prefix);
            if (It != Registry.Schema.Classes.end() && It->first.starts_with(Prefix))
                Result.Name = It->first;
            StaticMethod("New", {Result, std::move(Parameters)}, std::move(Body));
        }

        NativeValueType Type(std::string Spelling) const
        {
            return NativeValueType::Generic(Key.Id.Module, std::move(Spelling));
        }

        void Method(std::string Name, NativeSignature Sig, NativeBinding::Callback Body,
                    NativeCallMode Mode = NativeCallMode::Framed, RawNativeEntry Raw = nullptr)
        {
            if (!Body)
                throw std::invalid_argument("missing native implementation");
            AddMethod(Name, Sig);
            Registry.Schema.Installers.push_back(
                [Key = Key, Name, Sig, Body = std::move(Body), Mode, Raw](Vm& Vm, NativeModuleBuilder&)
                { Key.In(Vm).Method(Name, Sig, Body, Mode, Raw); });
        }

        void StaticMethod(std::string Name, NativeSignature Sig, NativeBinding::Callback Body)
        {
            Sig.Validate();
            if (!Body || Name.empty() || Registry.HasNested(Key.Id.Name, Name) || Schema.Methods.contains(Name) ||
                Schema.Fields.contains(Name) || !Schema.StaticMethods.emplace(Name, Sig).second)
                throw std::invalid_argument("invalid static method: " + Name);
            Registry.Schema.Installers.push_back(
                [Key = Key, Name, Sig, Body = std::move(Body)](Vm& Machine, NativeModuleBuilder&)
                { Key.In(Machine).StaticMethod(Name, Sig, Body); });
        }

        void StaticMethod(std::string Name, NativeBinding Binding)
        {
            auto Sig = Binding.GetSignature();
            Sig.Validate();
            if (Name.empty() || Registry.HasNested(Key.Id.Name, Name) || Schema.Methods.contains(Name) ||
                Schema.Fields.contains(Name) || !Schema.StaticMethods.emplace(Name, Sig).second)
                throw std::invalid_argument("invalid static method: " + Name);
            Registry.Schema.Installers.push_back(
                [Key = Key, Name = std::move(Name), Binding = std::move(Binding)](Vm& Machine, NativeModuleBuilder&)
                { Key.In(Machine).StaticMethod(Name, Binding); });
        }

        template <class R, class... A>
        void FastStaticMethod(std::string Name, R (*Entry)(A...) noexcept, std::vector<std::string> Parameters = {})
        {
            StaticMethod(std::move(Name), NativeBinding::Scalar(Entry, std::move(Parameters)));
        }

        template <auto F>
        void Method(std::string Name, std::vector<std::string> Names = {}, NativeCallMode Mode = NativeCallMode::Framed)
        {
            using Traits = NativeDetail::Member<decltype(F)>;
            using Args = typename Traits::Args;
            if (Names.size() != std::tuple_size_v<Args>)
                throw std::invalid_argument("native parameter count mismatch");
            [&]<std::size_t... I>(std::index_sequence<I...>)
            {
                Method<F>(std::move(Name),
                          NativeSignature{NativeDetail::Type<typename Traits::Result>(),
                                          {{Names[I], NativeDetail::Type<std::tuple_element_t<I, Args>>()}...}},
                          Mode);
            }(std::make_index_sequence<std::tuple_size_v<Args>>{});
        }

        template <auto F>
        void Method(std::string Name, NativeSignature Sig, NativeCallMode Mode = NativeCallMode::Framed)
        {
            NativeDetail::ValidateMember<F>(Sig);
            AddMethod(Name, Sig);
            Registry.Schema.Installers.push_back([Key = Key, Name, Sig, Mode](Vm& Vm, NativeModuleBuilder&)
                                                 { Key.In(Vm).template Method<F>(Name, Sig, Mode); });
        }

        void Property(std::string Name, NativeValueType Type, typename NativeClass<T>::Getter Read,
                      typename NativeClass<T>::Setter Write = {})
        {
            if (Type.Tag == NativeValueType::Void || Name.empty() || !Read || Registry.HasNested(Key.Id.Name, Name) ||
                Schema.StaticMethods.contains(Name) || Schema.Methods.contains(Name) ||
                !Schema.Fields.emplace(Name, Type).second)
                throw std::invalid_argument("invalid native property: " + Name);
            Registry.Schema.Installers.push_back(
                [Key = Key, Name, Type, Read = std::move(Read), Write = std::move(Write)](Vm& Vm, NativeModuleBuilder&)
                { Key.In(Vm).Property(Name, Type, Read, Write); });
        }

    private:
        friend class NativeRegistry;

        ClassRegistration(ClassKey<T> Key, NativeRegistry& Registry, NativeClassDeclaration& Schema)
            : Key(std::move(Key)), Registry(Registry), Schema(Schema)
        {
        }

        void AddMethod(const std::string& Name, const NativeSignature& Sig)
        {
            Sig.Validate();
            if (Name.empty() || Registry.HasNested(Key.Id.Name, Name) || Schema.StaticMethods.contains(Name) ||
                Schema.Fields.contains(Name) || !Schema.Methods.emplace(Name, Sig).second)
                throw std::invalid_argument("invalid native method: " + Name);
        }

        NativeRegistry& Registry;
        NativeClassDeclaration& Schema;
    };

    template <class T> ClassRegistration<T> Class(std::string Name)
    {
        return RegisterClass<T>(Name, Name);
    }

    template <class T> ClassRegistration<T> Class(std::string Name, std::vector<std::string> TypeParameters)
    {
        if (TypeParameters.empty())
            return Class<T>(std::move(Name));
        std::string Header = Name + "<";
        std::unordered_set<std::string> Seen;
        for (const auto& P : TypeParameters)
        {
            if (P.empty() ||
                P.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789") != P.npos ||
                (P.front() >= '0' && P.front() <= '9') || !Seen.insert(P).second)
                throw std::invalid_argument("invalid type parameter: " + P);
            if (Seen.size() > 1)
                Header += ", ";
            Header += P;
        }
        return RegisterClass<T>(Name, Header + ">");
    }

    template <class T> ClassRegistration<T> DerivedClass(std::string Name, ClassKey<T> Base)
    {
        CheckNested(Name);
        if (Base.Id.Module != Schema.Id || !HasClass(Base.Id.Name) || HasClass(Name) || Name.empty() ||
            Schema.Values.contains(Name) || Schema.Functions.contains(Name))
            throw std::invalid_argument("invalid derived native class: " + Name);
        auto [It, Inserted] = Schema.Classes.try_emplace(Name);
        if (!Inserted)
            throw std::invalid_argument("duplicate native class: " + Name);
        It->second.Parent = Base.Id.Name;
        NativeTypeId Id{Schema.Id, Name};
        Schema.Installers.push_back(
            [Id, Base](Vm& Machine, NativeModuleBuilder& Module)
            { Module.AddClass(Machine.CreateNativeObjectType<NativeClass<T>>(Id.Module, Id.Name, Base.In(Machine))); });
        return {{Id}, *this, It->second};
    }

    template <class T> NativeTypeId ResourceClass(std::string Name)
    {
        CheckNested(Name);
        if (Name.empty() || HasClass(Name) || Schema.Functions.contains(Name) || Schema.Values.contains(Name) ||
            !Schema.Classes.try_emplace(Name).second)
            throw std::invalid_argument("duplicate native type: " + Name);
        NativeTypeId Id{Schema.Id, Name};
        Schema.Installers.push_back([Id](Vm& Machine, NativeModuleBuilder& Module)
                                    { Module.AddClass(Machine.CreateNativeObjectType<T>(Id.Module, Id.Name)); });
        return Id;
    }

    NativeValueType Enum(std::string Name, NativeEnumEntries Entries)
    {
        CheckNested(Name);
        if (Name.find('.') == Name.npos || Entries.empty() || HasClass(Name) || Schema.Enums.contains(Name))
            throw std::invalid_argument("invalid nested enum: " + Name);
        std::unordered_set<std::string> Seen;
        for (const auto& [Member, Number] : Entries)
            if (Member.empty() || !Seen.insert(Member).second)
                throw std::invalid_argument("invalid enum member");
        Schema.Enums.emplace(Name, std::move(Entries));
        NativeValueType Type(NativeTypeId{Schema.Id, std::move(Name)});
        Type.Tag = NativeValueType::Enumeration;
        return Type;
    }

    void Function(std::string Name, NativeSignature Sig, NativeBinding::Callback Body,
                  NativeCallMode Mode = NativeCallMode::Framed)
    {
        Function(std::move(Name), NativeBinding(std::move(Sig), std::move(Body), Mode));
    }

    template <class R, class... A>
    void FastFunction(std::string Name, R (*Entry)(A...) noexcept, std::vector<std::string> Parameters = {})
    {
        Function(std::move(Name), NativeBinding::Scalar(Entry, std::move(Parameters)));
    }

    void Function(std::string Name, NativeBinding Binding)
    {
        const auto& Sig = Binding.GetSignature();
        if (Name.empty() || Schema.Values.contains(Name) || HasClass(Name) ||
            !Schema.Functions.emplace(Name, Sig).second)
            throw std::invalid_argument("invalid native function: " + Name);
        Schema.Installers.push_back([Name, Binding = std::move(Binding)](Vm&, NativeModuleBuilder& Module)
                                    { Module.AddFunction(Name, Binding); });
    }

    void Constant(std::string Name, NativeValueType Type, Value Literal)
    {
        if (Type.Tag == NativeValueType::Void || Name.empty() || Schema.Functions.contains(Name) || HasClass(Name) ||
            Literal.GetType() == ValueType::Object || !Type.Accepts(Literal) ||
            !Schema.Values.emplace(Name, Type).second)
            throw std::invalid_argument("invalid native constant: " + Name);
        Schema.Installers.push_back([Name, Type, Literal](Vm&, NativeModuleBuilder& Module)
                                    { Module.AddValue(Name, Type, Literal); });
    }

    // 将注册表中记录的所有类型、函数、常量与枚举安装到目标 VM 并返回模块命名空间对象。
    Value Install(Vm& Machine) const
    {
        NativeModuleBuilder Module(Machine, Schema);
        for (const auto& Install : Schema.Installers)
            Install(Machine, Module);
        for (const auto& [Name, Entries] : Schema.Enums)
            Module.AddEnum(Name, Entries);
        return Module.Build();
    }

private:
    bool HasNested(const std::string& Owner, const std::string& Member) const
    {
        auto Name = Owner + "." + Member;
        return HasClass(Name) || Schema.Enums.contains(Name);
    }

    void CheckNested(const std::string& Name) const
    {
        auto Dot = Name.rfind('.');
        if (Dot == Name.npos)
            return;
        auto Parent = Name.substr(0, Dot);
        auto Owner = Schema.Classes.find(Parent);
        if (Owner == Schema.Classes.end())
        {
            auto Prefix = Parent + "<";
            Owner = Schema.Classes.lower_bound(Prefix);
            if (Owner != Schema.Classes.end() && !Owner->first.starts_with(Prefix))
                Owner = Schema.Classes.end();
        }
        auto Member = Name.substr(Dot + 1);
        if (Member.empty() || Owner == Schema.Classes.end() || Owner->second.Methods.contains(Member) ||
            Owner->second.StaticMethods.contains(Member) || Owner->second.Fields.contains(Member) ||
            Schema.Enums.contains(Name))
            throw std::invalid_argument("invalid nested type: " + Name);
    }

    bool HasClass(const std::string& Name) const
    {
        if (Schema.Classes.contains(Name))
            return true;
        auto Prefix = Name + "<";
        auto It = Schema.Classes.lower_bound(Prefix);
        return It != Schema.Classes.end() && It->first.starts_with(Prefix);
    }

    template <class T> ClassRegistration<T> RegisterClass(const std::string& Name, const std::string& Header)
    {
        CheckNested(Name);
        if (Name.empty() || HasClass(Name) || Schema.Values.contains(Name) || Schema.Functions.contains(Name))
            throw std::invalid_argument("invalid native class: " + Name);
        auto [It, Inserted] = Schema.Classes.try_emplace(Header);
        if (!Inserted)
            throw std::invalid_argument("duplicate native declaration: " + Header);
        Schema.Installers.push_back([Name](Vm&, NativeModuleBuilder& Module) { Module.Class<T>(Name); });
        return {{NativeTypeId{Schema.Id, Name}}, *this, It->second};
    }

    RegisteredNativeModule Schema;
};

// 原生模块与宿主运行环境之间的协作接口，支持在独立 OS 线程上创建隔离 Worker VM、跨线程派发脚本及注册关闭钩子。
class NativeModuleHost
{
public:
    using WorkerMain = std::function<void(NativeModuleHost&)>;

    virtual ~NativeModuleHost() = default;
    // 在当前调用的 OS 线程上创建隔离 VM 并执行 Main；子 VM 在 Main 期间可通过 GetWorkerState 读取传入状态。
    virtual void RunWorker(std::vector<std::string> Paths, NativeModuleGuid Owner, void* State,
                           const WorkerMain& Main) const = 0;
    virtual void* GetWorkerState(NativeModuleGuid Owner) const noexcept = 0;
    virtual Value DispatchScript(const ScriptFunctionAddress& Address, std::span<const std::uint8_t> Arguments) = 0;
    // Stop 不得抛出异常；宿主在销毁 VM 前（包括异常退出路径）都会调用它以清理后台资源。
    virtual void RegisterShutdown(std::function<void()> Finish, std::function<void()> Stop) = 0;
};

// 初始化原生模块时传入的 VM 与可选宿主 I/O、Worker 宿主上下文。
struct NativeModuleContext
{
    Vm& Machine;
    std::istream* Input = nullptr;
    std::ostream* Output = nullptr;
    NativeModuleHost* Host = nullptr;
};

// 原生动态库导出的模块描述符。
struct NativeModuleDescriptor
{
    NativeModuleGuid Id;
    const char* Name;
    // 若模块通过 FeatherExportTypes 注册了导出，此可选回调用于按 VM 执行初始化，返回 null 或 Error。
    Value (*Create)(const NativeModuleContext&);
};

inline constexpr const char* NativeModuleEntryName = "FeatherNativeModule";
inline constexpr const char* NativeExportEntryName = "FeatherExportTypes";
using NativeExportEntry = void (*)(NativeRegistry&);
using NativeModuleEntry = const NativeModuleDescriptor* (*)();

} // namespace Feather

// 原生扩展模块使用 FEATHER_NATIVE_EXPORT 定义该入口函数。
// extern "C" 仅用于固定导出符号名；描述符与 Feather::Value 仍遵循 C++ ABI。
extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModule();
