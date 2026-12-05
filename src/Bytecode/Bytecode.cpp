#include "../FunctionType.hpp"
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

#include <algorithm>
#include <unordered_set>
#include <bit>
#include <limits>
#include <utility>

namespace Feather {
namespace {
constexpr std::size_t MaxCode = 1'048'576;
constexpr std::size_t MaxConstants = 65'536;
constexpr std::size_t MaxRegisters = 65'536;

[[noreturn]] void Invalid(const char* Message) { throw std::invalid_argument(Message); }

void VerifyFunction(const Module& Program, const FunctionPrototype& Function) {
    if (Function.Code.empty() || Function.Code.size() > MaxCode / sizeof(Instruction)) Invalid("invalid function code size");
    if (uint64_t(Function.ParameterCount) + Function.CaptureCount > Function.LocalCount || Function.LocalCount > Function.MaxRegisters ||
        Function.MaxRegisters > MaxRegisters || Function.Defaults.size() != Function.ParameterCount)
        Invalid("invalid function register counts or defaults");
    for (const auto& Type : Function.ParameterTypes) ValidateUtf8(Type);
    ValidateUtf8(Function.ReturnType);
    ValidateUtf8(Function.RestType);
    if (!Function.ParameterTypes.empty() && Function.ParameterTypes.size() != Function.ParameterCount)
        Invalid("invalid parameter type count");
    for (const auto& Default : Function.Defaults) {
        if (!Default) continue;
        if (Default->GetType() == ValueType::Object)
            Invalid("default must be a primitive constant");
    }
    const auto& Code = Function.Code;
    using namespace Bytecode;
    for (std::size_t Pc = 0; Pc < Code.size(); ++Pc) {
        const auto& I = Code[Pc];
        const auto& D = Describe(I.Code);
        if (I.Flags & ~D.Flags) Invalid("reserved instruction flags");
        auto Operand = [&](Role Kind, std::uint32_t Index) {
            auto Is = [&](Constant::Kind Type) {
                return Index < Program.Constants.size() && Program.Constants[Index].Type == Type;
            };
            switch (Kind) {
            case Role::Zero: if (Index) Invalid("reserved operand"); break;
            case Role::Boolean: if (Index > 1) Invalid("invalid boolean"); break;
            case Role::Local: if (Index >= Function.LocalCount) Invalid("invalid local"); break;
            case Role::Temporary: case Role::Window: case Role::PairDestination:
                if (Index < Function.LocalCount) Invalid("expected temporary register");
                if (Kind == Role::PairDestination && Index + 1 >= Function.MaxRegisters) Invalid("invalid method pair");
                [[fallthrough]];
            case Role::Destination: case Role::Register:
                if (Index >= Function.MaxRegisters) Invalid("invalid register");
                break;
            case Role::Constant: if (Index >= Program.Constants.size()) Invalid("invalid constant"); break;
            case Role::String: if (!Is(Constant::Kind::String)) Invalid("expected string constant"); break;
            case Role::Numeric: if (!Is(Constant::Kind::Number) && !Is(Constant::Kind::Byte)) Invalid("expected numeric constant"); break;
            case Role::Function: if (!Is(Constant::Kind::Function)) Invalid("expected function constant"); break;
            case Role::Class: case Role::ConcreteClass: case Role::ImportedClass:
                if (Index >= Program.Classes.size() ||
                    (Kind == Role::ConcreteClass && (Program.Classes[Index].Interface || Program.Classes[Index].NativeModule)) ||
                    (Kind == Role::ImportedClass && Program.Classes[Index].ImportAlias.empty()))
                    Invalid("invalid class operand");
                break;
            case Role::Jump: case Role::ShortJump: {
                auto Delta = Kind == Role::Jump ? I.sBx : std::bit_cast<std::int16_t>(I.BC.C);
                auto Target = static_cast<std::int64_t>(Pc) + 1 + Delta;
                if (Target < 0 || Target >= static_cast<std::int64_t>(Code.size())) Invalid("invalid jump target");
                break;
            }
            case Role::Enum:
                if (Index >= Program.Enums.size() || !Program.Enums[Index].ImportAlias.empty()) Invalid("invalid enum operand");
                break;
            case Role::Immediate: break;
            }
        };
        Operand(D.A, I.A);
        if (D.Layout == Form::ABC) {
            Operand(D.B, I.BC.B);
            Operand(D.C, I.BC.C);
        } else Operand(D.B, D.Layout == Form::ABx ? I.Bx : 0);
        if ((I.Code == Op::BranchEqual || I.Code == Op::BranchNotEqual) &&
            (((I.Flags & Instruction::ReleaseA) && I.A < Function.LocalCount) ||
             ((I.Flags & Instruction::ReleaseB) && I.BC.B < Function.LocalCount)))
            Invalid("cannot release a local comparison operand");
        if ((I.Code == Op::LoadConst || I.Code == Op::MethodRef) &&
            Program.Constants[I.Bx].Type == Constant::Kind::Function &&
            Program.Constants[I.Bx].Function && Program.Constants[I.Bx].Function->CaptureCount)
            Invalid("capturing function requires MakeClosure");
        if (I.Code == Op::MakeClosure) {
            const auto& Target = Program.Constants[I.BC.B].Function;
            if (!Target) Invalid("null closure prototype");
            auto Count = Target->CaptureCount;
            if (!Count || Count > Function.MaxRegisters - I.BC.C) Invalid("invalid closure capture window");
        }
        if (I.Code == Op::Clear && I.A > I.BC.B) Invalid("reversed clear range");
        if (D.B == Role::Window &&
            (I.BC.B + 1u + (I.Code == Op::CallMethod) + I.BC.C > Function.MaxRegisters ||
             I.A > I.BC.B || ((I.Flags & Instruction::Discard) && I.A))) Invalid("invalid call window");
        if (I.Code == Op::CallGlobal && I.A + unsigned(I.BC.C) > Function.MaxRegisters)
            Invalid("invalid global call window");
        if ((I.Code == Op::Call || I.Code == Op::CallGlobal) && (I.Flags & Instruction::Tail) &&
            ((I.Flags & Instruction::Discard) || Pc + 1 == Code.size() ||
             Code[Pc + 1].Code != Op::Return || Code[Pc + 1].A != I.A))
            Invalid("tail call must return its result");
    }
    const auto Last = Describe(Code.back().Code).Control;
    if (Last != Flow::Jump && Last != Flow::Exit)
        Invalid("fallthrough outside function");
    std::vector<HandlerRegion> Active;
    std::uint32_t PreviousStart = 0;
    std::size_t CheckedEnd = 0;
    for (const auto& H : Function.Handlers) {
        if (H.Start < PreviousStart || H.Start >= H.End || H.End > Code.size() ||
            H.CatchPc >= Code.size() || (H.Start <= H.CatchPc && H.CatchPc < H.End) ||
            H.CatchLocal >= Function.LocalCount || H.LiveTemporaries > Function.MaxRegisters - Function.LocalCount) Invalid("invalid handler region");
        while (!Active.empty() && Active.back().End <= H.Start) Active.pop_back();
        if (!Active.empty() && (Active.back().End < H.End ||
            (Active.back().Start == H.Start && Active.back().End == H.End))) Invalid("overlapping handlers");
        for (auto Pc = std::max<std::size_t>(H.Start, CheckedEnd); Pc < H.End; ++Pc) {
            const auto& I = Code[Pc];
            if ((I.Code == Op::Call || I.Code == Op::CallGlobal) && (I.Flags & Instruction::Tail))
                Invalid("tail call in protected region");
        }
        CheckedEnd = std::max<std::size_t>(CheckedEnd, H.End);
        Active.push_back(H);
        PreviousStart = H.Start;
    }
    if (!Function.Locations.empty()) {
        if (Function.Locations.size() != Code.size())
            Invalid("debug location count does not match instructions");
        for (std::size_t I = 0; I < Code.size(); ++I) {
            const auto& Location = Function.Locations[I];
            if (Location.Pc != I ||
                Location.Source.Line == 0 || Location.Source.Column == 0)
                Invalid("invalid debug instruction location");
        }
    }
    if (!Function.DebugName.empty()) ValidateUtf8(Function.DebugName);
    if (Function.LocalVariables.size() > Function.LocalCount)
        Invalid("too many debug local variables");
    std::vector<bool> SeenLocalSlots(Function.LocalCount, false);
    for (const auto& Variable : Function.LocalVariables) {
        if (Variable.Name.empty()) Invalid("empty debug local variable name");
        ValidateUtf8(Variable.Name);
        if (Variable.Slot >= Function.LocalCount || SeenLocalSlots[Variable.Slot])
            Invalid("invalid or duplicate debug local variable slot");
        SeenLocalSlots[Variable.Slot] = true;
        if (Variable.StartPc > Variable.EndPc || Variable.EndPc > Code.size())
            Invalid("invalid debug local variable range");
        if (Variable.Slot < Function.CaptureCount + Function.ParameterCount &&
            (Variable.StartPc != 0 || Variable.EndPc != Code.size()))
            Invalid("debug parameter range must cover the function");
    }
}
} // namespace

Constant Constant::Number(double Input) { Constant Result{Kind::Number}; Result.Numeric = Input; return Result; }
Constant Constant::Byte(double Input) {
    Constant Result{Kind::Byte}; Result.ByteValue = Value::Byte(Input).AsByte(); return Result;
}
Constant Constant::String(std::string Input) { Constant Result{Kind::String}; Result.Text = std::move(Input); return Result; }
Constant Constant::FunctionRef(std::shared_ptr<FunctionPrototype> Input) {
    Constant Result{Kind::Function}; Result.Function = std::move(Input); return Result;
}
std::uint32_t Module::AddNumber(double Input) {
    Constants.push_back(Constant::Number(Input)); return static_cast<std::uint32_t>(Constants.size() - 1);
}
std::uint32_t Module::AddByte(double Input) {
    Constants.push_back(Constant::Byte(Input)); return static_cast<std::uint32_t>(Constants.size() - 1);
}
std::uint32_t Module::AddString(std::string Input) {
    Constants.push_back(Constant::String(std::move(Input))); return static_cast<std::uint32_t>(Constants.size() - 1);
}
std::uint32_t Module::AddFunction(std::shared_ptr<FunctionPrototype> Input) {
    Constants.push_back(Constant::FunctionRef(std::move(Input))); return static_cast<std::uint32_t>(Constants.size() - 1);
}
std::uint64_t Module::Fingerprint(std::span<const std::uint8_t> Bytes) {
    std::uint64_t Hash = 14'695'981'039'346'656'037ull;
    for (auto B : Bytes) { Hash ^= B; Hash *= 1'099'511'628'211ull; }
    return Hash;
}

bool Module::Accepts(std::string_view Type, const Value& Input) const {
#ifdef FEATHER_ENABLE_FFI
    if (Foreign::IsCallback(Type)) {
        return Foreign::MatchesCallback(Input, Type) || Accepts(Foreign::CallbackScript(Type), Input);
    }
    if (Type == "pointer") {
        return Foreign::IsPointer(Input);
    }
#endif
    if (auto Mask = PrimitiveTypeMask(Type)) {
        return (Mask & TypeBit(Input.GetType())) != 0;
    }
    if (Type.starts_with("descriptor:") || Type.starts_with("reflection:")) return AcceptsReflectionType(Type, Input);
    if (Type == "Error") {
        return Input.GetType() == ValueType::Object && Input.GetObjectType() == ObjectType::Error;
    }
    if (Type == "Function") {
        return Input.GetType() == ValueType::Object && Input.GetObjectType() == ObjectType::Function;
    }
    for (const auto& E : Enums) {
        if (E.Name == Type) {
            const auto* Definition = &E;
            const Module* Owner = this;
            std::shared_ptr<Module> Dependency;
            for (unsigned Depth = 0; !Definition->ImportAlias.empty(); ++Depth) {
                auto It = Owner->LinkedEnums.find(Definition->Name);
                if (Depth >= 256 || It == Owner->LinkedEnums.end() || !(Dependency = It->second.first.lock())) {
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
    if (Type == "Array") {
        return Input.IsScriptObject() && Input.AsScriptObject()->IsArray();
    }
    if (Type == "ByteBuffer") {
        return Input.GetType() == ValueType::Null || ByteBufferData(Input);
    }
    auto Identity = [](const Module* Owner, std::string_view Name,
                       bool Enum = false) -> std::pair<const Module*, std::string_view> {
        for (unsigned I = 0; I < 256; ++I) {
            const auto& Links = Enum ? Owner->LinkedEnums : Owner->LinkedTypes;
            auto It = Links.find(std::string(Name));
            if (It == Links.end()) {
                return {Owner, Name};
            }
            auto Linked = It->second.first.lock();
            if (!Linked) {
                break;
            }
            Owner = Linked.get();
            Name = Enum ? Owner->Enums[It->second.second].Name : Owner->Classes[It->second.second].Name;
        }
        return {nullptr, {}};
    };
    if (Type.starts_with("(")) {
        if (Input.GetType() != ValueType::Object) {
            return false;
        }
        auto* Function = CallablePrototype(Input.AsObject());
        if (!Function) {
            return false;
        }
        const auto& Body = Function->GetBody();
        if (!Body.RestType.empty()) {
            return false;
        }
        FunctionType Actual;
        for (auto P : Body.ParameterTypes) {
#ifdef FEATHER_ENABLE_FFI
            if (P.starts_with("ffi ")) {
                P.erase(0, 4);
                if (Foreign::IsCallback(P)) {
                    Actual.Parameters.push_back(P);
                    continue;
                }
                bool Ref = P.starts_with("byref ");
                auto* Abi = Foreign::Lookup(Ref ? P.substr(6) : P);
                if (!Abi) {
                    return false;
                }
                P = (Ref ? "byref " : "") + std::string(Abi->Script);
            }
#endif
            Actual.Parameters.push_back(P.empty() ? "dynamic" : P);
        }
        Actual.Parameters.resize(Body.ParameterCount, "dynamic");
        Actual.Result = Body.ReturnType.empty() ? "dynamic" : Body.ReturnType;
        std::string RequiredSignature;
        if (Body.CaptureCount && !Body.Defaults.empty() && Body.Defaults.back()) {
            auto Required = FunctionType::Parse(Type);
            auto Count = Required.Parameters.size();
            if (Count > Body.ParameterCount ||
                std::any_of(Body.Defaults.begin() + Count, Body.Defaults.end(), [](const auto& D) { return !D; }))
                return false;
            for (size_t I = 0; I < Count; ++I) {
                if (!Required.Parameters[I].ends_with('?')) continue;
                if (!Body.Defaults[I]) return false;
                Required.Parameters[I].pop_back();
            }
            Actual.Parameters.resize(Count);
            RequiredSignature = Required.Text();
            Type = RequiredSignature;
        }
        auto ActualType = Actual.Text();
        const Module* Owner = Function->GetOwner().get();
        if (Owner == this && Type == ActualType) {
            return true;
        }
        std::string_view Remaining = ActualType;
        while (!Type.empty() && !Remaining.empty()) {
            auto Expected = TakeTypeToken(Type), Found = TakeTypeToken(Remaining);
            bool ExpectedEnum = std::ranges::find(Enums, Expected, &EnumLayout::Name) != Enums.end();
            bool FoundEnum = std::ranges::find(Owner->Enums, Found, &EnumLayout::Name) != Owner->Enums.end();
            if (ExpectedEnum || FoundEnum) {
                if (!ExpectedEnum || !FoundEnum || Identity(this, Expected, true) != Identity(Owner, Found, true)) {
                    return false;
                }
                continue;
            }
            const auto Class = [](const Module* M, std::string_view Name) {
                return std::find_if(M->Classes.begin(), M->Classes.end(),
                                    [&](const auto& C) { return C.Name == Name; });
            };
            auto Left = Class(this, Expected), Right = Class(Owner, Found);
            if (Left == Classes.end() || Right == Owner->Classes.end()) {
                if (Left != Classes.end() || Right != Owner->Classes.end() || Expected != Found) {
                    return false;
                }
            } else if (Left->NativeModule || Right->NativeModule) {
                if (Left->NativeModule != Right->NativeModule || Left->DefinitionName != Right->DefinitionName) {
                    return false;
                }
            } else if (Identity(this, Expected) != Identity(Owner, Found)) {
                return false;
            }
        }
        return Type.empty() && Remaining.empty();
    }
    if (Input.GetType() == ValueType::Null) {
        return std::any_of(Classes.begin(), Classes.end(), [&](const auto& C) { return C.Name == Type; });
    }
    if (!Input.IsScriptObject()) {
        if (Input.GetType() != ValueType::Object) {
            return false;
        }
        if (Input.GetObjectType() != ObjectType::Host) {
            return false;
        }
        auto* Native = Input.AsNativeObject()->GetInstanceClass();
        if (!Native) {
            return false;
        }
        return std::any_of(Classes.begin(), Classes.end(), [&](const auto& C) {
            return C.Name == Type && C.NativeModule && Native->IsA({*C.NativeModule, C.DefinitionName});
        });
    }
    const auto* ActualOwner = Input.AsScriptObject()->GetClassModule();
    if (!ActualOwner) {
        return false;
    }
    const auto& Actual = ActualOwner->Classes[Input.AsScriptObject()->GetClassIndex()];
    const auto Expected = Identity(this, Type);
    if (!Expected.first) {
        return false;
    }
    if (Identity(ActualOwner, Actual.Name) == Expected) {
        return true;
    }
    return std::any_of(Actual.Supertypes.begin(), Actual.Supertypes.end(),
                       [&](const auto& Name) { return Identity(ActualOwner, Name) == Expected; });
}

void Module::Validate() const {
    const auto& Program = *this;
    const auto& Classes = Program.Classes;
    const auto& Constants = Program.Constants;
    if (Classes.size() > MaxConstants) Invalid("invalid class table");
    std::unordered_set<std::string> Names;
    if (Enums.size() > MaxConstants) Invalid("invalid enum table");
    for (const auto& E : Enums) {
        for (const auto* S : {&E.Name, &E.ImportAlias, &E.ImportName, &E.DefinitionPath, &E.DefinitionName}) ValidateUtf8(*S);
        if (E.Name.empty() || !Names.insert(E.Name).second || E.ImportAlias.empty() != E.ImportName.empty() ||
            E.Entries.empty() || E.Entries.size() > MaxConstants) Invalid("invalid enum declaration");
        std::unordered_set<std::string> Members;
        for (const auto& Entry : E.Entries) {
            ValidateUtf8(Entry.Name);
            if (Entry.Name.empty() || !Members.insert(Entry.Name).second) Invalid("invalid enum member");
        }
    }
    for (const auto& Type : Classes) {
        for (const auto* Text : {&Type.Name, &Type.ImportAlias, &Type.ImportName, &Type.DefinitionPath, &Type.DefinitionName})
            ValidateUtf8(*Text);
        for (const auto& Base : Type.Supertypes) ValidateUtf8(Base);
        if (Type.Name.empty() || !Names.insert(Type.Name).second || Type.ImportName.empty() != Type.ImportAlias.empty()) Invalid("invalid class declaration");
        if (Type.Fields.size() > MaxConstants || Type.Supertypes.size() > MaxConstants) Invalid("oversized class declaration");
        if (Type.Constructor && (Type.Interface || *Type.Constructor >= Constants.size() ||
            Constants[*Type.Constructor].Type != Constant::Kind::Function ||
            !Constants[*Type.Constructor].Function || Constants[*Type.Constructor].Function->CaptureCount ||
            !Constants[*Type.Constructor].Function->ParameterCount)) Invalid("invalid constructor");
        for (const auto* Table : {&Type.Methods, &Type.StaticMethods, &Type.MethodReferences})
            for (const auto& [Name, Function] : *Table) {
                ValidateUtf8(Name);
                if (Function >= Constants.size() || Constants[Function].Type != Constant::Kind::Function ||
                    !Constants[Function].Function || Constants[Function].Function->CaptureCount)
                    Invalid("invalid method function");
            }
        std::unordered_set<std::string> Fields;
        for (const auto& F : Type.Fields) {
            ValidateUtf8(F.Name);
            ValidateUtf8(F.Type);
            if (F.Default.GetType() == ValueType::Object || !Fields.insert(F.Name).second ||
                Type.Methods.contains(F.Name)) Invalid("invalid field");
        }
    }
    if (Constants.size() > MaxConstants) Invalid("too many constants");
    for (const auto& Item : Constants) {
        if (static_cast<unsigned>(Item.Type) > static_cast<unsigned>(Constant::Kind::Byte)) Invalid("invalid constant kind");
        if (Item.Type == Constant::Kind::String) ValidateUtf8(Item.Text);
        if (Item.Type == Constant::Kind::Function) {
            if (!Item.Function) Invalid("null function prototype");
            VerifyFunction(Program, *Item.Function);
        }
    }
}
std::size_t Builder::ABC(Op CodeOp, std::uint16_t A, std::uint16_t B, std::uint16_t C, std::uint8_t Flags) {
    if (Bytecode::Describe(CodeOp).Layout != Bytecode::Form::ABC) Invalid("expected ABC opcode");
    Code.push_back({CodeOp, Flags, A, {{B, C}}});
    return Code.size() - 1;
}
std::size_t Builder::ABx(Op CodeOp, std::uint16_t A, std::uint32_t Bx) {
    if (Bytecode::Describe(CodeOp).Layout != Bytecode::Form::ABx) Invalid("expected ABx opcode");
    Instruction I{CodeOp, 0, A};
    I.Bx = Bx;
    Code.push_back(I);
    return Code.size() - 1;
}
std::size_t Builder::AsBx(Op CodeOp, std::uint16_t A, std::int32_t Delta) {
    if (Bytecode::Describe(CodeOp).Layout != Bytecode::Form::AsBx) Invalid("expected AsBx opcode");
    Instruction I{CodeOp, 0, A};
    I.sBx = Delta;
    Code.push_back(I);
    return Code.size() - 1;
}
void Builder::PatchJump(std::size_t Pc, std::size_t Target) {
    if (Pc >= Code.size() || Target > Code.size()) Invalid("invalid jump patch");
    auto& I = Code[Pc];
    const auto Delta = static_cast<std::int64_t>(Target) - static_cast<std::int64_t>(Pc) - 1;
    const auto& D = Bytecode::Describe(I.Code);
    if (D.Layout == Bytecode::Form::AsBx && std::in_range<std::int32_t>(Delta)) I.sBx = static_cast<std::int32_t>(Delta);
    else if (D.C == Bytecode::Role::ShortJump && std::in_range<std::int16_t>(Delta)) I.BC.C = static_cast<std::uint16_t>(Delta);
    else Invalid("invalid jump patch displacement or opcode");
}
} // namespace Feather
