// 实现原生模块构建器（NativeModuleBuilder）与声明文本生成（NativeModuleDeclaration::Describe），
// 负责将宿主函数、类、枚举与值导出为脚本命名空间，并在 Build 时校验声明一致性。
#include <Feather/NativeModule.h>
#include "NativeEnum.hpp"
#include <Feather/Protocol/Json.h>
#include <sstream>
#include <algorithm>

namespace Feather
{
namespace
{

// 将 NativeBinding 包装为可调用宿主对象，支持 fast-native 快速调用路径并拦截 C++ 异常。
class ExportedFunction final : public NativeObject
{
public:
    ExportedFunction(NativeObjectType& Type, NativeBinding Body)
        : NativeObject(Type, Body.CallMode()), Body(std::move(Body))
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    const FastNativeTarget* GetFastNativeTarget() const noexcept override
    {
        return Body.FastTarget();
    }

    RawNativeEntry GetRawNativeEntry() const noexcept override
    {
        return Body.RawEntry();
    }

    bool IsCallable() const override
    {
        return true;
    }

    Value Call(std::span<const Value> Arguments) override
    {
        try
        {
            return Body.Call(GetNativeObjectType()->GetVm(), {}, Arguments);
        }
        catch (const IdleCallbackFault&)
        {
            throw;
        }
        catch (const std::exception& Failure)
        {
            return Value::Error(Failure.what());
        }
    }

private:
    NativeBinding Body;
};

} // namespace

// 原生模块导出的只读命名空间对象，聚合模块成员、函数签名、原生类及其嵌套成员。
class NativeModuleBuilder::Namespace final : public NativeObject
{
public:
    Namespace(NativeObjectType& Type, std::string Name) : NativeObject(Type), Name(std::move(Name))
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    Value GetMember(const Value& Key) override
    {
        if (Key.GetType() != ValueType::String)
            return Value::Error("member name must be a string");
        if (auto* Member = FindDataMember(Key.AsString()))
            return *Member;
        return Value::Error("unknown " + Name + " member");
    }

    const Value* FindDataMember(const std::string& Key) const noexcept override
    {
        auto It = Members.find(Key);
        return It == Members.end() ? nullptr : &It->second;
    }

    std::unordered_map<std::string, Value> Members;
    std::map<std::string, NativeSignature> Functions;
    std::map<std::string, NativeClassBase*> Classes;
    std::map<std::string, Value> ClassObjects;

