#pragma once

#include <Feather/NativeClass.h>

#include <iosfwd>

namespace Feather {

struct NativeClassDeclaration {
    std::string Parent;
    std::map<std::string, NativeSignature> Methods, StaticMethods;
    std::map<std::string, NativeValueType> Fields;
};

struct NativeModuleDeclaration {
    NativeModuleGuid Id;
    std::string Name;
    std::map<std::string, NativeClassDeclaration> Classes;
    std::map<std::string, NativeSignature> Functions;
    std::map<std::string, NativeValueType> Values;
    FEATHER_API std::string Describe() const;
};

class FEATHER_API NativeModuleBuilder final {
public:
    using Function = std::function<Value(const std::vector<Value>&)>;
    NativeModuleBuilder(Vm& Machine, NativeModuleGuid Id, std::string Name);
    NativeModuleBuilder(Vm& Machine, const NativeModuleDeclaration& Declaration);
    NativeModuleBuilder(Vm&, NativeModuleDeclaration&&) = delete;
    void BindFunction(std::string Name, NativeBinding::Callback Body);
    void AddFunction(std::string Name, Function Body);
    void AddFunction(std::string Name, NativeSignature Signature, NativeBinding::Callback Body);
    template<class T> NativeClass<T>& Class(std::string Name) {
        auto& Type = Machine.CreateNativeObjectType<NativeClass<T>>(Id, Name);
        AddClass(Type);
        return Type;
    }
    void AddValue(std::string Name, Value Member);
    void AddClass(NativeClassBase& Type);
    Value Build() const;
private:
    class Namespace;
    Vm& Machine;
    NativeModuleGuid Id;
    std::shared_ptr<Namespace> Module;
    const NativeModuleDeclaration* Declaration = nullptr;
};

// Registration records signatures and their C++ implementations without requiring a VM.
class NativeRegistry final {
public:
    NativeRegistry(NativeModuleGuid Id, std::string Name) : Schema{Id, std::move(Name)} {}
    NativeRegistry(const NativeRegistry&) = delete;
    const NativeModuleDeclaration& Declaration() const { return Schema; }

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
        NativeValueType Type(std::string Spelling) const {
            return NativeValueType::Generic(Key.Id.Module, std::move(Spelling));
        }
        void Method(std::string Name, NativeSignature Sig, NativeBinding::Callback Body) {
            if (!Body) throw std::invalid_argument("missing native implementation");
            AddMethod(Name, Sig);
            Registry.Installers.push_back([Key = Key, Name, Sig, Body = std::move(Body)](Vm& Vm, NativeModuleBuilder&) {
                Key.In(Vm).Method(Name, Sig, Body);
            });
        }
        void StaticMethod(std::string Name, NativeSignature Sig, NativeBinding::Callback Body) {
            Sig.Validate();
            if (!Body || Name.empty() || Schema.Methods.contains(Name) || Schema.Fields.contains(Name) ||
                !Schema.StaticMethods.emplace(Name, Sig).second) throw std::invalid_argument("invalid static method: " + Name);
            Registry.Installers.push_back([Key = Key, Name, Sig, Body = std::move(Body)](Vm& Machine, NativeModuleBuilder&) {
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
            Registry.Installers.push_back([Key = Key, Name, Sig](Vm& Vm, NativeModuleBuilder&) {
                Key.In(Vm).template Method<F>(Name, Sig);
            });
        }
        void Property(std::string Name, NativeValueType Type, typename NativeClass<T>::Getter Read,
                      typename NativeClass<T>::Setter Write = {}) {
            if (Name.empty() || !Read || Schema.StaticMethods.contains(Name) || Schema.Methods.contains(Name) || !Schema.Fields.emplace(Name, Type).second)
                throw std::invalid_argument("invalid native property: " + Name);
            Registry.Installers.push_back([Key = Key, Name, Type, Read = std::move(Read), Write = std::move(Write)]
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
            if (Name.empty() || Schema.StaticMethods.contains(Name) || Schema.Fields.contains(Name) || !Schema.Methods.emplace(Name, Sig).second)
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
        if (Base.Id.Module != Schema.Id || !HasClass(Base.Id.Name) || HasClass(Name) || Name.empty() ||
            Schema.Values.contains(Name) || Schema.Functions.contains(Name))
            throw std::invalid_argument("invalid derived native class: " + Name);
        auto [It, Inserted] = Schema.Classes.try_emplace(Name);
        if (!Inserted) throw std::invalid_argument("duplicate native class: " + Name);
        It->second.Parent = Base.Id.Name;
        NativeTypeId Id{Schema.Id, Name};
        Installers.push_back([Id, Base](Vm& Machine, NativeModuleBuilder& Module) {
            Module.AddClass(Machine.CreateNativeObjectType<NativeClass<T>>(Id.Module, Id.Name, Base.In(Machine)));
        });
        return {{Id}, *this, It->second};
    }
    template<class T> NativeTypeId ResourceClass(std::string Name) {
        if (Name.empty() || HasClass(Name) || Schema.Functions.contains(Name) || Schema.Values.contains(Name) ||
            !Schema.Classes.try_emplace(Name).second) throw std::invalid_argument("duplicate native type: " + Name);
        NativeTypeId Id{Schema.Id, Name};
        Installers.push_back([Id](Vm& Machine, NativeModuleBuilder& Module) {
            Module.AddClass(Machine.CreateNativeObjectType<T>(Id.Module, Id.Name));
        });
        return Id;
    }
    void Function(std::string Name, NativeSignature Sig, NativeBinding::Callback Body) {
        Sig.Validate();
        if (!Body || Name.empty() || Schema.Values.contains(Name) || HasClass(Name) || !Schema.Functions.emplace(Name, Sig).second)
            throw std::invalid_argument("invalid native function: " + Name);
        Installers.push_back([Name, Body = std::move(Body)](Vm&, NativeModuleBuilder& Module) {
            Module.BindFunction(Name, Body);
        });
    }
    void Constant(std::string Name, NativeValueType Type, Value Literal) {
        if (Name.empty() || Schema.Functions.contains(Name) || HasClass(Name) ||
            Literal.GetType() == ValueType::Object || !Type.Accepts(Literal) || !Schema.Values.emplace(Name, Type).second)
            throw std::invalid_argument("invalid native constant: " + Name);
        Installers.push_back([Name, Literal](Vm&, NativeModuleBuilder& Module) { Module.AddValue(Name, Literal); });
    }
    Value Install(Vm& Machine) const {
        NativeModuleBuilder Module(Machine, Schema);
        for (const auto& Install : Installers) Install(Machine, Module);
        return Module.Build();
    }
private:
    // V2 modules allocate declaration map nodes in their own DLL. Keep their
    // layout stable by storing the full declaration name in the existing key.
    bool HasClass(const std::string& Name) const {
        if (Schema.Classes.contains(Name)) return true;
        auto Prefix = Name + "<";
        auto It = Schema.Classes.lower_bound(Prefix);
        return It != Schema.Classes.end() && It->first.starts_with(Prefix);
    }
    template<class T> ClassRegistration<T> RegisterClass(const std::string& Name, const std::string& Header) {
        if (Name.empty() || HasClass(Name) || Schema.Values.contains(Name) || Schema.Functions.contains(Name))
            throw std::invalid_argument("invalid native class: " + Name);
        auto [It, Inserted] = Schema.Classes.try_emplace(Header);
        if (!Inserted) throw std::invalid_argument("duplicate native declaration: " + Header);
        Installers.push_back([Name](Vm&, NativeModuleBuilder& Module) { Module.Class<T>(Name); });
        return {{NativeTypeId{Schema.Id, Name}}, *this, It->second};
    }
    NativeModuleDeclaration Schema;
    std::vector<std::function<void(Vm&, NativeModuleBuilder&)>> Installers;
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

inline constexpr const char* NativeModuleEntryName = "FeatherNativeModuleV2";
inline constexpr const char* NativeExportEntryName = "FeatherExportTypesV2";
using NativeExportEntry = void (*)(NativeRegistry&);
using NativeModuleEntry = const NativeModuleDescriptor* (*)();

} // namespace Feather

// A native module defines this function with FEATHER_NATIVE_EXPORT. Its C linkage
// fixes the symbol name; the descriptor and Feather values still use the C++ ABI.
extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModuleV2();
