#pragma once

#include <Feather/NativeClass.h>

#include <iosfwd>

namespace Feather {

struct NativeClassDeclaration {
    std::string Parent;
    std::map<std::string, NativeSignature> Methods, StaticMethods;
    std::map<std::string, NativeValueType> Fields;
};

using NativeEnumEntries = std::vector<std::pair<std::string, std::int32_t>>;
using NativeEnums = std::map<std::string, NativeEnumEntries>;

struct NativeModuleDeclaration {
    NativeModuleGuid Id;
    std::string Name;
    std::map<std::string, NativeClassDeclaration> Classes;
    std::map<std::string, NativeSignature> Functions;
    std::map<std::string, NativeValueType> Values;
    FEATHER_API std::string Describe() const;
    FEATHER_API std::string Describe(const NativeEnums& Enums) const;
};

class FEATHER_API NativeModuleBuilder final {
public:
    NativeModuleBuilder(Vm& Machine, NativeModuleGuid Id, std::string Name);
    NativeModuleBuilder(Vm& Machine, const NativeModuleDeclaration& Declaration);
    NativeModuleBuilder(Vm&, NativeModuleDeclaration&&) = delete;
    void BindFunction(std::string Name, NativeBinding::Callback Body, NativeCallMode Mode = NativeCallMode::Framed);
    void AddFunction(std::string Name, NativeSignature Signature, NativeBinding::Callback Body, NativeCallMode Mode = NativeCallMode::Framed);
    void AddFunction(std::string Name, NativeBinding Binding);
    template<class T> NativeClass<T>& Class(std::string Name) {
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
    void AddMember(std::string Name, Value Member);
    static bool IsNamespace(const NativeObject& Object);
    static void LinkEnums(const NativeObject& Object, const Feather::Module& Consumer, const std::string& Alias);
    class Namespace;
    Vm& Machine;
    NativeModuleGuid Id;
    std::shared_ptr<Namespace> Module;
    const NativeModuleDeclaration* Declaration = nullptr;
};

struct RegisteredNativeModule : NativeModuleDeclaration {
    std::string Describe() const { return NativeModuleDeclaration::Describe(Enums); }
private:
    friend class NativeRegistry;
    std::vector<std::function<void(Vm&, NativeModuleBuilder&)>> Installers;
    NativeEnums Enums;
};

// Registration records signatures and their C++ implementations without requiring a VM.
class NativeRegistry final {
public:
    NativeRegistry(NativeModuleGuid Id, std::string Name) { Schema.Id = Id; Schema.Name = std::move(Name); }
    NativeRegistry(const NativeRegistry&) = delete;
    const RegisteredNativeModule& Declaration() const { return Schema; }

    template<class T> struct ClassKey {
        NativeTypeId Id;
        NativeClass<T>& In(Vm& Machine) const {
            auto* Type = dynamic_cast<NativeClass<T>*>(Machine.FindNativeObjectType(Id));
            if (!Type) throw std::logic_error("native class unavailable: " + Id.Name);
            return *Type;
        }
    };