    void AddNested(const std::string& Path, Value Object)
    {
        auto Dot = Path.rfind('.');
        auto It = ClassObjects.find(Path.substr(0, Dot));
        if (Dot == Path.npos || It == ClassObjects.end())
            throw std::invalid_argument("missing enclosing class: " + Path);
        It->second.AsNativeObject()->SetGcVisibleMember(Path.substr(Dot + 1), std::move(Object));
    }

private:
    std::string Name;
};

NativeModuleBuilder::NativeModuleBuilder(Vm& Machine, NativeModuleGuid Id, std::string Name) : Machine(Machine), Id(Id)
{
    auto& Type = Machine.CreateNativeObjectType<NativeSingletonType>(Id, "Module");
    Module = Type.Create<Namespace>(std::move(Name));
}

NativeModuleBuilder::NativeModuleBuilder(Vm& Machine, const NativeModuleDeclaration& Schema)
    : NativeModuleBuilder(Machine, Schema.Id, Schema.Name)
{
    Declaration = &Schema;
}

void NativeModuleBuilder::BindFunction(std::string Name, NativeBinding::Callback Body, NativeCallMode Mode)
{
    if (!Declaration)
        throw std::logic_error("BindFunction requires a module declaration");
    const auto& Signature = Declaration->Functions.at(Name);
    AddFunction(std::move(Name), Signature, std::move(Body), Mode);
}

void NativeModuleBuilder::AddFunction(std::string Name, NativeSignature Signature, NativeBinding::Callback Body,
                                      NativeCallMode Mode)
{
    AddFunction(std::move(Name), NativeBinding(std::move(Signature), std::move(Body), Mode));
}

void NativeModuleBuilder::AddFunction(std::string Name, NativeBinding Binding)
{
    if (Name.empty() || Module->Members.contains(Name))
        throw std::invalid_argument("invalid or duplicate export: " + Name);
    auto Signature = Binding.GetSignature();
    auto& Type = Machine.CreateNativeObjectType<NativeSingletonType>(Id, Name);
    Module->Members.emplace(Name, Value::FromObject(Type.Create<ExportedFunction>(std::move(Binding))));
    Module->Functions.emplace(std::move(Name), std::move(Signature));
}

void NativeModuleBuilder::AddClass(NativeClassBase& Type)
{
    if (Type.GetId().Module != Id || &Type.GetVm() != &Machine)
        throw std::invalid_argument("native class belongs to another module or VM");
    const auto& Name = Type.GetId().Name;
    if (Module->Classes.contains(Name))
        throw std::invalid_argument("duplicate class: " + Name);
    auto Object = Type.ClassValue();
    if (Name.find('.') == Name.npos)
        AddMember(Name, Object);
    else
        Module->AddNested(Name, Object);
    Module->ClassObjects.emplace(Name, Object);
    Module->Classes.emplace(Name, &Type);
}

void NativeModuleBuilder::AddEnum(const std::string& Name, const NativeEnumEntries& Entries)
{
    auto Owner = std::make_shared<Feather::Module>();
    auto& Layout = Owner->Enums.emplace_back();
    Layout.Name = Name;
    for (const auto& [Member, Value] : Entries)
        Layout.Entries.push_back({Member, Value});
    Machine.CreateNativeObjectType<NativeEnumType>(Id, Name, Owner);
    Module->AddNested(Name, Machine.CreateEnumNamespace(std::move(Owner), 0));
}

bool NativeModuleBuilder::IsNamespace(const NativeObject& Object)
{
    return dynamic_cast<const Namespace*>(&Object) != nullptr;
}

// 将宿主注册的枚举链接到消费方模块的枚举表，并校验条目名称与数值完全一致。
void NativeModuleBuilder::LinkEnums(const NativeObject& Object, const Feather::Module& Consumer,
                                    const std::string& Alias)
{
    auto* Native = dynamic_cast<const Namespace*>(&Object);
    if (!Native)
        return;
    for (const auto& E : Consumer.Enums)
    {
        if (E.ImportAlias != Alias)
            continue;
        auto* ModuleType = Native->GetNativeObjectType();
        auto* Type = dynamic_cast<NativeEnumType*>(
            ModuleType->GetVm().FindNativeObjectType({ModuleType->GetId().Module, E.ImportName}));
        if (!Type || !std::ranges::equal(E.Entries, Type->Owner->Enums[0].Entries, [](const auto& A, const auto& B)
                                         { return A.Name == B.Name && A.Value == B.Value; }))
            throw std::runtime_error("native enum differs from declaration: " + E.ImportName);
        Consumer.LinkedEnums[E.Name] = {Type->Owner, 0};
    }
}

std::string NativeModuleDeclaration::Describe() const
{
    return Describe({});
}

// 根据原生模块声明生成 Feather 声明源码文本（含模块 GUID 注释、类层级、枚举、函数与导出变量），供编译器类型检查使用。
std::string NativeModuleDeclaration::Describe(const NativeEnums& Enums) const
{
    std::ostringstream Out;
    auto DefaultText = [](const Value& V) -> std::string
    {
        switch (V.GetType())
        {
        case ValueType::Bool:
            return V.AsBool() ? "true" : "false";
        case ValueType::Byte:
            return "byte(" + std::to_string(V.AsByte()) + ")";
        case ValueType::Number:
            return Protocol::EncodeJson(V.AsNumber());
        case ValueType::String:
            return Protocol::EncodeJson(V.AsString());
        default:
            return "null";
        }
    };
    auto FieldType = [](const NativeValueType& Type)
    {
        if (Type.Tag == NativeValueType::Void)
            throw std::invalid_argument("void native value type");
        return Type.Name();
    };
    auto Function = [&](const std::string& Name, const NativeSignature& S)
    {
        S.Validate();
        Out << "def " << Name << "(";
        bool First = true;
        auto Param = [&](const NativeParameter& P, bool Rest)
        {
            if (!First)
                Out << ", ";
            First = false;
            if (Rest)
                Out << "...";
            Out << P.Name << ": " << P.Type.Name();
            if (P.Default)
                Out << " = " << DefaultText(*P.Default);
        };
        for (const auto& P : S.Parameters)
            Param(P, false);
        if (S.Rest)
            Param(*S.Rest, true);
        Out << ")";
        Out << ": " << S.Result.Name();
        Out << " {}\n";
    };
    Out << "// Feather native ";
    constexpr char Hex[] = "0123456789abcdef";
    for (auto Byte : Id.Bytes)
        Out << Hex[Byte >> 4] << Hex[Byte & 15];
    Out << "\n";
    auto WriteClass = [&](auto&& Self, const std::string& Name, const NativeClassDeclaration& Type,
                          std::string Indent) -> void
    {
        auto Dot = Name.rfind('.');
        Out << Indent << (Dot == Name.npos ? "export class " : "class ") << Name.substr(Dot == Name.npos ? 0 : Dot + 1);
        if (!Type.Parent.empty())
            Out << " extend " << Type.Parent;
        Out << " {\n";
        for (const auto& [Field, T] : Type.Fields)
            Out << Indent << "    var " << Field << ": " << FieldType(T) << ";\n";
        for (const auto& [Method, Signature] : Type.Methods)
        {
            Out << Indent << "    ";
            Function(Method, Signature);
        }
        for (const auto& [Method, Sig] : Type.StaticMethods)
        {
            Out << Indent << "    static ";
            Function(Method, Sig);
        }
        auto Prefix = Name.substr(0, Name.find('<')) + ".";
        for (auto It = Classes.lower_bound(Prefix); It != Classes.end() && It->first.starts_with(Prefix); ++It)
            if (It->first.find('.', Prefix.size()) == Name.npos)
                Self(Self, It->first, It->second, Indent + "    ");
        for (auto It = Enums.lower_bound(Prefix); It != Enums.end() && It->first.starts_with(Prefix); ++It)
        {
            if (It->first.find('.', Prefix.size()) != Name.npos)
                continue;
            Out << Indent << "    enum " << It->first.substr(Prefix.size()) << " { ";
            bool First = true;
            for (const auto& [Member, Number] : It->second)
            {
                if (!First)
                    Out << ", ";
                First = false;
                Out << Member << " = " << Number;
            }
            Out << " }\n";
        }
        Out << Indent << "}\n";
    };
    for (const auto& [Name, Type] : Classes)
        if (Name.find('.') == Name.npos)
            WriteClass(WriteClass, Name, Type, "");
    for (const auto& [Name, S] : Functions)
    {
        Out << "export ";
        Function(Name, S);
    }
    for (const auto& [Name, T] : Values)
        Out << "export var " << Name << ": " << FieldType(T) << ";\n";
    return Out.str();
}

// 完成原生模块构建；若绑定了 NativeModuleDeclaration，则严格核对所有导出项及类成员签名是否完全匹配。
Value NativeModuleBuilder::Build() const
{
    if (Declaration)
    {
        auto Roots = std::count_if(Declaration->Classes.begin(), Declaration->Classes.end(),
                                   [](const auto& Entry) { return Entry.first.find('.') == std::string::npos; });
        if (Module->Members.size() != Roots + Declaration->Functions.size() + Declaration->Values.size() ||
            Module->Functions != Declaration->Functions || Module->Classes.size() != Declaration->Classes.size())
            throw std::logic_error("exports do not match declarations for " + Declaration->Name);
        for (const auto& [Name, Schema] : Declaration->Classes)
        {
            auto It = Module->Classes.find(Name.substr(0, Name.find('<')));
            if (It == Module->Classes.end() || It->second->GetFields() != Schema.Fields ||
                It->second->GetStaticMethods().size() != Schema.StaticMethods.size() ||
                It->second->GetMethods().size() != Schema.Methods.size())
                throw std::logic_error("members do not match declarations for " + Name);
            for (const auto& [Method, Signature] : Schema.StaticMethods)
            {
                const auto& Methods = It->second->GetStaticMethods();
                auto Binding = Methods.find(Method);
                if (Binding == Methods.end() || Binding->second.GetSignature() != Signature)
                    throw std::logic_error("static method binding does not match declaration for " + Name + "." +
                                           Method);
            }
            for (const auto& [Method, Signature] : Schema.Methods)
            {
                auto Binding = It->second->GetMethods().find(Method);
                if (Binding == It->second->GetMethods().end() || Binding->second.GetSignature() != Signature)
                    throw std::logic_error("method binding does not match declaration for " + Name + "." + Method);
            }
        }
    }
    return Value::FromObject(Module);
}

void NativeModuleBuilder::AddValue(std::string Name, NativeValueType Type, Value Member)
{
    if (Type.Tag == NativeValueType::Void || !Type.Accepts(Member, Machine) ||
        (Declaration && (!Declaration->Values.contains(Name) || Declaration->Values.at(Name) != Type)))
        throw std::invalid_argument("invalid native export type: " + Name);
    AddMember(std::move(Name), std::move(Member));
}

void NativeModuleBuilder::AddMember(std::string Name, Value Member)
{
    if (Name.empty() || Module->Members.contains(Name))
        throw std::invalid_argument("invalid or duplicate export: " + Name);
    Module->SetGcVisibleMember(Name, Member);
    Module->Members.emplace(std::move(Name), std::move(Member));
}

} // namespace Feather
