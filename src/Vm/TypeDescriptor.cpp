#include "Internal.h"
#include <Feather/NativeClass.h>
#include <algorithm>

namespace Feather {

std::string TypeDescriptor::Text() const {
    if (Children.empty()) return Name;
    if (Kind == TypeKind::Qualified)
        return Name == "?" ? Children[0]->Text() + "?" : Name + Children[0]->Text();
    const bool Applied = Kind == TypeKind::Apply;
    std::string Result = Applied ? Children[0]->Text() + "<" : "(";
    for (size_t I = Applied; I < Children.size() - !Applied; ++I) {
        if (I > size_t(Applied)) Result += ",";
        Result += Children[I]->Text();
    }
    return Applied ? Result + ">" : Result + ")->" + Children.back()->Text();
}

const TypeDescriptor* Vm::DeclarationType(const Module& Module, std::string_view Name) {
    auto* Owner = &Module;
    std::shared_ptr<const Feather::Module> Dependency;
    auto Retain = [&] {
        if (TypeOwners.contains(Owner)) return;
        if (!Dependency && Owner != Program.get() && !ModuleByProgram.contains(Owner))
            throw std::invalid_argument("unbound type declaration");
        TypeOwners.emplace(Owner, Dependency ? Dependency : Owner == Program.get() ? Program : ModuleByProgram.at(Owner)->Program);
    };
    for (unsigned Depth = 0; Depth < 64; ++Depth) {
        auto C = std::ranges::find(Owner->Classes, Name, &Feather::ClassLayout::Name);
        if (C != Owner->Classes.end() && C->NativeModule) {
            auto* Native = FindNativeObjectType({*C->NativeModule, C->DefinitionName});
            if (!Native) throw std::invalid_argument("unbound native type " + C->Name);
            Retain();
            NativeDeclarations.try_emplace(Native, Owner, static_cast<std::uint32_t>(C - Owner->Classes.begin()));
            return &*Descriptors.insert({TypeKind::DeclRef, C->DefinitionName, nullptr, Native}).first;
        }
        bool Enum = std::ranges::find(Owner->Enums, Name, &EnumLayout::Name) != Owner->Enums.end();
        const auto& Links = Owner->GetTypeLinks(Enum);
        auto Link = Links.find(std::string(Name));
        if (Link == Links.end()) {
            auto* Identity = C != Owner->Classes.end() || Enum ? Owner : nullptr;
            if (Identity) Retain();
            return &*Descriptors.insert({TypeKind::DeclRef, std::string(Name), Identity}).first;
        }
        Dependency = Link->second.first.lock();
        if (!Dependency) throw std::invalid_argument("unbound imported type");
        Owner = Dependency.get();
        Name = Enum ? Owner->Enums.at(Link->second.second).Name : Owner->Classes.at(Link->second.second).Name;
    }
    throw std::invalid_argument("recursive declaration link");
}

const TypeDescriptor* Vm::BindType(const Module& Owner, TypeId Id, const TypeDescriptor* Environment) {
    const auto& E = Owner.Types.at(Id);
    if (E.Kind == TypeKind::DeclRef) return DeclarationType(Owner, E.Name);
    if (E.Kind == TypeKind::TypeParam) {
        auto* Base = DeclarationType(Owner, E.Name);
        auto* Projected = Environment ? ProjectType(*Environment, *Base) : nullptr;
        if (!Projected || Projected->Kind != TypeKind::Apply)
            return &*Descriptors.insert({TypeKind::Dynamic, "dynamic"}).first;
        return Projected->Children.at(1u + E.Parameter);
    }
    TypeDescriptor T{E.Kind, E.Name};
    for (auto Child : E.Children) T.Children.push_back(BindType(Owner, Child, Environment));
    return &*Descriptors.insert(std::move(T)).first;
}

const TypeDescriptor* Vm::ProjectType(const TypeDescriptor& Actual, const TypeDescriptor& Base) {
    if (&Actual.Base() == &Base) return &Actual;
    const auto& Origin = Actual.Base();
    auto* Owner = Origin.Owner;
    const Feather::ClassLayout* C = nullptr;
    if (Origin.Native) {
        auto It = NativeDeclarations.find(Origin.Native);
        if (It == NativeDeclarations.end()) return nullptr;
        Owner = It->second.first;
        C = &Owner->Classes[It->second.second];
    } else if (Owner) {
        auto It = std::ranges::find(Owner->Classes, Origin.Name, &Feather::ClassLayout::Name);
        if (It != Owner->Classes.end()) C = &*It;
    }
    if (!C) return nullptr;
    // BaseContracts already contains the transitive, substituted interface and parent list.
    for (auto Id : C->BaseContracts) {
        const auto& E = Owner->Types.at(Id);
        const auto& Root = E.Kind == TypeKind::Apply ? Owner->Types.at(E.Children[0]) : E;
        if (DeclarationType(*Owner, Root.Name) == &Base) return BindType(*Owner, Id, &Actual);
    }
    return nullptr;
}

const TypeDescriptor* Vm::TypeOfInstance(const Value& Input) const {
    if (Input.IsScriptObject()) return Input.AsScriptObject()->GetTypeDescriptor();
    if (Input.GetType() != ValueType::Object) return nullptr;
    return NativeInstanceEnvironment(*Input.AsNativeObject());
}

const TypeDescriptor* Vm::NativeInstanceEnvironment(const NativeObject& Input) const {
    auto It = NativeInstanceTypes.find(&Input);
    return It == NativeInstanceTypes.end() || It->second.first.expired() ? nullptr : It->second.second;
}

const TypeDescriptor* Vm::NativeMemberType(const TypeDescriptor& Environment, std::string_view Member) {
    auto It = NativeDeclarations.find(Environment.Base().Native);
    if (It == NativeDeclarations.end()) return nullptr;
    const auto& [Owner, Index] = It->second;
    auto& Contracts = Owner->Classes.at(Index).MemberContracts;
    auto Found = Contracts.find(Member);
    return Found == Contracts.end() ? nullptr : BindType(*Owner, Found->second, &Environment);
}

bool Vm::Accepts(const TypeDescriptor& Type, const Value& Input) {
    if (Type.Kind == TypeKind::Apply) {
        if (Input.GetType() == ValueType::Null) return Accepts(Type.Base(), Input);
        const auto* Actual = TypeOfInstance(Input);
        return Actual && ProjectType(*Actual, Type.Base()) == &Type;
    }
    if (Type.Kind == TypeKind::FunctionSignature && Input.GetType() == ValueType::Object) {
        auto* Fn = CallablePrototype(Input.AsObject());
        if (Fn && Fn->GetBody().DeclaredType && Fn->GetBody().RestType.empty()) {
            const auto* Closure = ClosureObject::FromObject(Input.AsObject());
            const auto& Body = Fn->GetBody();
            const auto* Actual = BindType(*Fn->GetOwner(), *Body.DeclaredType, Closure ? Closure->Environment : nullptr);
            if (Actual == &Type) return true;
            if (!Body.CaptureCount || Body.Defaults.empty() || !Body.Defaults.back() ||
                Type.Children.size() > Actual->Children.size() || Type.Children.back() != Actual->Children.back())
                return false;
            const auto Count = Type.Children.size() - 1;
            for (size_t I = 0; I < Count; ++I) {
                auto* Expected = Type.Children[I];
                if (Expected->Kind == TypeKind::Qualified && Expected->Name == "?") {
                    if (!Body.Defaults[I]) return false;
                    Expected = Expected->Children.front();
                }
                if (Expected != Actual->Children[I]) return false;
            }
            return std::all_of(Body.Defaults.begin() + Count, Body.Defaults.end(), [](const auto& D) { return D.has_value(); });
        }
    }
    if (Type.Native) {
        if (Input.GetType() == ValueType::Null) return true;
        auto* Instance = Input.GetType() == ValueType::Object && !Input.IsScriptObject()
            ? Input.AsNativeObject()->GetInstanceClass() : nullptr;
        return Instance && Instance->IsA(Type.Native->GetId());
    }
    return (Type.Owner ? Type.Owner : Program.get())->Accepts(Type.Text(), Input, true);
}

} // namespace Feather