    template<class T> class ClassRegistration {
    public:
        ClassKey<T> Key;
        template<class U> ClassRegistration<U> Class(std::string Name, std::vector<std::string> Parameters = {}) {
            return Registry.Class<U>(Key.Id.Name + "." + Name, std::move(Parameters));
        }
        template<class U> NativeTypeId ResourceClass(std::string Name) {
            return Registry.ResourceClass<U>(Key.Id.Name + "." + Name);
        }
        NativeValueType Enum(std::string Name, NativeEnumEntries Entries) {
            return Registry.Enum(Key.Id.Name + "." + Name, std::move(Entries));
        }
        void Constructor(std::vector<NativeParameter> Parameters, NativeBinding::Callback Body) {
            if (Key.Id.Name.find('.') == std::string::npos)
                throw std::invalid_argument("Constructor requires a nested native class");
            auto Result = Key.Id;
            auto Prefix = Result.Name + "<";
            auto It = Registry.Schema.Classes.lower_bound(Prefix);
            if (It != Registry.Schema.Classes.end() && It->first.starts_with(Prefix)) Result.Name = It->first;
            StaticMethod("New", {Result, std::move(Parameters)}, std::move(Body));
        }
        NativeValueType Type(std::string Spelling) const {
            return NativeValueType::Generic(Key.Id.Module, std::move(Spelling));
        }
        void Method(std::string Name, NativeSignature Sig, NativeBinding::Callback Body, NativeCallMode Mode = NativeCallMode::Framed) {
            if (!Body) throw std::invalid_argument("missing native implementation");
            AddMethod(Name, Sig);
            Registry.Schema.Installers.push_back([Key = Key, Name, Sig, Body = std::move(Body), Mode](Vm& Vm, NativeModuleBuilder&) {
                Key.In(Vm).Method(Name, Sig, Body, Mode);
            });
        }
        void StaticMethod(std::string Name, NativeSignature Sig, NativeBinding::Callback Body) {
            Sig.Validate();
            if (!Body || Name.empty() || Registry.HasNested(Key.Id.Name, Name) || Schema.Methods.contains(Name) || Schema.Fields.contains(Name) ||
                !Schema.StaticMethods.emplace(Name, Sig).second) throw std::invalid_argument("invalid static method: " + Name);
            Registry.Schema.Installers.push_back([Key = Key, Name, Sig, Body = std::move(Body)](Vm& Machine, NativeModuleBuilder&) {
                Key.In(Machine).StaticMethod(Name, Sig, Body);
            });
        }
        template<auto F> void Method(std::string Name, std::vector<std::string> Names = {}) {
            using Traits = NativeDetail::Member<decltype(F)>;
            using Args = typename Traits::Args;
            if (Names.size() != std::tuple_size_v<Args>) throw std::invalid_argument("native parameter count mismatch");
            [&]<std::size_t... I>(std::index_sequence<I...>) {
                Method<F>(std::move(Name), NativeSignature{NativeDetail::Type<typename Traits::Result>(),
                    {{Names[I], NativeDetail::Type<std::tuple_element_t<I,Args>>()}...}});
            }(std::make_index_sequence<std::tuple_size_v<Args>>{});
        }
        template<auto F> void Method(std::string Name, NativeSignature Sig) {
            NativeDetail::ValidateMember<F>(Sig);
            AddMethod(Name, Sig);
            Registry.Schema.Installers.push_back([Key = Key, Name, Sig](Vm& Vm, NativeModuleBuilder&) {
                Key.In(Vm).template Method<F>(Name, Sig);
            });
        }
        void Property(std::string Name, NativeValueType Type, typename NativeClass<T>::Getter Read,
                      typename NativeClass<T>::Setter Write = {}) {
            if (Type.Tag == NativeValueType::Void || Name.empty() || !Read || Registry.HasNested(Key.Id.Name, Name) || Schema.StaticMethods.contains(Name) || Schema.Methods.contains(Name) || !Schema.Fields.emplace(Name, Type).second)
                throw std::invalid_argument("invalid native property: " + Name);
            Registry.Schema.Installers.push_back([Key = Key, Name, Type, Read = std::move(Read), Write = std::move(Write)]
                                          (Vm& Vm, NativeModuleBuilder&) {
                Key.In(Vm).Property(Name, Type, Read, Write);
            });
        }
    private:
        friend class NativeRegistry;
        ClassRegistration(ClassKey<T> Key, NativeRegistry& Registry, NativeClassDeclaration& Schema)
            : Key(std::move(Key)), Registry(Registry), Schema(Schema) {}
        void AddMethod(const std::string& Name, const NativeSignature& Sig) {
            Sig.Validate();
            if (Name.empty() || Registry.HasNested(Key.Id.Name, Name) || Schema.StaticMethods.contains(Name) || Schema.Fields.contains(Name) || !Schema.Methods.emplace(Name, Sig).second)
                throw std::invalid_argument("invalid native method: " + Name);
        }
        NativeRegistry& Registry;
        NativeClassDeclaration& Schema;
    };

