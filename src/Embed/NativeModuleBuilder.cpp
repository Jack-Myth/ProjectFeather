#include <Feather/NativeModule.h>
#include <Feather/Protocol/Json.h>
#include <sstream>

namespace Feather {
namespace {

class ExportedFunction final : public NativeObject {
public:
    ExportedFunction(NativeObjectType& Type, NativeModuleBuilder::Function Body)
        : NativeObject(Type), Body(std::move(Body)) {}

    ObjectType GetObjectType() const override { return ObjectType::Host; }
    bool IsCallable() const override { return true; }
    Value Call(const std::vector<Value>& Arguments) override {
        try { return Body(Arguments); }
        catch (const IdleCallbackFault&) { throw; }
        catch (const std::exception& Failure) { return Value::Error(Failure.what()); }
    }
private:
    NativeModuleBuilder::Function Body;
};

} // namespace

class NativeModuleBuilder::Namespace final : public NativeObject {
public:
    Namespace(NativeObjectType& Type, std::string Name)
        : NativeObject(Type), Name(std::move(Name)) {}

    ObjectType GetObjectType() const override { return ObjectType::Host; }
    Value GetMember(const Value& Key) override {
        if (Key.GetType() != ValueType::String)
            return Value::Error("member name must be a string");
        auto Found = Members.find(Key.AsString());
        if (Found == Members.end()) return Value::Error("unknown " + Name + " member");
        return Found->second;
    }

    std::unordered_map<std::string, Value> Members;
    std::map<std::string, NativeSignature> Functions;
    std::map<std::string, NativeClassBase*> Classes;
private:
    std::string Name;
};

NativeModuleBuilder::NativeModuleBuilder(Vm& Machine, NativeModuleGuid Id, std::string Name)
    : Machine(Machine), Id(Id) {
    auto& Type = Machine.CreateNativeObjectType<NativeSingletonType>(Id, "Module");
    Module = Type.Create<Namespace>(std::move(Name));
}

NativeModuleBuilder::NativeModuleBuilder(Vm& Machine, const NativeModuleDeclaration& Schema)
    : NativeModuleBuilder(Machine, Schema.Id, Schema.Name) {
    Declaration = &Schema;
}
void NativeModuleBuilder::BindFunction(std::string Name, NativeBinding::Callback Body) {
    if (!Declaration) throw std::logic_error("BindFunction requires a module declaration");
    const auto& Signature = Declaration->Functions.at(Name);
    AddFunction(std::move(Name), Signature, std::move(Body));
}
void NativeModuleBuilder::AddFunction(std::string Name, Function Body) {
    if (!Body) throw std::invalid_argument("empty native module function");
    if (Name.empty() || Module->Members.contains(Name)) throw std::invalid_argument("invalid or duplicate export: " + Name);
    auto& Type = Machine.CreateNativeObjectType<NativeSingletonType>(Id, Name);
    Module->Members.emplace(std::move(Name), Value::FromObject(Type.Create<ExportedFunction>(std::move(Body))));
}

void NativeModuleBuilder::AddFunction(std::string Name, NativeSignature Signature, NativeBinding::Callback Body) {
    AddFunction(Name, [Binding = NativeBinding(Signature, std::move(Body)), Vm = &Machine](const std::vector<Value>& Args) {
        return Binding.Call(*Vm, Value{}, Args);
    });
    Module->Functions.emplace(std::move(Name), Signature);
}

void NativeModuleBuilder::AddClass(NativeClassBase& Type) {
    if (Type.GetId().Module != Id || &Type.GetVm() != &Machine)
        throw std::invalid_argument("native class belongs to another module or VM");
    AddValue(Type.GetId().Name, Type.ClassValue());
    Module->Classes.emplace(Type.GetId().Name, &Type);
}

std::string NativeModuleDeclaration::Describe() const {
    std::ostringstream Out;
    auto DefaultText = [](const Value& V) -> std::string {
        switch (V.GetType()) {
        case ValueType::Bool: return V.AsBool() ? "true" : "false";
        case ValueType::Byte: return "byte(" + std::to_string(V.AsByte()) + ")";
        case ValueType::Number: return Protocol::EncodeJson(V.AsNumber());
        case ValueType::String: return Protocol::EncodeJson(V.AsString());
        default: return "null";
        }
    };
    auto Function = [&](const std::string& Name, const NativeSignature& S) {
        S.Validate();
        Out << "def " << Name << "(";
        bool First = true;
        auto Param = [&](const NativeParameter& P, bool Rest) {
            if (!First) Out << ", ";
            First = false;
            if (Rest) Out << "...";
            Out << P.Name << ": " << P.Type.Name();
            if (P.Default) Out << " = " << DefaultText(*P.Default);
        };
        for (const auto& P : S.Parameters) Param(P, false);
        if (S.Rest) Param(*S.Rest, true);
        Out << ")";
        if (S.Result.Tag != NativeValueType::Unspecified) Out << ": " << S.Result.Name();
        Out << " {}\n";
    };
    Out << "// Feather native ";
    constexpr char Hex[] = "0123456789abcdef";
    for (auto Byte : Id.Bytes)
        Out << Hex[Byte >> 4] << Hex[Byte & 15];
    Out << "\n";
    for (const auto& [Name, Type] : Classes) {
        Out << "export class " << Name;
        if (!Type.Parent.empty()) Out << " extend " << Type.Parent;
        Out << " {\n";
        for (const auto& [Field, T] : Type.Fields) Out << "    var " << Field << ": " << T.Name() << ";\n";
        for (const auto& [Method, Signature] : Type.Methods) {
            Out << "    ";
            Function(Method, Signature);
        }
        for (const auto& [Method, Sig] : Type.StaticMethods) {
            Out << "    static ";
            Function(Method, Sig);
        }
        Out << "}\n";
    }
    for (const auto& [Name, S] : Functions) {
        Out << "export ";
        Function(Name, S);
    }
    for (const auto& [Name, T] : Values) Out << "export var " << Name << ": " << T.Name() << ";\n";
    return Out.str();
}

Value NativeModuleBuilder::Build() const {
    if (Declaration) {
        if (Module->Members.size() != Declaration->Classes.size() + Declaration->Functions.size() + Declaration->Values.size() ||
            Module->Functions != Declaration->Functions || Module->Classes.size() != Declaration->Classes.size())
            throw std::logic_error("exports do not match declarations for " + Declaration->Name);
        for (const auto& [Name, Schema] : Declaration->Classes) {
            auto It = Module->Classes.find(Name.substr(0, Name.find('<')));
            if (It == Module->Classes.end() || It->second->GetFields() != Schema.Fields || It->second->GetStaticMethods().size() != Schema.StaticMethods.size() ||
                It->second->GetMethods().size() != Schema.Methods.size())
                throw std::logic_error("members do not match declarations for " + Name);
            for (const auto& [Method, Signature] : Schema.Methods) {
                auto Binding = It->second->GetMethods().find(Method);
                if (Binding == It->second->GetMethods().end() || Binding->second.GetSignature() != Signature)
                    throw std::logic_error("method binding does not match declaration for " + Name + "." + Method);
            }
        }
    }
    return Value::FromObject(Module);
}

void NativeModuleBuilder::AddValue(std::string Name, Value Member) {
    if (Name.empty() || Module->Members.contains(Name)) throw std::invalid_argument("invalid or duplicate export: " + Name);
    Module->SetGcVisibleMember(Name, Member);
    Module->Members.emplace(std::move(Name), std::move(Member));
}

} // namespace Feather
