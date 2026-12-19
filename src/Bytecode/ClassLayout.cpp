// 类继承体系绑定：校验单继承与接口实现、计算字段存储布局、构建虚方法表并解析成员引用。
#include "Verifier.h"
#include "../TypeParameters.hpp"
#include <algorithm>
#include <set>
#include <ranges>

namespace Feather::Bytecode
{
namespace
{
[[noreturn]] void Invalid(const std::string& Reason)
{
    throw std::invalid_argument(Reason);
}

Visibility Access(const ClassLayout& C, const std::string& Name)
{
    auto I = C.Access.find(Name);
    return I == C.Access.end() ? Visibility::Public : I->second.Level;
}

// 判断两个类型名是否指向同一声明（支持跨模块导入类/枚举及原生模块类型身份比对）。
bool SameDecl(const Module& M, std::string_view A, std::string_view B)
{
    if (A == B)
        return true;
    auto FindClass = [&](std::string_view Name) -> const ClassLayout*
    {
        for (const auto& C : M.Classes)
            if (C.Name == Name)
                return &C;
        return nullptr;
    };
    if (auto *L = FindClass(A), *R = FindClass(B); L && R)
    {
        if (L->NativeModule || R->NativeModule)
            return L->NativeModule == R->NativeModule && L->DefinitionName == R->DefinitionName;
        return !L->DefinitionPath.empty() && L->DefinitionPath == R->DefinitionPath &&
               L->DefinitionName == R->DefinitionName && L->DefinitionFingerprint == R->DefinitionFingerprint;
    }
    auto FindEnum = [&](std::string_view Name) -> const EnumLayout*
    {
        for (const auto& E : M.Enums)
            if (E.Name == Name)
                return &E;
        return nullptr;
    };
    if (auto *L = FindEnum(A), *R = FindEnum(B); L && R)
        return !L->DefinitionPath.empty() && L->DefinitionPath == R->DefinitionPath &&
               L->DefinitionName == R->DefinitionName;
    return false;
}

// 在派生类环境（含基类泛型投影）下比对覆写/继承成员的类型契约是否与基类一致。
bool SameContract(const Module& M, const ClassLayout& C, const ClassLayout& Base, TypeId Actual, TypeId Required)
{
    const TypeExpression* Projection = nullptr;
    for (auto Id : C.BaseContracts)
    {
        const auto& E = M.Types.at(Id);
        if (E.Kind == TypeKind::Apply && SameDecl(M, M.Types.at(E.Children.front()).Name, Base.Name))
            Projection = &E;
    }
    auto Equal = [&](auto&& Self, TypeId A, TypeId B) -> bool
    {
        const auto& L = M.Types.at(A);
        const auto& R = M.Types.at(B);
        if (R.Kind == TypeKind::TypeParam && R.Name == Base.Name)
            return Projection ? Self(Self, A, Projection->Children.at(1u + R.Parameter)) : L.Kind == TypeKind::Dynamic;
        if (!Projection && A == B)
            return true;
        if (L.Kind != R.Kind || L.Parameter != R.Parameter || L.Children.size() != R.Children.size())
            return false;
        if (L.Kind == TypeKind::DeclRef ? !SameDecl(M, L.Name, R.Name) : L.Name != R.Name)
            return false;
        for (size_t I = 0; I < L.Children.size(); ++I)
            if (!Self(Self, L.Children[I], R.Children[I]))
                return false;
        return true;
    };
    return Equal(Equal, Actual, Required);
}

// 校验派生类方法与基类/接口方法在契约、默认参数及可变参数类型上完全匹配。
bool SameMethod(const Module& M, const ClassLayout& C, const ClassLayout& Base, const std::string& Name)
{
    auto It = C.MemberContracts.find(Name), Parent = Base.MemberContracts.find(Name);
    if (It == C.MemberContracts.end() || Parent == Base.MemberContracts.end() ||
        !SameContract(M, C, Base, It->second, Parent->second))
        return false;
    FunctionPrototype Left, Right;
    const auto& L = MethodPrototype(M, C, Name, Left);
    const auto& R = MethodPrototype(M, Base, Name, Right);
    if (L.Defaults.size() != R.Defaults.size() || L.RestType != R.RestType)
        return false;
    for (size_t I = 0; I < L.Defaults.size(); ++I)
    {
        if (L.Defaults[I].has_value() != R.Defaults[I].has_value() ||
            (L.Defaults[I] && !L.Defaults[I]->Equals(*R.Defaults[I])))
            return false;
    }
    return true;
}
} // namespace

// 按父类优先顺序绑定模块内所有类与接口的字段槽位、虚表、接口映射表及成员引用位置。
BoundLayouts BindLayouts(const Module& M)
{
    BoundLayouts Result;
    Result.Classes.resize(M.Classes.size());
    std::map<std::string_view, unsigned> Names;
    // 第二阶段：为每个具体类构建所实现接口的虚表槽位重定向映射。
    for (unsigned I = 0; I < M.Classes.size(); ++I)
        Names.emplace(M.Classes[I].Name, I);
    // 第一阶段：收集根类与直接继承树，按拓扑顺序展开并校验是否存在循环继承。
    std::vector<std::vector<unsigned>> Children(M.Classes.size());
    std::vector<unsigned> Order;
    // 第二阶段：为每个具体类构建所实现接口的虚表槽位重定向映射。
    for (unsigned I = 0; I < M.Classes.size(); ++I)
    {
        const auto& C = M.Classes[I];
        if (C.DirectParent.empty())
            Order.push_back(I);
        else
        {
            auto P = Names.find(C.DirectParent);
            if (P == Names.end() || C.Interface || M.Classes[P->second].Interface ||
                (!C.PartialImport && M.Classes[P->second].PartialImport) ||
                C.NativeModule != M.Classes[P->second].NativeModule)
                Invalid("invalid direct parent of " + C.Name);
            Children[P->second].push_back(I);
        }
    }
    size_t TotalSlots = 0;
    for (size_t Next = 0; Next < Order.size(); ++Next)
    {
        auto I = Order[Next];
        Order.insert(Order.end(), Children[I].begin(), Children[I].end());
        const auto& C = M.Classes[I];
        auto& Layout = Result.Classes[I];
        const ClassLayout* Parent = nullptr;
        if (!C.DirectParent.empty())
        {
            auto P = Names.at(C.DirectParent);
            Parent = &M.Classes[P];
            TotalSlots += Result.Classes[P].Targets.size() + Result.Classes[P].FieldSlots.size();
            if (TotalSlots > (2u << 20))
                Invalid("inherited layout size limit exceeded");
            Layout.DependsOnType = Result.Classes[P].DependsOnType;
            Layout.Locations = Result.Classes[P].Locations;
            Layout.TracedOffsets = Result.Classes[P].TracedOffsets;
            Layout.StorageBytes = Result.Classes[P].StorageBytes;
            Layout.FieldSlots = Result.Classes[P].FieldSlots;
            Layout.MethodSlots = Result.Classes[P].MethodSlots;
            Layout.Targets = Result.Classes[P].Targets;
        }
        if (C.InheritedFields != (Parent ? Parent->Fields.size() : 0) || C.InheritedFields > C.Fields.size())
            Invalid("invalid field prefix for " + C.Name);
        for (unsigned F = 0; F < C.InheritedFields; ++F)
        {
            const auto& Field = C.Fields[F];
            if (Field.Name != Parent->Fields[F].Name || !SameDecl(M, Field.Type, Parent->Fields[F].Type) ||
                !SameContract(M, C, *Parent, Field.Contract, Parent->Fields[F].Contract))
                Invalid("invalid inherited field " + C.Name + "." + Field.Name);
        }
        TotalSlots += C.Fields.size() - C.InheritedFields;
        if (TotalSlots > (2u << 20))
            Invalid("class layout size limit exceeded");
        for (unsigned F = C.InheritedFields; F < C.Fields.size(); ++F)
        {
            Layout.FieldSlots.emplace(C.Fields[F].Name, F);
            const auto& Contract = M.Types.at(C.Fields[F].Contract);
            auto Kind = Contract.Kind == TypeKind::Primitive ? PrimitiveStorage(Contract.Name) : StorageKind::Boxed;
            Layout.Append(Contract.Kind == TypeKind::TypeParam ? StorageKind::Runtime : Kind);
        }
        for (auto Id : C.BaseContracts)
        {
            const auto& E = M.Types[Id];
            auto& Super = E.Kind == TypeKind::Apply ? M.Types[E.Children.front()].Name : E.Name;
            if (std::ranges::find(C.Supertypes, Super) == C.Supertypes.end())
                Invalid("invalid type projection for " + C.Name);
        }
        for (const auto& Base : C.Supertypes)
        {
            auto It = Names.find(Base);
            if (It != Names.end() && !M.Classes[It->second].Interface && !C.NativeModule &&
                (!Parent ||
                 (Base != Parent->Name && std::ranges::find(Parent->Supertypes, Base) == Parent->Supertypes.end())))
                Invalid("invalid class ancestry for " + C.Name);
        }
        std::set<std::string_view> Declared;
        for (const auto& D : C.DeclaredMethods)
        {
            if (!Declared.insert(D.Name).second)
                Invalid("duplicate method declaration " + D.Name);
            if (C.PartialImport)
            {
                auto [Slot, Added] = Layout.MethodSlots.emplace(D.Name, static_cast<unsigned>(Layout.Targets.size()));
                if (D.Override == Added)
                    Invalid("invalid imported virtual slot " + D.Name);
                if (Added)
                {
                    if (++TotalSlots > (2u << 20))
                        Invalid("class layout size limit exceeded");
                    Layout.Targets.push_back(UINT32_MAX);
                }
                continue;
            }
            if ((D.Name == "#ctor" && C.Constructor) || C.StaticMethods.contains(D.Name) ||
                (C.Methods.contains(D.Name) && Access(C, D.Name) == Visibility::Private) || C.NativeModule)
            {
                if (D.Override || Layout.MethodSlots.contains(D.Name))
                    Invalid("invalid direct method override " + D.Name);
                continue;
            }
            if (!C.Interface && !C.Methods.contains(D.Name))
                Invalid("invalid virtual declaration " + C.Name + "." + D.Name);
            auto [Slot, Added] = Layout.MethodSlots.emplace(D.Name, static_cast<unsigned>(Layout.Targets.size()));
            if (D.Override == Added ||
                (!Added && (Access(C, D.Name) > Access(*Parent, D.Name) || !SameMethod(M, C, *Parent, D.Name))))
                Invalid("invalid override " + C.Name + "." + D.Name);
            auto Target = C.Interface ? UINT32_MAX : C.Methods.at(D.Name);
            FunctionPrototype Declaration;
            const auto& Reference = MethodPrototype(M, C, D.Name, Declaration);
            const auto Member = C.MemberContracts.find(D.Name);
            if (Member == C.MemberContracts.end())
                Invalid("missing method signature " + C.Name + "." + D.Name);
            const auto& Signature = M.Types.at(Member->second);
            if (Signature.Kind != TypeKind::FunctionSignature || Reference.ParameterTypes.empty() ||
                Reference.ParameterTypes.front() != C.Name ||
                Reference.ParameterTypes.size() != Signature.Children.size())
                Invalid("inconsistent method parameters " + C.Name + "." + D.Name);
            for (size_t J = 1; J < Reference.ParameterTypes.size(); ++J)
            {
                const auto& P = Reference.ParameterTypes[J];
                auto Expected = EraseType(M.TypeName(Signature.Children[J - 1]), TypeParametersOf(M, C.Name));
                if ((P.empty() ? "dynamic" : P) != Expected)
                    Invalid("inconsistent method parameter " + C.Name + "." + D.Name);
            }
            if (!C.Interface)
            {
                const auto& Body = *M.Constants.at(Target).Function;
                if (Body.DeclaredType)
                {
                    if (*Body.DeclaredType >= M.Types.size())
                        Invalid("invalid method signature");
                    const auto& BodyType = M.Types[*Body.DeclaredType];
                    if (BodyType.Children.empty() ||
                        !std::ranges::equal(BodyType.Children | std::views::drop(1), Signature.Children))
                        Invalid("inconsistent declared method signature " + C.Name + "." + D.Name);
                }
            }
            if (Added && ++TotalSlots > (2u << 20))
                Invalid("class layout size limit exceeded");
            if (Added)
                Layout.Targets.push_back(Target);
            else
                Layout.Targets[Slot->second] = Target;
        }
        if (!C.NativeModule)
            for (auto& [Name, Target] : C.MethodReferences)
            {
                if (Access(C, Name) != Visibility::Private && !Layout.MethodSlots.contains(Name))
                    Invalid("missing virtual declaration " + C.Name + "." + Name);
                FunctionPrototype Declaration;
                const auto& Method = MethodPrototype(M, C, Name, Declaration);
                const auto& Wrapper = *M.Constants.at(Target).Function;
                if (M.Constants[Target].Type != Constant::Kind::Function ||
                    Method.ParameterTypes != Wrapper.ParameterTypes || Method.ReturnType != Wrapper.ReturnType ||
                    Method.RestType != Wrapper.RestType)
                    Invalid("inconsistent method reference " + C.Name + "." + Name);
            }
        if (Parent && !C.NativeModule)
        {
            for (auto& [Name, Slot] : Result.Classes[Names.at(C.DirectParent)].MethodSlots)
            {
                if (!Declared.contains(Name) && C.ImportAlias.empty() &&
                    (!C.Methods.contains(Name) || C.Methods.at(Name) != Layout.Targets[Slot]))
                    Invalid("inconsistent inherited method " + C.Name + "." + Name);
            }
        }
        // 导入类的虚表目标存储的是当前模块实例常量槽位中的索引。
        if (!C.Interface && !C.ImportAlias.empty())
            for (auto& [Name, Slot] : Layout.MethodSlots)
            {
                if (!C.Methods.contains(Name))
                {
                    if (C.PartialImport)
                        continue;
                    Invalid("missing imported method " + Name);
                }
                Layout.Targets[Slot] = C.Methods.at(Name);
            }
    }
    if (Order.size() != M.Classes.size())
        Invalid("cyclic direct parent");
    // 第二阶段：为每个具体类构建所实现接口的虚表槽位重定向映射。
    for (unsigned I = 0; I < M.Classes.size(); ++I)
    {
        const auto& C = M.Classes[I];
        if (C.NativeModule || C.Interface)
            continue;
        auto& Layout = Result.Classes[I];
        for (auto& Super : C.Supertypes)
        {
            auto S = Names.find(Super);
            if (S == Names.end() || !M.Classes[S->second].Interface)
                continue;
            const auto& Interface = Result.Classes[S->second];
            if (!C.PartialImport && M.Classes[S->second].PartialImport)
                Invalid("incomplete interface of " + C.Name);
            auto& Mapping = Layout.Interfaces[S->second];
            TotalSlots += Interface.Targets.size();
            if (TotalSlots > (2u << 20))
                Invalid("interface layout size limit exceeded");
            Mapping.resize(Interface.Targets.size());
            for (const auto& [Name, Slot] : Interface.MethodSlots)
            {
                if (!Layout.MethodSlots.contains(Name) || Access(C, Name) != Visibility::Public ||
                    (!C.PartialImport && !SameMethod(M, C, M.Classes[S->second], Name)))
                    Invalid("invalid interface method " + C.Name + "." + Name);
                Mapping[Slot] = Layout.MethodSlots.at(Name);
            }
        }
    }
    // 第三阶段：解析模块字段引用与虚方法引用，并对闭合泛型应用按需计算特化字段存储布局。
    std::map<TypeId, FieldStorageLayout> Applications;
    for (const auto* Refs : {&M.FieldRefs, &M.MethodRefs})
    {
        if (Refs->size() > 65536)
            Invalid("too many member references");
        for (const auto& R : *Refs)
        {
            if (R.Owner >= M.Classes.size() || M.Classes[R.Owner].NativeModule)
                Invalid("invalid member reference owner");
            if (Refs == &M.FieldRefs)
            {
                const auto& Slots = Result.Classes[R.Owner].FieldSlots;
                auto It = Slots.find(R.Name);
                if (It == Slots.end() || M.Classes[R.Owner].Interface)
                    Invalid("invalid field reference " + R.Name);
                const FieldStorageLayout* Storage = &Result.Classes[R.Owner];
                if (R.Application)
                {
                    const auto& App = M.Types.at(*R.Application);
                    const auto& C = M.Classes[R.Owner];
                    if (App.Kind != TypeKind::Apply || M.Types.at(App.Children.front()).Name != C.Name ||
                        !M.IsClosedType(*R.Application))
                        Invalid("invalid field application");
                    auto [Entry, New] = Applications.try_emplace(*R.Application);
                    if (New)
                    {
                        TotalSlots += C.Fields.size();
                        if (TotalSlots > (2u << 20))
                            Invalid("specialized layout size limit exceeded");
                        for (const auto& F : C.Fields)
                        {
                            auto Id = F.Contract;
                            const auto& E = M.Types.at(Id);
                            if (E.Kind == TypeKind::TypeParam)
                            {
                                if (E.Name != C.Name)
                                    Invalid("invalid field parameter owner");
                                Id = App.Children.at(1u + E.Parameter);
                            }
                            const auto& Bound = M.Types.at(Id);
                            Entry->second.Append(Bound.Kind == TypeKind::Primitive ? PrimitiveStorage(Bound.Name)
                                                                                   : StorageKind::Boxed);
                        }
                    }
                    Storage = &Entry->second;
                }
                Result.FieldLocations.push_back(Storage->Locations.at(It->second));
                Result.FieldSlots.push_back(It->second);
            }
            else
            {
                if (R.Application)
                    Invalid("unexpected virtual reference application");
                const auto& Slots = Result.Classes[R.Owner].MethodSlots;
                if (!Slots.contains(R.Name))
                    Invalid("invalid virtual reference " + R.Name);
                Result.MethodSlots.push_back(Slots.at(R.Name));
            }
        }
    }
    return Result;
}
} // namespace Feather::Bytecode