    template<class T> ClassRegistration<T> Class(std::string Name) {
        return RegisterClass<T>(Name, Name);
    }
    template<class T> ClassRegistration<T> Class(std::string Name, std::vector<std::string> TypeParameters) {
        if (TypeParameters.empty()) return Class<T>(std::move(Name));
        std::string Header = Name + "<";
        std::unordered_set<std::string> Seen;
        for (const auto& P : TypeParameters) {
            if (P.empty() || P.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789") != P.npos ||
                (P.front() >= '0' && P.front() <= '9') || !Seen.insert(P).second)
                throw std::invalid_argument("invalid type parameter: " + P);
            if (Seen.size() > 1) Header += ", ";
            Header += P;
        }
        return RegisterClass<T>(Name, Header + ">");
    }
    template<class T> ClassRegistration<T> DerivedClass(std::string Name, ClassKey<T> Base) {
        CheckNested(Name);
        if (Base.Id.Module != Schema.Id || !HasClass(Base.Id.Name) || HasClass(Name) || Name.empty() ||
            Schema.Values.contains(Name) || Schema.Functions.contains(Name))
            throw std::invalid_argument("invalid derived native class: " + Name);
        auto [It, Inserted] = Schema.Classes.try_emplace(Name);
        if (!Inserted) throw std::invalid_argument("duplicate native class: " + Name);
        It->second.Parent = Base.Id.Name;
        NativeTypeId Id{Schema.Id, Name};
        Schema.Installers.push_back([Id, Base](Vm& Machine, NativeModuleBuilder& Module) {
            Module.AddClass(Machine.CreateNativeObjectType<NativeClass<T>>(Id.Module, Id.Name, Base.In(Machine)));
        });
        return {{Id}, *this, It->second};
    }
    template<class T> NativeTypeId ResourceClass(std::string Name) {
        CheckNested(Name);
        if (Name.empty() || HasClass(Name) || Schema.Functions.contains(Name) || Schema.Values.contains(Name) ||
            !Schema.Classes.try_emplace(Name).second) throw std::invalid_argument("duplicate native type: " + Name);
        NativeTypeId Id{Schema.Id, Name};
        Schema.Installers.push_back([Id](Vm& Machine, NativeModuleBuilder& Module) {
            Module.AddClass(Machine.CreateNativeObjectType<T>(Id.Module, Id.Name));
        });
        return Id;
    }
    NativeValueType Enum(std::string Name, NativeEnumEntries Entries) {
        CheckNested(Name);
        if (Name.find('.') == Name.npos || Entries.empty() || HasClass(Name) || Schema.Enums.contains(Name))
            throw std::invalid_argument("invalid nested enum: " + Name);
        std::unordered_set<std::string> Seen;
        for (const auto& [Member, Number] : Entries)
            if (Member.empty() || !Seen.insert(Member).second) throw std::invalid_argument("invalid enum member");
        Schema.Enums.emplace(Name, std::move(Entries));
        NativeValueType Type(NativeTypeId{Schema.Id, std::move(Name)});
        Type.Tag = NativeValueType::Enumeration;
        return Type;
    }
    void Function(std::string Name, NativeSignature Sig, NativeBinding::Callback Body, NativeCallMode Mode = NativeCallMode::Framed) {
        Function(std::move(Name), NativeBinding(std::move(Sig), std::move(Body), Mode));
    }
    template<class R, class... A>
    void FastFunction(std::string Name, R (*Entry)(A...) noexcept, std::vector<std::string> Parameters = {}) {
        Function(std::move(Name), NativeBinding::Scalar(Entry, std::move(Parameters)));
    }
    void Function(std::string Name, NativeBinding Binding) {
        const auto& Sig = Binding.GetSignature();
        if (Name.empty() || Schema.Values.contains(Name) || HasClass(Name) || !Schema.Functions.emplace(Name, Sig).second)
            throw std::invalid_argument("invalid native function: " + Name);
        Schema.Installers.push_back([Name, Binding = std::move(Binding)](Vm&, NativeModuleBuilder& Module) {
            Module.AddFunction(Name, Binding);
        });
    }
    void Constant(std::string Name, NativeValueType Type, Value Literal) {
        if (Type.Tag == NativeValueType::Void || Name.empty() || Schema.Functions.contains(Name) || HasClass(Name) ||
            Literal.GetType() == ValueType::Object || !Type.Accepts(Literal) || !Schema.Values.emplace(Name, Type).second)
            throw std::invalid_argument("invalid native constant: " + Name);
        Schema.Installers.push_back([Name, Type, Literal](Vm&, NativeModuleBuilder& Module) { Module.AddValue(Name, Type, Literal); });
    }
    Value Install(Vm& Machine) const {
        NativeModuleBuilder Module(Machine, Schema);
        for (const auto& Install : Schema.Installers) Install(Machine, Module);
        for (const auto& [Name, Entries] : Schema.Enums) Module.AddEnum(Name, Entries);
        return Module.Build();
    }
private:
    bool HasNested(const std::string& Owner, const std::string& Member) const {
        auto Name = Owner + "." + Member;
        return HasClass(Name) || Schema.Enums.contains(Name);
    }
    void CheckNested(const std::string& Name) const {
        auto Dot = Name.rfind('.');
        if (Dot == Name.npos) return;
        auto Parent = Name.substr(0, Dot);
        auto Owner = Schema.Classes.find(Parent);
        if (Owner == Schema.Classes.end()) {
            auto Prefix = Parent + "<";
            Owner = Schema.Classes.lower_bound(Prefix);
            if (Owner != Schema.Classes.end() && !Owner->first.starts_with(Prefix)) Owner = Schema.Classes.end();
        }
        auto Member = Name.substr(Dot + 1);
        if (Member.empty() || Owner == Schema.Classes.end() || Owner->second.Methods.contains(Member) ||
            Owner->second.StaticMethods.contains(Member) || Owner->second.Fields.contains(Member) || Schema.Enums.contains(Name))
            throw std::invalid_argument("invalid nested type: " + Name);
    }
    bool HasClass(const std::string& Name) const {
        if (Schema.Classes.contains(Name)) return true;
        auto Prefix = Name + "<";
        auto It = Schema.Classes.lower_bound(Prefix);
        return It != Schema.Classes.end() && It->first.starts_with(Prefix);
    }
    template<class T> ClassRegistration<T> RegisterClass(const std::string& Name, const std::string& Header) {
        CheckNested(Name);
        if (Name.empty() || HasClass(Name) || Schema.Values.contains(Name) || Schema.Functions.contains(Name))
            throw std::invalid_argument("invalid native class: " + Name);
        auto [It, Inserted] = Schema.Classes.try_emplace(Header);
        if (!Inserted) throw std::invalid_argument("duplicate native declaration: " + Header);
        Schema.Installers.push_back([Name](Vm&, NativeModuleBuilder& Module) { Module.Class<T>(Name); });
        return {{NativeTypeId{Schema.Id, Name}}, *this, It->second};
    }
    RegisteredNativeModule Schema;
};

class NativeModuleHost {
public:
    using WorkerMain = std::function<void(NativeModuleHost&)>;

