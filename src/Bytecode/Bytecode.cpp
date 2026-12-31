// 字节码模块（Module）核心实现：常量池、类型表达式驻留与运行时类型检查、模块冻结验证及指令构建器。
#include "../FunctionType.hpp"
#include "../TypeParameters.hpp"
#include "../Vm/Internal.h"
#ifdef FEATHER_ENABLE_FFI
#include "../ForeignAbi.hpp"
#endif
#ifdef FEATHER_ENABLE_FFI
#include "../ForeignRuntime.h"
#endif
#include <Feather/NativeClass.h>
#include <Feather/ByteBuffer.h>
#include <Feather/Runtime.h>
#include <Feather/Utf8.hpp>
#include "Instruction.h"
#include "Verifier.h"
#include "../Codegen/CodegenHooks.h"

#include <algorithm>
#include <unordered_set>
#include <bit>
#include <limits>
#include <set>
#include <utility>

namespace Feather
{
namespace
{
constexpr std::size_t MaxConstants = 65'536;

[[noreturn]] void Invalid(const char* Message)
{
    throw std::invalid_argument(Message);
}

} // namespace

bool FunctionPrototype::NeedsParameterCheck() const
{
    return (!RestType.empty() && PrimitiveTypeMask(RestType) != UINT8_MAX) ||
           std::ranges::any_of(ParameterTypes, [](const auto& Type) { return PrimitiveTypeMask(Type) != UINT8_MAX; });
}

Constant Constant::Number(double Input)
{
    Constant Result{Kind::Number};
    Result.Numeric = Input;
    return Result;
}

Constant Constant::Byte(double Input)
{
    Constant Result{Kind::Byte};
    Result.ByteValue = Value::Byte(Input).AsByte();
    return Result;
}

Constant Constant::String(std::string Input)
{
    Constant Result{Kind::String};
    Result.Text = std::move(Input);
    return Result;
}

Constant Constant::FunctionRef(std::shared_ptr<FunctionPrototype> Input)
{
    Constant Result{Kind::Function};
    Result.Function = std::move(Input);
    return Result;
}

FunctionPrototype& Constant::EditFunction()
{
    if (!Function)
        throw std::logic_error("expected function prototype");
    auto Copy = std::make_shared<FunctionPrototype>(*Function);
    Function = Copy;
    return *Copy;
}

// 深拷贝当前模块并执行完整验证与布局绑定，生成不可变的可执行快照。
std::shared_ptr<const Module> Module::FreezeModule() const
{
    Module Snapshot = *this;
    Snapshot.Verified.clear();
    Snapshot.LinkedTypes.clear();
    Snapshot.LinkedEnums.clear();
    for (auto& Item : Snapshot.Constants)
        if (Item.Function)
            Item.Function = std::make_shared<const FunctionPrototype>(*Item.Function);
    Snapshot.Validate(&Snapshot);
    return std::make_shared<const Module>(std::move(Snapshot));
}

bool Module::IsClosedType(TypeId Id) const
{
    const auto& Type = Types.at(Id);
    return Type.Kind != TypeKind::TypeParam &&
           std::ranges::all_of(Type.Children, [&](TypeId Child) { return IsClosedType(Child); });
}

std::uint32_t Module::AddNumber(double Input)
{
    Constants.push_back(Constant::Number(Input));
    return static_cast<std::uint32_t>(Constants.size() - 1);
}

std::uint32_t Module::AddByte(double Input)
{
    Constants.push_back(Constant::Byte(Input));
    return static_cast<std::uint32_t>(Constants.size() - 1);
}

std::uint32_t Module::AddString(std::string Input)
{
    Constants.push_back(Constant::String(std::move(Input)));
    return static_cast<std::uint32_t>(Constants.size() - 1);
}

std::uint32_t Module::AddFunction(std::shared_ptr<FunctionPrototype> Input)
{
    Constants.push_back(Constant::FunctionRef(std::move(Input)));
    return static_cast<std::uint32_t>(Constants.size() - 1);
}

// 使用 64 位 FNV-1a 算法计算字节序列指纹，用于模块身份与跨模块导入校验。
std::uint64_t Module::Fingerprint(std::span<const std::uint8_t> Bytes)
{
    std::uint64_t Hash = 14'695'981'039'346'656'037ull;
    for (auto B : Bytes)
    {
        Hash ^= B;
        Hash *= 1'099'511'628'211ull;
    }
    return Hash;
}

bool Module::Accepts(std::string_view Type, const Value& Input) const
{
    if (Accepts(Type, Input, true))
        return true;
    if (ClassAliases.empty() || Type.find('.') == Type.npos)
        return false;
    auto Canonical = MapTypeNames(Type,
                                  [&](const auto& Part)
                                  {
                                      auto Alias = ClassAliases.find(Part);
                                      return Alias == ClassAliases.end() ? Part : Alias->second.first;
                                  });
    return Canonical != Type && Accepts(Canonical, Input, true);
}

// 运行时类型匹配：依次处理 FFI、基本类型、反射、枚举、函数签名、原生宿主类及脚本类继承链。
bool Module::Accepts(std::string_view Type, const Value& Input, bool ResolveImports) const
{
#ifdef FEATHER_ENABLE_FFI
    if (Foreign::IsCallback(Type))
    {
        return Foreign::MatchesCallback(Input, Type) || Accepts(Foreign::CallbackScript(Type), Input);
    }
    if (Type == "pointer")
    {
        return Foreign::IsPointer(Input);
    }
#endif
    if (auto Mask = PrimitiveTypeMask(Type))
    {
        return (Mask & TypeBit(Input.GetType())) != 0;
    }
    if (Type.starts_with("descriptor:") || Type.starts_with("reflection:"))
        return AcceptsReflectionType(Type, Input);
    if (Type == "Error")
    {
        return Input.GetType() == ValueType::Object && Input.GetObjectType() == ObjectType::Error;
    }
    if (Type == "Function")
    {
        return Input.GetType() == ValueType::Null ||
               (Input.GetType() == ValueType::Object && Input.GetObjectType() == ObjectType::Function);
    }
    for (const auto& E : Enums)
    {
        if (E.Name == Type)
        {
            const auto* Definition = &E;
            const Module* Owner = this;
            std::shared_ptr<const Module> Dependency;
            for (unsigned Depth = 0; ResolveImports && !Definition->ImportAlias.empty(); ++Depth)
            {
                auto It = Owner->LinkedEnums.find(Definition->Name);
                if (Depth >= 256 || It == Owner->LinkedEnums.end() || !(Dependency = It->second.first.lock()))
                {
                    return false;
                }
                Owner = Dependency.get();
                Definition = &Owner->Enums.at(It->second.second);
            }
            return Input.GetType() == ValueType::Number &&
                   std::ranges::any_of(Definition->Entries,
                                       [&](const auto& Entry) { return Entry.Value == Input.AsNumber(); });
        }
    }
    // 数组与类实例均携带类型描述符，普通开放对象（object）不携带描述符。
    if (Type == "object")
        return Input.GetType() == ValueType::Null ||
               (Input.IsScriptObject() && !Input.AsScriptObject()->GetTypeDescriptor());
    if (Type == "Array")
    {
        return Input.GetType() == ValueType::Null || (Input.IsScriptObject() && Input.AsScriptObject()->IsArray());
    }
    if (Type == "ByteBuffer")
    {
        return Input.GetType() == ValueType::Null || ByteBufferData(Input);
    }
    auto Identity = [](const Module* Owner, std::string_view Name,
                       bool Enum = false) -> std::pair<const Module*, std::string_view>
    {
        for (unsigned I = 0; I < 256; ++I)
        {
            const auto& Links = Enum ? Owner->LinkedEnums : Owner->LinkedTypes;
            auto It = Links.find(std::string(Name));
            if (It == Links.end())
            {
                return {Owner, Name};
            }
            auto Linked = It->second.first.lock();
            if (!Linked)
            {
                break;
            }
            Owner = Linked.get();
            Name = Enum ? Owner->Enums[It->second.second].Name : Owner->Classes[It->second.second].Name;
        }
        return {nullptr, {}};
    };
    if (Type.starts_with("("))
    {
        if (Input.GetType() == ValueType::Null)
            return true;
        if (Input.GetType() != ValueType::Object)
        {
            return false;
        }
        if (auto* Host = dynamic_cast<const TypedNativeCallable*>(Input.AsObject()))
        {
            auto* Machine = Host->SignatureVm();
            if (!Machine)
                return false;
            for (unsigned I = 0; I < Types.size(); ++I)
                if (Types[I].Kind == TypeKind::FunctionSignature && TypeName(static_cast<TypeId>(I)) == Type)
                    return Host->Matches(*Machine->BindType(*this, static_cast<TypeId>(I)));
            return false;
        }
        auto* Function = CallablePrototype(Input.AsObject());
        auto* Member = Function ? nullptr : dynamic_cast<const ScriptMemberInvoker*>(Input.AsObject());
        if (!Function && !Member)
            return false;
        const auto& Body = Function ? Function->GetBody() : Member->Signature();
        if (!Body.RestType.empty())
        {
            return false;
        }
        FunctionType Actual;
        for (auto P : Body.ParameterTypes)
        {
#ifdef FEATHER_ENABLE_FFI
            if (P.starts_with("ffi "))
            {
                P.erase(0, 4);
                if (Foreign::IsCallback(P))
                {
                    Actual.Parameters.push_back(P);
                    continue;
                }
                bool Ref = P.starts_with("byref ");
                auto* Abi = Foreign::Lookup(Ref ? P.substr(6) : P);
                if (!Abi)
                {
                    return false;
                }
                P = (Ref ? "byref " : "") + std::string(Abi->Script);
            }
#endif
            Actual.Parameters.push_back(std::move(P));
        }
        Actual.Result = Body.ReturnType;
        std::string RequiredSignature;
        if (Body.CaptureCount && !Body.Defaults.empty() && Body.Defaults.back())
        {
            auto Required = FunctionType::Parse(Type);
            auto Count = Required.Parameters.size();
            if (Count > Body.ParameterCount ||
                std::any_of(Body.Defaults.begin() + Count, Body.Defaults.end(), [](const auto& D) { return !D; }))
                return false;
            for (size_t I = 0; I < Count; ++I)
            {
                if (!Required.Parameters[I].ends_with('?'))
                    continue;
                if (!Body.Defaults[I])
                    return false;
                Required.Parameters[I].pop_back();
            }
            Actual.Parameters.resize(Count);
            RequiredSignature = Required.Text();
            Type = RequiredSignature;
        }
        auto ActualType = Actual.Text();
        const Module* Owner = Function ? Function->GetOwner().get() : Member->Owner.get();
        if (Owner == this && Type == ActualType)
        {
            return true;
        }
        std::string_view Remaining = ActualType;
        while (!Type.empty() && !Remaining.empty())
        {
            auto Expected = TakeTypeToken(Type), Found = TakeTypeToken(Remaining);
            bool ExpectedEnum = std::ranges::find(Enums, Expected, &EnumLayout::Name) != Enums.end();
            bool FoundEnum = std::ranges::find(Owner->Enums, Found, &EnumLayout::Name) != Owner->Enums.end();
            if (ExpectedEnum || FoundEnum)
            {
                if (!ExpectedEnum || !FoundEnum || Identity(this, Expected, true) != Identity(Owner, Found, true))
                {
                    return false;
                }
                continue;
            }
            const auto Class = [](const Module* M, std::string_view Name)
            {
                return std::find_if(M->Classes.begin(), M->Classes.end(),
                                    [&](const auto& C) { return C.Name == Name; });
            };
            auto Left = Class(this, Expected), Right = Class(Owner, Found);
            if (Left == Classes.end() || Right == Owner->Classes.end())
            {
                if (Left != Classes.end() || Right != Owner->Classes.end() || Expected != Found)
                {
                    return false;
                }
            }
            else if (Left->NativeModule || Right->NativeModule)
            {
                if (Left->NativeModule != Right->NativeModule || Left->DefinitionName != Right->DefinitionName)
                {
                    return false;
                }
            }
            else if (Identity(this, Expected) != Identity(Owner, Found))
            {
                return false;
            }
        }
        return Type.empty() && Remaining.empty();
    }
    if (Input.GetType() == ValueType::Null)
    {
        return std::any_of(Classes.begin(), Classes.end(), [&](const auto& C) { return C.Name == Type; });
    }
    if (!Input.IsScriptObject())
    {
        if (Input.GetType() != ValueType::Object)
        {
            return false;
        }
        if (Input.GetObjectType() != ObjectType::Host)
        {
            return false;
        }
        auto* Native = Input.AsNativeObject()->GetInstanceClass();
        if (!Native)
        {
            return false;
        }
        return std::any_of(
            Classes.begin(), Classes.end(), [&](const auto& C)
            { return C.Name == Type && C.NativeModule && Native->IsA({*C.NativeModule, C.DefinitionName}); });
    }
    const auto* ActualOwner = Input.AsScriptObject()->GetClassModule();
    if (!ActualOwner)
    {
        return false;
    }
    const auto& Actual = ActualOwner->Classes[Input.AsScriptObject()->GetClassIndex()];
    const auto Expected = Identity(this, Type);
    if (!Expected.first)
    {
        return false;
    }
    if (Identity(ActualOwner, Actual.Name) == Expected)
    {
        return true;
    }
    return std::any_of(Actual.Supertypes.begin(), Actual.Supertypes.end(),
                       [&](const auto& Name) { return Identity(ActualOwner, Name) == Expected; });
}

namespace
{
constexpr unsigned MaxTypeDepth = 64;
constexpr unsigned MaxTypeText = 65536;

std::string FormatType(const TypeExpression& T, const Module& M)
{
    if (T.Kind == TypeKind::TypeParam)
    {
        auto C = std::ranges::find(M.Classes, T.Name, &ClassLayout::Name);
        return C->Signature->Parameters.at(T.Parameter);
    }
    if (T.Children.empty())
        return T.Name;
    if (T.Kind == TypeKind::Qualified)
    {
        auto S = M.TypeName(T.Children.front());
        return T.Name == "?" ? S + "?" : T.Name + S;
    }
    bool Apply = T.Kind == TypeKind::Apply;
    std::string S = Apply ? M.TypeName(T.Children.front()) + "<" : "(";
    for (size_t I = Apply; I < T.Children.size() - !Apply; ++I)
    {
        if (I > size_t(Apply))
            S += ",";
        S += M.TypeName(T.Children[I]);
    }
    return Apply ? S + ">" : S + ")->" + M.TypeName(T.Children.back());
}
} // namespace

std::string Module::TypeName(TypeId Id) const
{
    return FormatType(Types.at(Id), *this);
}

TypeId Module::InternType(TypeExpression Type)
{
    auto It = std::ranges::find(Types, Type);
    if (It != Types.end())
        return static_cast<TypeId>(It - Types.begin());
    if (Types.size() >= MaxConstants)
        Invalid("too many type expressions");
    auto Id = static_cast<TypeId>(Types.size());
    Types.push_back(std::move(Type));
    return Id;
}

// 解析规范化类型文本并驻留到模块类型表，支持泛型应用、函数签名、修饰符与类作用域类型参数。
TypeId Module::AddType(std::string_view Text, std::string_view Scope)
{
    if (Text.size() > MaxTypeText)
        Invalid("type expression too long");
    auto C = std::ranges::find(Classes, Scope, &ClassLayout::Name);
    auto Parse = [&](auto&& Self, std::string_view S, unsigned Depth) -> TypeId
    {
        if (Depth > MaxTypeDepth)
            Invalid("type expression too deep");
        TypeExpression T{TypeKind::DeclRef, std::string(S)};
        auto Child = [&](std::string_view Part)
        {
            T.Children.push_back(Self(Self, Part, Depth + 1));
        };
        if (S.empty())
            Invalid("missing type expression");
        if (S == "dynamic")
            T = {TypeKind::Dynamic, "dynamic"};
        else if (S.starts_with("byref ") || S.starts_with("ffi ") || S.ends_with('?'))
        {
            T.Kind = TypeKind::Qualified;
            if (S.ends_with('?'))
            {
                T.Name = "?";
                Child(S.substr(0, S.size() - 1));
            }
            else
            {
                auto N = S.find(' ') + 1;
                T.Name = S.substr(0, N);
                Child(S.substr(N));
            }
        }
        else if (S.starts_with("("))
        {
            auto F = FunctionType::Parse(S);
            if (F.Result.empty() || F.Text() != S)
                Invalid("invalid function type expression");
            T = {TypeKind::FunctionSignature, {}};
            for (const auto& P : F.Parameters)
                Child(P);
            Child(F.Result);
        }
        else if (auto Open = S.find('<'); Open != S.npos)
        {
            if (!Open || !S.ends_with('>'))
                Invalid("invalid applied type");
            T = {TypeKind::Apply, {}};
            Child(S.substr(0, Open));
            auto List = "(" + std::string(S.substr(Open + 1, S.size() - Open - 2)) + ")->void";
            auto F = FunctionType::Parse(List);
            if (F.Parameters.empty() || F.Text() != List)
                Invalid("invalid type argument list");
            for (const auto& P : F.Parameters)
                Child(P);
        }
        else if (C != Classes.end() && C->Signature &&
                 std::ranges::find(C->Signature->Parameters, S) != C->Signature->Parameters.end())
        {
            auto Index = std::ranges::find(C->Signature->Parameters, S) - C->Signature->Parameters.begin();
            if (Index > UINT16_MAX)
                Invalid("too many type parameters");
            T = {TypeKind::TypeParam, C->Name, {}, static_cast<TypeId>(Index)};
        }
        else if (S == "number" || S == "bool" || S == "byte" || S == "string" || S == "null" || S == "void")
        {
            T.Kind = TypeKind::Primitive;
        }
        else if (auto Alias = ClassAliases.find(S); Alias != ClassAliases.end())
        {
            T.Name = Alias->second.first;
        }
        return InternType(std::move(T));
    };
    return Parse(Parse, Text, 1);
}

void Module::DeclareBinding(std::string Name, BindingKind Kind, std::uint32_t Target)
{
    if (Target == UINT32_MAX && Kind == BindingKind::Import)
        Target = 0;
    if (Target > UINT16_MAX || (Kind == BindingKind::Import && Target))
        Invalid("invalid declaration target");
    if (!Bindings.emplace(std::move(Name), DeclarationBinding{Kind, static_cast<TypeId>(Target)}).second)
        Invalid("duplicate declaration binding");
}

void Module::RequireWritable(std::string_view Name) const
{
    auto It = Bindings.find(Name);
    if (It != Bindings.end() && It->second.Kind == BindingKind::Def)
        throw std::invalid_argument("cannot assign to top-level def " + std::string(Name));
    if (It != Bindings.end() && It->second.Kind == BindingKind::Import)
        throw std::invalid_argument("cannot assign to import " + std::string(Name));
}

void Module::Validate() const
{
    Validate(nullptr);
}

// 全面校验模块结构（类型表、绑定、类/枚举、常量池），并在冻结时绑定类布局、验证所有函数并汇总堆写副作用。
void Module::Validate(Module* Snapshot) const
{
#if !FEATHER_ENABLE_INTERPRETER
    if (!BytecodeStripped)
        Invalid("interpreter is disabled; load a bytecode-free .fnc module");
#endif
    if (Types.size() > MaxConstants)
        Invalid("too many type expressions");
    std::vector<unsigned> Depths, Sizes;
    std::set<TypeExpression> Unique;
    for (const auto& T : Types)
    {
        ValidateUtf8(T.Name);
        if (T.Kind > TypeKind::Qualified || T.Children.size() > UINT16_MAX || !Unique.insert(T).second)
            Invalid("invalid or duplicate type expression");
        unsigned Depth = 1;
        size_t Size = T.Name.size() + T.Children.size() + 4;
        for (auto Id : T.Children)
        {
            if (Id >= Depths.size())
                Invalid("invalid recursive type index");
            Depth = std::max(Depth, 1 + Depths[Id]);
            Size += Sizes[Id];
            if (Size > MaxTypeText)
                Invalid("type expression too large");
        }
        if (Depth > MaxTypeDepth || Size > MaxTypeText)
            Invalid("type expression limit exceeded");
        Depths.push_back(Depth);
        Sizes.push_back(static_cast<unsigned>(Size));
        if ((T.Kind == TypeKind::Dynamic && T.Name != "dynamic") ||
            (T.Kind == TypeKind::Primitive &&
             (PrimitiveTypeMask(T.Name) == 0 || T.Name.empty() || T.Name == "dynamic")))
            Invalid("invalid primitive type expression");
        if (T.Kind == TypeKind::Apply)
        {
            if (!T.Name.empty() || T.Children.size() < 2 || Types[T.Children[0]].Kind != TypeKind::DeclRef)
                Invalid("invalid applied type expression");
            if (TypeParametersOf(*this, Types[T.Children[0]].Name).size() != T.Children.size() - 1)
                Invalid("type argument count mismatch");
        }
        else if (T.Kind == TypeKind::FunctionSignature)
        {
            if (!T.Name.empty() || T.Children.empty())
                Invalid("invalid signature expression");
        }
        else if (T.Kind == TypeKind::Qualified)
        {
            if (T.Children.size() != 1 || (T.Name != "byref " && T.Name != "ffi " && T.Name != "?"))
                Invalid("invalid type qualifier");
        }
        else if (!T.Children.empty() || T.Name.empty())
            Invalid("invalid type atom");
        if (T.Kind == TypeKind::TypeParam)
        {
            auto It = std::ranges::find(Classes, T.Name, &ClassLayout::Name);
            if (It == Classes.end() || !It->Signature || T.Parameter >= It->Signature->Parameters.size())
                Invalid("invalid type parameter");
        }
        else if (T.Parameter)
            Invalid("unexpected type parameter");
    }
    if (Bindings.size() > MaxConstants)
        Invalid("too many declaration bindings");
    for (const auto& [Name, Binding] : Bindings)
    {
        ValidateUtf8(Name);
        if (Name.empty() || Binding.Kind > BindingKind::Type)
            Invalid("invalid declaration binding");
        if (Binding.Kind == BindingKind::Def)
        {
            if (Binding.Target >= Constants.size() || Constants[Binding.Target].Type != Constant::Kind::Function ||
                !Constants[Binding.Target].Function || Constants[Binding.Target].Function->CaptureCount)
                Invalid("invalid def target");
        }
        else if (Binding.Kind == BindingKind::Import)
        {
            if (Binding.Target)
                Invalid("unexpected import target");
        }
        else if (Binding.Target >= Types.size())
            Invalid("invalid binding type");
    }
    const auto& Program = *this;
    const auto& Classes = Program.Classes;
    const auto& Constants = Program.Constants;
    if (Classes.size() > MaxConstants)
        Invalid("invalid class table");
    std::unordered_set<std::string> Names;
    if (Enums.size() > MaxConstants)
        Invalid("invalid enum table");
    for (const auto& E : Enums)
    {
        for (const auto* S : {&E.Name, &E.ImportAlias, &E.ImportName, &E.DefinitionPath, &E.DefinitionName})
            ValidateUtf8(*S);
        if (E.Name.empty() || !Names.insert(E.Name).second || E.ImportAlias.empty() != E.ImportName.empty() ||
            E.Entries.empty() || E.Entries.size() > MaxConstants)
            Invalid("invalid enum declaration");
        std::unordered_set<std::string> Members;
        for (const auto& Entry : E.Entries)
        {
            ValidateUtf8(Entry.Name);
            if (Entry.Name.empty() || !Members.insert(Entry.Name).second)
                Invalid("invalid enum member");
        }
    }
    for (const auto& Type : Classes)
    {
        for (const auto* Text :
             {&Type.Name, &Type.ImportAlias, &Type.ImportName, &Type.DefinitionPath, &Type.DefinitionName})
            ValidateUtf8(*Text);
        if (Type.MemberContracts.size() > MaxConstants || Type.BaseContracts.size() > MaxConstants)
            Invalid("oversized type declaration");
        for (const auto& [Name, Id] : Type.MemberContracts)
        {
            ValidateUtf8(Name);
            if (Name.empty() || Id >= Types.size())
                Invalid("invalid member contract");
        }
        for (auto Id : Type.BaseContracts)
        {
            if (Id >= Types.size() || (Types[Id].Kind != TypeKind::DeclRef && Types[Id].Kind != TypeKind::Apply))
                Invalid("invalid supertype reference");
        }
        for (const auto& F : Type.Fields)
            if (F.Contract >= Types.size())
                Invalid("invalid field type reference");
        ValidateUtf8(Type.DirectParent);
        if (Type.PartialImport && Type.ImportAlias.empty())
            Invalid("local class has a partial layout");
        if (Type.DeclaredMethods.size() > MaxConstants)
            Invalid("too many method declarations");
        for (const auto& D : Type.DeclaredMethods)
            ValidateUtf8(D.Name);
        for (const auto& Base : Type.Supertypes)
            ValidateUtf8(Base);
        if (FindBuiltinGeneric(Type.Name) || PrimitiveTypeMask(Type.Name) || !Names.insert(Type.Name).second ||
            Type.ImportName.empty() != Type.ImportAlias.empty())
            Invalid("invalid class declaration");
        if (Type.Fields.size() > MaxConstants || Type.Supertypes.size() > MaxConstants)
            Invalid("oversized class declaration");
        if (Type.Constructor &&
            (Type.Interface || *Type.Constructor >= Constants.size() ||
             (Constants[*Type.Constructor].Type != Constant::Kind::Function &&
              Constants[*Type.Constructor].Type != Constant::Kind::ImportedMethod) ||
             !Constants[*Type.Constructor].Function || Constants[*Type.Constructor].Function->CaptureCount ||
             !Constants[*Type.Constructor].Function->ParameterCount))
            Invalid("invalid constructor");
        for (const auto* Table : {&Type.Methods, &Type.StaticMethods, &Type.MethodReferences})
            for (const auto& [Name, Function] : *Table)
            {
                ValidateUtf8(Name);
                if (Function >= Constants.size() ||
                    (Constants[Function].Type != Constant::Kind::Function &&
                     Constants[Function].Type != Constant::Kind::ImportedMethod) ||
                    !Constants[Function].Function || Constants[Function].Function->CaptureCount)
                    Invalid("invalid method function");
            }
        std::unordered_set<std::string> Fields;
        for (const auto& F : Type.Fields)
        {
            ValidateUtf8(F.Name);
            ValidateUtf8(F.Type);
            if (F.Initializer > FieldDefault::EmptyArray || F.Type.empty() ||
                F.Default.GetType() == ValueType::Object || !Fields.insert(F.Name).second ||
                Type.Methods.contains(F.Name))
                Invalid("invalid field");
            // 导入枚举声明在运行时链接前已自带成员值表，此处跳过空数组初始化器之外的默认值检查。
            if (F.Initializer == FieldDefault::EmptyArray)
            {
                const auto& E = Types.at(F.Contract);
                const auto& Base = E.Kind == TypeKind::Apply ? Types.at(E.Children.front()) : E;
                if (Base.Kind != TypeKind::DeclRef || Base.Name != "Array" || F.Type != "Array" ||
                    F.Default.GetType() != ValueType::Null)
                    Invalid("invalid empty array field initializer");
                continue;
            }
            if (!(F.Initializer == FieldDefault::Implicit && F.Default.GetType() == ValueType::Null))
            {
                const auto& E = Types[F.Contract];
                const auto& Base = E.Kind == TypeKind::Apply ? Types[E.Children.front()] : E;
                if (Base.Kind != TypeKind::TypeParam &&
                    !Accepts(E.Kind == TypeKind::Apply ? Base.Name : TypeName(F.Contract), F.Default, false))
                    throw std::invalid_argument("invalid default for " + Type.Name + "." + F.Name);
            }
            if (!Accepts(F.Type, F.Default, false))
                throw std::invalid_argument("invalid default for " + Type.Name + "." + F.Name + ": expected " + F.Type);
        }
    }
    if (ClassAliases.size() > MaxConstants)
        Invalid("too many imported class aliases");
    for (const auto& [Name, Route] : ClassAliases)
    {
        auto Dot = Name.find('.');
        auto B = Bindings.find(Name.substr(0, Dot));
        if (Dot == Name.npos || B == Bindings.end() || B->second.Kind != BindingKind::Import || Names.contains(Name) ||
            std::ranges::none_of(Classes,
                                 [&](const auto& C) { return C.Name == Route.first && !C.ImportAlias.empty(); }))
            Invalid("invalid imported class alias");
    }
    if (ImportedFunctions.size() > MaxConstants)
        Invalid("too many imported functions");
    for (auto& R : ImportedFunctions)
    {
        auto B = Bindings.find(R.Alias);
        if (B == Bindings.end() || B->second.Kind != BindingKind::Import || R.Name >= Constants.size() ||
            Constants[R.Name].Type != Constant::Kind::String || R.Signature >= Types.size() ||
            Types[R.Signature].Kind != TypeKind::FunctionSignature ||
            R.Required >= Types[R.Signature].Children.size() || (R.Rest && *R.Rest >= Types.size()))
            Invalid("invalid imported function reference");
    }
    auto Layouts = Bytecode::BindLayouts(*this);
    if (Snapshot)
    {
        Snapshot->FunctionImports.assign(ImportedFunctions.size(), {});
        Snapshot->BoundClasses = std::move(Layouts.Classes);
        Snapshot->MethodSlots = std::move(Layouts.MethodSlots);
        Snapshot->FieldSlots = std::move(Layouts.FieldSlots);
        Snapshot->FieldLocations = std::move(Layouts.FieldLocations);
    }
    if (Constants.size() > MaxConstants)
        Invalid("too many constants");
    std::vector<std::shared_ptr<Bytecode::VerifiedFunction>> Functions(Snapshot ? Constants.size() : 0);
    bool NeedsBytecodeVerification = false;
    for (unsigned Id = 0; Id < Constants.size(); ++Id)
    {
        const auto& Item = Constants[Id];
        if (static_cast<unsigned>(Item.Type) > static_cast<unsigned>(Constant::Kind::ImportedMethod))
            Invalid("invalid constant kind");
        if (Item.Type == Constant::Kind::ImportedMethod &&
            (!Item.Function || !Item.Function->Code.empty() || Item.Function->CaptureCount ||
             Item.Function->Defaults.size() != Item.Function->ParameterCount ||
             Item.Function->ParameterTypes.size() != Item.Function->ParameterCount ||
             Item.Function->ReturnType.empty() || Item.Function->ProvenResult ||
             std::ranges::any_of(Item.Function->ParameterTypes, &std::string::empty)))
            Invalid("invalid imported method signature");
        if (Item.Type == Constant::Kind::String)
            ValidateUtf8(Item.Text);
        if (Item.Type == Constant::Kind::Function)
        {
            if (!Item.Function)
                Invalid("null function prototype");
            if (BytecodeStripped)
            {
                const auto& Fn = *Item.Function;
                if (!Fn.Code.empty() || !Fn.Handlers.empty() || Fn.OriginalInstructionCount < 1 ||
                    Fn.OriginalInstructionCount > 131072 || Fn.MaxRegisters > 65535 ||
                    Fn.ParameterCount > Fn.LocalCount || Fn.CaptureCount > Fn.LocalCount - Fn.ParameterCount ||
                    Fn.LocalCount > Fn.MaxRegisters || Fn.EntryClearEnd > Fn.MaxRegisters || Fn.VerifiedFlags > 3 ||
                    Fn.SiteMask > 0x3F || Fn.Defaults.size() != Fn.ParameterCount ||
                    Fn.ParameterTypes.size() != Fn.ParameterCount)
                    Invalid("invalid stripped function metadata");
                for (const auto& B : Fn.ExportBindings)
                {
                    if (B.Pc >= Fn.OriginalInstructionCount || B.AliasConst >= Constants.size() ||
                        Constants[B.AliasConst].Type != Constant::Kind::String || B.MemberConst >= Constants.size() ||
                        Constants[B.MemberConst].Type != Constant::Kind::String)
                        Invalid("invalid stripped export binding");
                }
                ValidateUtf8(Fn.DebugName);
                if (Fn.Locations.size() > Fn.OriginalInstructionCount)
                    Invalid("symbol location count exceeds code size");
                for (const auto& Var : Fn.LocalVariables)
                {
                    ValidateUtf8(Var.Name);
                    if (Var.Slot >= Fn.LocalCount || Var.StartPc > Var.EndPc ||
                        Var.EndPc > Fn.OriginalInstructionCount)
                        Invalid("invalid stripped local variable symbol");
                }
                if (Snapshot)
                {
                    auto VF = std::make_shared<Bytecode::VerifiedFunction>();
                    VF->EntryClearEnd = Fn.EntryClearEnd;
                    VF->WritesParameters = (Fn.VerifiedFlags & FunctionPrototype::VerifiedWritesParameters) != 0;
                    VF->ClearAfterCall = (Fn.VerifiedFlags & FunctionPrototype::VerifiedClearAfterCall) != 0;
                    VF->NativeEntries.assign(1, Bytecode::VerifiedFunction::FrameEntry);
                    Functions[Id] = std::move(VF);
                }
            }
            else
            {
#if FEATHER_ENABLE_INTERPRETER
                NeedsBytecodeVerification = true;
#else
                Invalid("interpreter is disabled; load a bytecode-free .fnc module");
#endif
            }
        }
    }
#if FEATHER_ENABLE_INTERPRETER
    if (NeedsBytecodeVerification)
    {
        const auto& Hooks = Codegen::GetCodegenHooks();
        if (!Hooks.VerifyModule)
            Invalid("bytecode verifier is not loaded");
        Hooks.VerifyModule(Program, Snapshot, Functions);
    }
#else
    (void)NeedsBytecodeVerification;
#endif
    if (!Snapshot)
        return;
    for (unsigned Id = 0; Id < Functions.size(); ++Id)
        if (Functions[Id])
            Snapshot->Verified.emplace(Constants[Id].Function.get(), std::move(Functions[Id]));
}

std::size_t Builder::ABC(Op CodeOp, std::uint16_t A, std::uint16_t B, std::uint16_t C, std::uint8_t Flags)
{
    if (Bytecode::Describe(CodeOp).Layout != Bytecode::Form::ABC)
        Invalid("expected ABC opcode");
    Code.push_back({CodeOp, Flags, A, {{B, C}}});
    return Code.size() - 1;
}

std::size_t Builder::ABx(Op CodeOp, std::uint16_t A, std::uint32_t Bx)
{
    if (Bytecode::Describe(CodeOp).Layout != Bytecode::Form::ABx)
        Invalid("expected ABx opcode");
    Instruction I{CodeOp, 0, A};
    I.Bx = Bx;
    Code.push_back(I);
    return Code.size() - 1;
}

std::size_t Builder::AsBx(Op CodeOp, std::uint16_t A, std::int32_t Delta)
{
    if (Bytecode::Describe(CodeOp).Layout != Bytecode::Form::AsBx)
        Invalid("expected AsBx opcode");
    Instruction I{CodeOp, 0, A};
    I.sBx = Delta;
    Code.push_back(I);
    return Code.size() - 1;
}

// 回填相对跳转偏移（目标 PC 相对于下一条指令 Pc + 1 的有符号位移）。
void Builder::PatchJump(std::size_t Pc, std::size_t Target)
{
    if (Pc >= Code.size() || Target > Code.size())
        Invalid("invalid jump patch");
    auto& I = Code[Pc];
    const auto Delta = static_cast<std::int64_t>(Target) - static_cast<std::int64_t>(Pc) - 1;
    const auto& D = Bytecode::Describe(I.Code);
    if (D.Layout == Bytecode::Form::AsBx && std::in_range<std::int32_t>(Delta))
        I.sBx = static_cast<std::int32_t>(Delta);
    else if (D.C == Bytecode::Role::ShortJump && std::in_range<std::int16_t>(Delta))
        I.BC.C = static_cast<std::uint16_t>(Delta);
    else
        Invalid("invalid jump patch displacement or opcode");
}
} // namespace Feather
