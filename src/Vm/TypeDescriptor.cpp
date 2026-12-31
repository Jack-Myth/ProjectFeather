// 实现运行时类型描述符（TypeDescriptor）的驻留、泛型替换、基类/接口投影、
// 类型守卫内联缓存（MatchesGuard）以及运行时类型契约校验（Vm::Accepts）。
#include "Internal.h"
#include "../TypeParameters.hpp"
#include <Feather/NativeClass.h>
#include <algorithm>

namespace Feather
{

std::string TypeDescriptor::Text() const
{
    if (Children.empty())
        return Name;
    if (Kind == TypeKind::Qualified)
        return Name == "?" ? Children[0]->Text() + "?" : Name + Children[0]->Text();
    const bool Applied = Kind == TypeKind::Apply;
    std::string Result = Applied ? Children[0]->Text() + "<" : "(";
    for (size_t I = Applied; I < Children.size() - !Applied; ++I)
    {
        if (I > size_t(Applied))
            Result += ",";
        Result += Children[I]->Text();
    }
    return Applied ? Result + ">" : Result + ")->" + Children.back()->Text();
}

// 沿跨模块导入链解析声明型类型（类、枚举、原生类型）的唯一规范 TypeDescriptor，最多追踪 64 层以防环路。
const TypeDescriptor* Vm::DeclarationType(const Module& Module, std::string_view Name)
{
    auto* Owner = &Module;
    std::shared_ptr<const Feather::Module> Dependency;
    auto Retain = [&]
    {
        if (TypeOwners.contains(Owner))
            return;
        if (!Dependency && Owner != Program.get() && !ModuleByProgram.contains(Owner))
            throw std::invalid_argument("unbound type declaration");
        TypeOwners.emplace(Owner, Dependency               ? Dependency
                                  : Owner == Program.get() ? Program
                                                           : ModuleByProgram.at(Owner)->Program);
    };
    for (unsigned Depth = 0; Depth < 64; ++Depth)
    {
        auto C = std::ranges::find(Owner->Classes, Name, &Feather::ClassLayout::Name);
        if (C != Owner->Classes.end() && C->NativeModule)
        {
            auto* Native = FindNativeObjectType({*C->NativeModule, C->DefinitionName});
            if (!Native)
                throw std::invalid_argument("unbound native type " + C->Name);
            Retain();
            NativeDeclarations.try_emplace(Native, Owner, static_cast<std::uint32_t>(C - Owner->Classes.begin()));
            return InternDescriptor({TypeKind::DeclRef, C->DefinitionName, nullptr, Native});
        }
        bool Enum = std::ranges::find(Owner->Enums, Name, &EnumLayout::Name) != Owner->Enums.end();
        const auto& Links = Owner->GetTypeLinks(Enum);
        auto Link = Links.find(std::string(Name));
        if (Link == Links.end())
        {
            auto* Identity = C != Owner->Classes.end() || Enum ? Owner : nullptr;
            if (Identity)
                Retain();
            TypeDescriptor T{TypeKind::DeclRef, std::string(Name), Identity};
            if (C != Owner->Classes.end())
                T.ClassIndex = static_cast<uint32_t>(C - Owner->Classes.begin());
            return InternDescriptor(std::move(T));
        }
        Dependency = Link->second.first.lock();
        if (!Dependency)
            throw std::invalid_argument("unbound imported type");
        Owner = Dependency.get();
        Name = Enum ? Owner->Enums.at(Link->second.second).Name : Owner->Classes.at(Link->second.second).Name;
    }
    throw std::invalid_argument("recursive declaration link");
}

void TypeBindings::Reset()
{
    Substitutions.clear();
    InstanceProofs.clear();
    std::ranges::fill(MethodInterfaces, nullptr);
    for (auto& G : Guards)
    {
        G.AcceptedInstance = nullptr;
        if (!IsLocalContract(*G.Owner, G.Id))
        {
            G.Environment = G.Expected = G.ArrayApplication = G.ParamOwner = nullptr;
            G.InstanceShape = nullptr;
            G.Scalars = {};
        }
    }
}

// 预先绑定模块中已就绪的封闭类型守卫；尚未注册的原生类型或未链接的导入声明会被跳过待后续再绑定。
void Vm::PrebindTypes(const Module& Owner)
{
    // 原生声明可能在 VM 创建后才注册；导入声明则在 BindImport 建立链接后才获得身份。
    auto* Bindings = BindingsFor(Owner);
    if (Bindings->MethodInterfaces.size() != Owner.MethodRefs.size())
        Bindings->MethodInterfaces.assign(Owner.MethodRefs.size(), nullptr);
    for (std::size_t I = 0; I < Owner.MethodRefs.size(); ++I)
    {
        if (Bindings->MethodInterfaces[I])
            continue;
        const auto& C = Owner.Classes[Owner.MethodRefs[I].Owner];
        if (C.Interface && (!C.NativeModule || FindNativeObjectType({*C.NativeModule, C.DefinitionName})) &&
            (C.NativeModule || C.ImportAlias.empty() || Owner.GetTypeLinks(false).contains(C.Name)))
            Bindings->MethodInterfaces[I] = DeclarationType(Owner, C.Name);
    }
    auto& Guards = Bindings->Guards;
    for (auto& G : Guards)
    {
        const auto& E = Owner.Types[G.Id];
        if (G.Open)
        {
            if (!G.ParamOwner && E.Kind == TypeKind::Apply && E.Children.size() == 2 &&
                Owner.Types[E.Children[1]].Kind == TypeKind::TypeParam)
            {
                const auto& ParamName = Owner.Types[E.Children[1]].Name;
                auto C = std::ranges::find(Owner.Classes, ParamName, &Feather::ClassLayout::Name);
                if (C != Owner.Classes.end() &&
                    (!C->NativeModule || FindNativeObjectType({*C->NativeModule, C->DefinitionName})) &&
                    (C->NativeModule || C->ImportAlias.empty() || Owner.GetTypeLinks(false).contains(ParamName)))
                    G.ParamOwner = DeclarationType(Owner, ParamName);
            }
            continue;
        }
        if (G.Expected)
            continue;
        if (std::ranges::any_of(E.Children, [&](TypeId Child) { return !Guards[Child].Expected; }))
            continue;
        if (E.Kind == TypeKind::DeclRef)
        {
            auto C = std::ranges::find(Owner.Classes, E.Name, &Feather::ClassLayout::Name);
            if (C != Owner.Classes.end())
            {
                if (C->NativeModule && !FindNativeObjectType({*C->NativeModule, C->DefinitionName}))
                    continue;
                if (!C->NativeModule && !C->ImportAlias.empty() && !Owner.GetTypeLinks(false).contains(E.Name))
                    continue;
            }
            auto Enum = std::ranges::find(Owner.Enums, E.Name, &EnumLayout::Name);
            if (Enum != Owner.Enums.end() && !Enum->ImportAlias.empty() && !Owner.GetTypeLinks(true).contains(E.Name))
                continue;
        }
        BindType(Owner, G.Id);
    }
}

// 将模块内的 TypeId 在给定泛型环境（Environment）下绑定并缓存为驻留 TypeDescriptor，同时刷新守卫的标量快路径范围。
const TypeDescriptor* Vm::BindType(const Module& Owner, TypeId Id, const TypeDescriptor* Environment)
{
    auto* Table = BindingsFor(Owner);
    if (!Table)
        return ResolveType(Owner, Id, Environment); // 临时宿主/反射表达式，不挂接模块绑定表。
    auto& G = Table->Guards.at(Id);
    if (!G.Open)
        Environment = nullptr;
    if (G.Expected && G.Environment == Environment)
        return G.Expected;
    const TypeDescriptor* Bound;
    if (G.Open)
    {
        auto Key = std::pair{Id, Environment};
        auto Found = Table->Substitutions.find(Key);
        if (Found != Table->Substitutions.end())
            Bound = Found->second;
        else
        {
            if (Environment)
            {
                auto E = Descriptors.find(*Environment);
                if (E == Descriptors.end() || &*E != Environment)
                    throw std::invalid_argument("type environment belongs to another VM");
            }
            Bound = ResolveType(Owner, Id, Environment);
            Table->Substitutions.emplace(Key, Bound);
        }
    }
    else
        Bound = ResolveType(Owner, Id, nullptr);
    if (G.Open && !G.ParamOwner)
    {
        const auto& E = Owner.Types[Id];
        if (E.Kind == TypeKind::Apply && E.Children.size() == 2 &&
            Owner.Types[E.Children[1]].Kind == TypeKind::TypeParam)
            G.ParamOwner = DeclarationType(Owner, Owner.Types[E.Children[1]].Name);
    }
    G.Environment = Environment;
    G.Expected = Bound;
    G.ArrayApplication = nullptr;
    G.InstanceShape = nullptr;
    G.AcceptedInstance = nullptr;
    G.Scalars = Bound->Kind == TypeKind::Primitive || Bound->Kind == TypeKind::Dynamic
                    ? Codegen::PrimitiveRange(Bound->Name)
                    : Codegen::BoxedTypeRange{};
    return Bound;
}

const TypeDescriptor* Vm::ResolveType(const Module& Owner, TypeId Id, const TypeDescriptor* Environment)
{
    const auto& E = Owner.Types.at(Id);
    if (E.Kind == TypeKind::DeclRef)
        return DeclarationType(Owner, E.Name);
    if (E.Kind == TypeKind::TypeParam)
    {
        auto* Base = DeclarationType(Owner, E.Name);
        auto* Projected = Environment ? ProjectType(*Environment, *Base) : nullptr;
        if (!Projected || Projected->Kind != TypeKind::Apply)
            return InternDescriptor({TypeKind::Dynamic, "dynamic"});
        return Projected->Children.at(1u + E.Parameter);
    }
    TypeDescriptor T{E.Kind, E.Name};
    for (auto Child : E.Children)
        T.Children.push_back(BindType(Owner, Child, Environment));
    return InternDescriptor(std::move(T));
}

// 将具体实参类型（Actual）沿类继承链或接口实现列表投影到目标基类型（Base），用于泛型实参提取与子类型检查。
const TypeDescriptor* Vm::ProjectType(const TypeDescriptor& Actual, const TypeDescriptor& Base)
{
    if (&Actual.Base() == &Base)
        return &Actual;
    const auto& Origin = Actual.Base();
    auto* Owner = Origin.Owner;
    const Feather::ClassLayout* C = nullptr;
    if (Origin.Native)
    {
        auto It = NativeDeclarations.find(Origin.Native);
        if (It == NativeDeclarations.end())
            return nullptr;
        Owner = It->second.first;
        C = &Owner->Classes[It->second.second];
    }
    else if (Origin.ClassIndex != UINT32_MAX)
    {
        C = &Owner->Classes.at(Origin.ClassIndex);
    }
    if (!C)
        return nullptr;
    // BaseContracts 已包含传递闭包且完成替换的父类与接口契约列表。
    for (auto Id : C->BaseContracts)
    {
        const auto& E = Owner->Types.at(Id);
        const auto& Root = E.Kind == TypeKind::Apply ? Owner->Types.at(E.Children[0]) : E;
        if (DeclarationType(*Owner, Root.Name) == &Base)
            return BindType(*Owner, Id, &Actual);
    }
    return nullptr;
}

const TypeDescriptor* Vm::TypeOfInstance(const Value& Input) const
{
    if (Input.IsScriptObject())
        return Input.AsScriptObject()->GetTypeDescriptor();
    if (Input.GetType() != ValueType::Object)
        return nullptr;
    return NativeInstanceEnvironment(*Input.AsNativeObject());
}

const TypeDescriptor* Vm::NativeInstanceEnvironment(const NativeObject& Input) const
{
    auto It = NativeInstanceTypes.find(&Input);
    return It == NativeInstanceTypes.end() || It->second.first.expired() ? nullptr : It->second.second;
}

const TypeDescriptor* Vm::NativeMemberType(const TypeDescriptor& Environment, std::string_view Member)
{
    NativeMemberKeyView Key{&Environment, Member};
    if (auto Cached = NativeMemberTypeCache.find(Key); Cached != NativeMemberTypeCache.end())
        return Cached->second;
    auto It = NativeDeclarations.find(Environment.Base().Native);
    if (It == NativeDeclarations.end())
        return nullptr;
    const auto& [Owner, Index] = It->second;
    auto& Contracts = Owner->Classes.at(Index).MemberContracts;
    auto Found = Contracts.find(Member);
    const TypeDescriptor* Result = Found == Contracts.end() ? nullptr : BindType(*Owner, Found->second, &Environment);
    NativeMemberTypeCache.emplace(NativeMemberKey{&Environment, std::string(Member)}, Result);
    return Result;
}

// 类型守卫快路径校验：依次利用标量范围、脚本实例证明缓存与宿主可调用签名缓存，未命中时再回退到 Vm::Accepts。
bool MatchesGuard(Codegen::TypeGuard& G, VmValue Value, const TypeDescriptor* Environment)
{
    if (Value.IsRaised())
        return false;
    auto* Expected = G.Expected;
    if (!Expected || (G.Open && Environment != G.Environment))
        Expected = G.Machine->BindType(*G.Owner, G.Id, Environment);
    if (G.Scalars.Contains(Value))
        return true;
    auto* Instance = Value.IsScriptObject() ? Value.AsScriptObject()->GetTypeDescriptor() : nullptr;
    if (Instance)
    {
        if (Instance == Expected || Instance == G.AcceptedInstance)
            return true;
        if (G.Bindings->InstanceProofs.contains({Expected, Instance}))
        {
            G.AcceptedInstance = Instance;
            return true;
        }
    }
    if (Value.IsNativeObject())
    {
        auto* Box = Value.NativeBox();
        if (Box->VerifiedSignature == Expected)
            return true;
        // 其他宿主类型查询可能回调用户代码，需留给具象 VM 栈帧执行。
        if (Expected->Kind != TypeKind::FunctionSignature ||
            !(CallablePrototype(Box->Object.get()) || dynamic_cast<TypedNativeCallable*>(Box->Object.get()) ||
              dynamic_cast<ScriptMemberInvoker*>(Box->Object.get())))
            return false;
        if (!G.Machine->Accepts(*Expected, Vm::ExportValue(Value)))
            return false;
        Box->VerifiedSignature = Expected;
        return true;
    }
    if (!G.Machine->Accepts(*Expected, Vm::ExportValue(Value)))
        return false;
    if (G.Expected == Expected)
    {
        if (Value.IsNull())
            G.Scalars = Codegen::PrimitiveRange("null");
        else if (Instance)
        {
            G.Bindings->InstanceProofs.emplace(Expected, Instance);
            G.AcceptedInstance = Instance;
        }
    }
    return true;
}

// 完整运行时 `is` 判断：严格遵守 `null` 仅匹配 `null` 类型的语义，不触发 GC 也不回退解释器。
std::uint32_t MatchesIsType(Codegen::TypeGuard& G, VmValue Value, const TypeDescriptor* Environment)
{
    if (Value.IsRaised())
        return UINT32_MAX;
    auto* Expected = G.Expected;
    if (!Expected || (G.Open && Environment != G.Environment))
        Expected = G.Machine->BindType(*G.Owner, G.Id, Environment);
    if (Value.IsNull())
        return Expected->Name == "null" ? 1u : 0u;
    auto* Instance = Value.IsScriptObject() ? Value.AsScriptObject()->GetTypeDescriptor() : nullptr;
    if (Instance)
    {
        if (Instance == Expected || Instance == G.AcceptedInstance)
            return 1u;
        if (G.Bindings->InstanceProofs.contains({Expected, Instance}))
        {
            G.AcceptedInstance = Instance;
            return 1u;
        }
    }
    if (Value.IsNativeObject() && Value.NativeBox()->VerifiedSignature == Expected)
        return 1u;
    if (!G.Machine->Accepts(*Expected, Vm::ExportValue(Value)))
        return 0u;
    if (G.Expected == Expected && Instance)
    {
        G.Bindings->InstanceProofs.emplace(Expected, Instance);
        G.AcceptedInstance = Instance;
    }
    return 1u;
}

// 权威运行时类型验收：依次处理脚本类、泛型实例化（Apply）、函数签名（含默认参数尾缀兼容）、原生类及模块声明回退。
bool Vm::Accepts(const TypeDescriptor& Type, const Value& Input)
{
    // 已绑定的脚本类可为空；精确匹配时无需拼装文本或二次查模块导入表。
    if (Type.ClassIndex != UINT32_MAX)
    {
        if (Input.GetType() == ValueType::Null)
            return true;
        if (Input.IsScriptObject())
        {
            auto* Actual = Input.AsScriptObject()->GetTypeDescriptor();
            if (Actual && &Actual->Base() == &Type)
                return true;
        }
    }
    if (Type.Kind == TypeKind::Apply)
    {
        if (Input.GetType() == ValueType::Null)
            return Accepts(Type.Base(), Input);
        const auto* Actual = TypeOfInstance(Input);
        return Actual == &Type || (Actual && ProjectType(*Actual, Type.Base()) == &Type);
    }
    if (Type.Kind == TypeKind::FunctionSignature)
    {
        if (Input.GetType() == ValueType::Null)
            return true;
        if (Input.GetType() != ValueType::Object)
            return false;
        if (auto* Host = dynamic_cast<const TypedNativeCallable*>(Input.AsObject()))
            return Host->Matches(Type);
        auto* Fn = CallablePrototype(Input.AsObject());
        auto* Member = Fn ? nullptr : dynamic_cast<const ScriptMemberInvoker*>(Input.AsObject());
        const auto* Prototype = Fn ? &Fn->GetBody() : Member ? &Member->Signature() : nullptr;
        if (Member && Member->Owner->Classes[Member->Index].Interface)
        {
            const auto& Class = Member->Owner->Classes[Member->Index];
            auto* Signature = BindType(*Member->Owner, Class.MemberContracts.at(Member->Name));
            return Prototype->RestType.empty() && Type.Children.size() == Signature->Children.size() + 1 &&
                   Type.Children.front() == DeclarationType(*Member->Owner, Class.Name) &&
                   std::equal(Signature->Children.begin(), Signature->Children.end(), Type.Children.begin() + 1);
        }
        if (Prototype && Prototype->DeclaredType && Prototype->RestType.empty())
        {
            const auto* Closure = ClosureObject::FromObject(Input.AsObject());
            const auto& Body = *Prototype;
            const auto& Owner = Fn ? *Fn->GetOwner() : *Member->Owner;
            const auto* Actual = BindType(Owner, *Body.DeclaredType, Closure ? Closure->Environment : nullptr);
            if (Actual == &Type)
                return true;
            if (!Body.CaptureCount || Body.Defaults.empty() || !Body.Defaults.back() ||
                Type.Children.size() > Actual->Children.size() || Type.Children.back() != Actual->Children.back())
                return false;
            const auto Count = Type.Children.size() - 1;
            for (size_t I = 0; I < Count; ++I)
            {
                auto* Expected = Type.Children[I];
                if (Expected->Kind == TypeKind::Qualified && Expected->Name == "?")
                {
                    if (!Body.Defaults[I])
                        return false;
                    Expected = Expected->Children.front();
                }
                if (Expected != Actual->Children[I])
                    return false;
            }
            return std::all_of(Body.Defaults.begin() + Count, Body.Defaults.end(),
                               [](const auto& D) { return D.has_value(); });
        }
    }
    if (Type.Native)
    {
        if (Input.GetType() == ValueType::Null)
            return true;
        auto* Instance = Input.GetType() == ValueType::Object && !Input.IsScriptObject()
                             ? Input.AsNativeObject()->GetInstanceClass()
                             : nullptr;
        return Instance && Instance->IsA(Type.Native->GetId());
    }
    auto* Owner = Type.Owner ? Type.Owner : Program.get();
    if (Type.Children.empty())
        return Owner->Accepts(Type.Name, Input, true);
    return Owner->Accepts(Type.Text(), Input, true);
}

} // namespace Feather