    virtual ~NativeModuleHost() = default;
    // On the calling OS thread, create an isolated VM and invoke Main.
    // The child can retrieve the caller's module state for the duration of Main.
    virtual void RunWorker(std::vector<std::string> Paths, NativeModuleGuid Owner,
                           void* State, const WorkerMain& Main) const = 0;
    virtual void* GetWorkerState(NativeModuleGuid Owner) const noexcept = 0;
    virtual Value DispatchScript(const ScriptFunctionAddress& Address,
                                 std::span<const std::uint8_t> Arguments) = 0;
    // Stop must not throw. The host calls it before destroying the VM, including on failure.
    virtual void RegisterShutdown(std::function<void()> Finish, std::function<void()> Stop) = 0;
};

struct NativeModuleContext {
    Vm& Machine;
    std::istream* Input = nullptr;
    std::ostream* Output = nullptr;
    NativeModuleHost* Host = nullptr;
};

struct NativeModuleDescriptor {
    NativeModuleGuid Id;
    const char* Name;
    // With registered exports, optional per-VM initialization returns null or an error.
    Value (*Create)(const NativeModuleContext&);
};

inline constexpr const char* NativeModuleEntryName = "FeatherNativeModule";
inline constexpr const char* NativeExportEntryName = "FeatherExportTypes";
using NativeExportEntry = void (*)(NativeRegistry&);
using NativeModuleEntry = const NativeModuleDescriptor* (*)();

} // namespace Feather

// A native module defines this function with FEATHER_NATIVE_EXPORT. Its C linkage
// fixes the symbol name; the descriptor and Feather values still use the C++ ABI.
extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModule();
