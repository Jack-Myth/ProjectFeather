#include "../FunctionType.hpp"
#include "../Vm/Internal.hpp"
#ifdef FEATHER_ENABLE_FFI
#include "../ForeignAbi.hpp"
#endif
#ifdef FEATHER_ENABLE_FFI
#include "../ForeignRuntime.hpp"
#endif
#include <Feather/NativeClass.hpp>
#include <Feather/ByteBuffer.hpp>
#include <Feather/Runtime.hpp>
#include <Feather/Utf8.hpp>
#include "InstructionWidth.hpp"

#include <algorithm>
#include <unordered_set>
#include <bit>
#include <limits>
#include <utility>

namespace Feather {
namespace {
constexpr std::size_t MaxCode = 1'048'576;
constexpr std::size_t MaxConstants = 65'536;
constexpr std::size_t MaxStack = 65'536;

void WriteU32(std::vector<std::uint8_t>& Code, std::uint32_t Value) {
    for (unsigned I = 0; I < 4; ++I) Code.push_back(static_cast<std::uint8_t>(Value >> (I * 8)));
}
std::uint32_t ReadU32(const std::vector<std::uint8_t>& Code, std::size_t At) {
    std::uint32_t Result = 0;
    for (unsigned I = 0; I < 4; ++I) Result |= std::uint32_t(Code[At + I]) << (I * 8);
    return Result;
}
struct Instruction {
    Op Code;
    std::size_t Start;
    std::size_t End;
    std::uint32_t Operand = 0;
    int Consumes = 0;
    int Produces = 0;
};
[[noreturn]] void Invalid(const char* Message) { throw std::invalid_argument(Message); }

void VerifyFunction(const Module& Program, const FunctionPrototype& Function) {
    if (Function.Code.empty() || Function.Code.size() > MaxCode) Invalid("invalid function code size");
    if (Function.ParameterCount > Function.LocalCount || Function.LocalCount > MaxStack ||
        Function.Defaults.size() != Function.ParameterCount) Invalid("invalid function locals or defaults");
    if (!Function.ParameterTypes.empty() && Function.ParameterTypes.size() != Function.ParameterCount) Invalid("invalid parameter type count");
    for (const auto& Default : Function.Defaults) {
        if (!Default) continue;
        if (Default->GetType() == ValueType::Object)
            Invalid("default must be a primitive constant");
    }
    std::vector<Instruction> Instructions;
    const auto& Code = Function.Code;
    // PCs are byte offsets bounded by MaxCode; a dense table avoids one
    // allocation per instruction and still distinguishes operand bytes.
    constexpr std::uint32_t NotInstruction = UINT32_MAX;
    std::vector<std::uint32_t> Indices(Code.size(), NotInstruction);
    auto IsInstruction = [&](std::size_t Pc) {
        return Pc < Indices.size() && Indices[Pc] != NotInstruction;
    };
    for (std::size_t Pc = 0; Pc < Code.size();) {
        Instruction Current{static_cast<Op>(Code[Pc]), Pc, Pc + 1};
        const auto Width = OperandWidth(Current.Code);
        if (Code.size() - Pc - 1 < Width) Invalid("truncated instruction");
        Current.End += Width;
        if (Width == 4) Current.Operand = ReadU32(Code, Pc + 1);
        if (Width == 2) Current.Operand = std::uint32_t(Code[Pc + 1]) | (std::uint32_t(Code[Pc + 2]) << 8);
        switch (Current.Code) {
        case Op::AddToLocal: case Op::AddConstToLocal: {
            const auto Local = Current.Operand & 0xffff;
            const auto Right = Current.Operand >> 16;
            if (Local >= Function.LocalCount) Invalid("local index out of range");
            if (Current.Code == Op::AddToLocal) {
                if (Right >= Function.LocalCount) Invalid("local index out of range");
            } else if (Right >= Program.Constants.size() || Program.Constants[Right].Type != Constant::Kind::Number)
                Invalid("addition requires a number constant");
            break;
        }
        case Op::AddConst: case Op::SubConst: case Op::MulConst: case Op::GetField: {
            auto Type = Current.Code == Op::GetField ? Constant::Kind::String : Constant::Kind::Number;
            if (Current.Operand >= Program.Constants.size() || Program.Constants[Current.Operand].Type != Type)
                Invalid("invalid instruction constant");
            Current.Consumes = 1; Current.Produces = 1; break;
        }
        case Op::FfiBind:
            if (Current.Operand >= Program.Constants.size() || Program.Constants[Current.Operand].Type != Constant::Kind::String)
                Invalid("invalid FFI signature");
            Current.Produces = 1; break;
        case Op::MethodRef:
            if (Current.Operand >= Program.Constants.size() || Program.Constants[Current.Operand].Type != Constant::Kind::Function) Invalid("invalid method reference");
            Current.Produces = 1; break;
        case Op::ForeignFunction:
            if ((Current.Operand >> 16) >= Program.Classes.size() ||
                Program.Classes[Current.Operand >> 16].ImportAlias.empty()) Invalid("invalid foreign function owner");
            Current.Produces = 1; break;
        case Op::ClassValue:
            if (Current.Operand >= Program.Classes.size()) Invalid("invalid class value");
            Current.Produces = 1; break;
        case Op::PrepareCallField: case Op::GetCallField:
            if (Current.Operand >= Program.Constants.size() || Program.Constants[Current.Operand].Type != Constant::Kind::String) Invalid("invalid method name");
            Current.Consumes = 1; Current.Produces = Current.Code == Op::PrepareCallField ? 2 : 1; break;
        case Op::NewInstance:
            if (Current.Operand >= Program.Classes.size() || Program.Classes[Current.Operand].Interface)
                Invalid("invalid constructor type");
            Current.Produces = 1; break;
        case Op::RequireType: case Op::ResolveMethod: case Op::CheckType:
            if (Current.Operand >= Program.Constants.size() || Program.Constants[Current.Operand].Type != Constant::Kind::String)
                Invalid("invalid member or type name");
            Current.Consumes = 1; Current.Produces = Current.Code == Op::ResolveMethod ? 2 : 1; break;
        case Op::Const:
            if (Current.Operand >= Program.Constants.size()) Invalid("constant index out of range");
            [[fallthrough]];
        case Op::Null: case Op::True: case Op::False: case Op::NewObject:
        case Op::LocalRef: case Op::ReadRef:
        case Op::GetLocal: case Op::GetGlobal: Current.Produces = 1; break;
        case Op::Pop: case Op::StoreLocal: Current.Consumes = 1; break;
        case Op::WriteRef: case Op::SetLocal: case Op::SetGlobal: case Op::ToByte: case Op::Negate: Current.Consumes = 1; Current.Produces = 1; break;
        case Op::GetMember: case Op::Add: case Op::Sub: case Op::Mul: case Op::Div:
        case Op::NotEqual: case Op::Equal: case Op::Less: Current.Consumes = 2; Current.Produces = 1; break;
        case Op::SetMember: Current.Consumes = 3; Current.Produces = 1; break;
        case Op::Try: break;
        case Op::MakeError: Current.Consumes = Current.Produces = 1; break;
        case Op::Throw: case Op::JumpIf: Current.Consumes = 1; break;
        case Op::CallField: Current.Consumes = static_cast<int>(Current.Operand) + 2; Current.Produces = 1; break;
        case Op::Call: Current.Consumes = static_cast<int>(Current.Operand) + 1; Current.Produces = 1; break;
        case Op::Return: Current.Consumes = 1; break;
        case Op::Jump: break;
        }
        if ((Current.Code == Op::LocalRef || Current.Code == Op::ReadRef || Current.Code == Op::WriteRef || Current.Code == Op::GetLocal || Current.Code == Op::SetLocal || Current.Code == Op::StoreLocal) &&
            Current.Operand >= Function.LocalCount) Invalid("local index out of range");
        if (Current.Code == Op::GetGlobal || Current.Code == Op::SetGlobal) {
            if (Current.Operand >= Program.Constants.size() ||
                Program.Constants[Current.Operand].Type != Constant::Kind::String)
                Invalid("global name must be a string constant");
        }
        Indices[Pc] = static_cast<std::uint32_t>(Instructions.size());
        Instructions.push_back(Current);
        Pc = Current.End;
    }
    if (!Function.Locations.empty()) {
        if (Function.Locations.size() != Instructions.size())
            Invalid("debug location count does not match instructions");
        for (std::size_t I = 0; I < Instructions.size(); ++I) {
            const auto& Location = Function.Locations[I];
            if (Location.Pc != Instructions[I].Start ||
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
        if (Variable.StartPc > Variable.EndPc || Variable.EndPc > Code.size() ||
            !IsInstruction(Variable.StartPc) ||
            (Variable.EndPc != Code.size() && !IsInstruction(Variable.EndPc)))
            Invalid("invalid debug local variable range");
        if (Variable.Slot < Function.ParameterCount &&
            (Variable.StartPc != 0 || Variable.EndPc != Code.size()))
            Invalid("debug parameter range must cover the function");
    }
    std::vector<int> Heights(Instructions.size(), -1);
    std::vector<std::uint32_t> Pending;
    Heights[0] = 0;
    Pending.push_back(0);
    for (const auto& Region : Instructions) {
        if (Region.Code != Op::Try) continue;
        auto Target = static_cast<std::int64_t>(Region.End) + std::bit_cast<std::int32_t>(Region.Operand);
        if (Target <= static_cast<std::int64_t>(Region.End) || Target >= static_cast<std::int64_t>(Code.size()) ||
            !IsInstruction(static_cast<std::size_t>(Target))) Invalid("invalid catch target");
        const auto Index = Indices[static_cast<std::size_t>(Target)];
        if (Heights[Index] < 0) {
            Heights[Index] = 1;
            Pending.push_back(Index);
        }
    }
    for (std::size_t Cursor = 0; Cursor < Pending.size(); ++Cursor) {
        auto Index = Pending[Cursor];
        auto& Current = Instructions[Index];
        int Height = Heights[Index];
        if ((Current.Code == Op::AddToLocal || Current.Code == Op::AddConstToLocal) && Height != 0)
            Invalid("local update requires an empty expression stack");
        if (Height < Current.Consumes) Invalid("bytecode stack underflow");
        if (Current.Code == Op::Return && Height != 1) Invalid("Return requires exactly one value");
        int NextHeight = Height - Current.Consumes + Current.Produces;
        if (NextHeight > static_cast<int>(MaxStack)) Invalid("bytecode stack limit exceeded");
        auto Enqueue = [&](std::size_t Target) {
            if (!IsInstruction(Target)) Invalid("jump or fallthrough is not an instruction");
            auto Next = Indices[Target];
            if (Heights[Next] >= 0 && Heights[Next] != NextHeight) Invalid("stack height mismatch");
            if (Heights[Next] < 0) { Heights[Next] = NextHeight; Pending.push_back(Next); }
        };
        if (Current.Code == Op::Return || Current.Code == Op::Throw) continue;
        if (Current.Code == Op::Try && Height != 0) Invalid("try requires an empty operand stack");
        if (Current.Code == Op::Jump || Current.Code == Op::JumpIf) {
            auto Offset = std::bit_cast<std::int32_t>(Current.Operand);
            auto Target = static_cast<std::int64_t>(Current.End) + Offset;
            if (Target < 0 || Target >= static_cast<std::int64_t>(Code.size())) Invalid("jump target outside function");
            Enqueue(static_cast<std::size_t>(Target));
        }
        if (Current.Code != Op::Jump) Enqueue(Current.End);
    }
    // Reject even unreachable malformed jump targets: a module is valid as a whole.
    for (const auto& Current : Instructions) {
        if (Current.Code != Op::Jump && Current.Code != Op::JumpIf && Current.Code != Op::Try) continue;
        auto Target = static_cast<std::int64_t>(Current.End) + std::bit_cast<std::int32_t>(Current.Operand);
        if (Target < 0 || Target >= static_cast<std::int64_t>(Code.size()) ||
            !IsInstruction(static_cast<std::size_t>(Target))) Invalid("invalid jump target");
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
    if (Foreign::IsCallback(Type))
        return Foreign::MatchesCallback(Input, Type) || Accepts(Foreign::CallbackScript(Type), Input);
    if (Type == "pointer") return Foreign::IsPointer(Input);
#endif
    if (Type == "dynamic" || Type.empty()) return true;
    if (Type == "Error") return Input.GetType() == ValueType::Object && Input.GetObjectType() == ObjectType::Error;
    if (Type == "number") return Input.GetType() == ValueType::Number;
    if (Type == "ByteBuffer") return Input.GetType() == ValueType::Null || ByteBufferData(Input);
    if (Type == "byte") return Input.GetType() == ValueType::Byte;
    if (Type == "bool") return Input.GetType() == ValueType::Bool;
    if (Type == "string") return Input.GetType() == ValueType::String;
    if (Type == "void" || Type == "null") return Input.GetType() == ValueType::Null;
    auto Identity = [](const Module* Owner, std::string_view Name) -> std::pair<const Module*, std::string_view> {
        for (unsigned I = 0; I < 256; ++I) {
            auto It = Owner->LinkedTypes.find(std::string(Name));
            if (It == Owner->LinkedTypes.end()) return {Owner, Name};
            auto Linked = It->second.first.lock();
            if (!Linked) break;
            Owner = Linked.get(); Name = Owner->Classes[It->second.second].Name;
        }
        return {nullptr, {}};
    };
    if (Type.starts_with("(")) {
        if (Input.GetType() != ValueType::Object) return false;
        auto* Function = FunctionObject::FromObject(Input.AsObject());
        if (!Function) return false;
        const auto& Body = Function->GetBody();
        if (!Body.RestType.empty()) return false;
        FunctionType Actual;
        for (auto P : Body.ParameterTypes) {
#ifdef FEATHER_ENABLE_FFI
            if (P.starts_with("ffi ")) {
                P.erase(0, 4);
                if (Foreign::IsCallback(P)) { Actual.Parameters.push_back(P); continue; }
                bool Ref = P.starts_with("byref ");
                auto* Abi = Foreign::Lookup(Ref ? P.substr(6) : P);
                if (!Abi) return false;
                P = (Ref ? "byref " : "") + std::string(Abi->Script);
            }
#endif
            Actual.Parameters.push_back(P.empty() ? "dynamic" : P);
        }
        Actual.Parameters.resize(Body.ParameterCount, "dynamic");
        Actual.Result = Body.ReturnType.empty() ? "dynamic" : Body.ReturnType;
        auto ActualType = Actual.Text();
        const Module* Owner = Function->GetOwner().get();
        if (Owner == this && Type == ActualType) return true;
        std::string_view Remaining = ActualType;
        while (!Type.empty() && !Remaining.empty()) {
            auto Expected = TakeTypeToken(Type), Found = TakeTypeToken(Remaining);
            const auto Class = [](const Module* M, std::string_view Name) {
                return std::find_if(M->Classes.begin(), M->Classes.end(), [&](const auto& C) { return C.Name == Name; });
            };
            auto Left = Class(this, Expected), Right = Class(Owner, Found);
            if (Left == Classes.end() || Right == Owner->Classes.end()) {
                if (Left != Classes.end() || Right != Owner->Classes.end() || Expected != Found) return false;
            } else if (Left->NativeModule || Right->NativeModule) {
                if (Left->NativeModule != Right->NativeModule || Left->DefinitionName != Right->DefinitionName) return false;
            } else if (Identity(this, Expected) != Identity(Owner, Found)) return false;
        }
        return Type.empty() && Remaining.empty();
    }
    if (Input.GetType() == ValueType::Null) return std::any_of(Classes.begin(), Classes.end(), [&](const auto& C){ return C.Name == Type; });
    if (!Input.IsScriptObject()) {
        if (Input.GetType() != ValueType::Object) return false;
        auto* Native = Input.AsNativeObject()->GetInstanceClass();
        if (!Native) return false;
        return std::any_of(Classes.begin(), Classes.end(), [&](const auto& C) {
            return C.Name == Type && C.NativeModule && Native->IsA({*C.NativeModule, C.DefinitionName});
        });
    }
    const auto* ActualOwner = Input.AsScriptObject()->GetClassModule();
    if (!ActualOwner) return false;
    const auto& Actual = ActualOwner->Classes[Input.AsScriptObject()->GetClassIndex()];
    const auto Expected = Identity(this, Type);
    if (!Expected.first) return false;
    if (Identity(ActualOwner, Actual.Name) == Expected) return true;
    return std::any_of(Actual.Supertypes.begin(), Actual.Supertypes.end(),
        [&](const auto& Name) { return Identity(ActualOwner, Name) == Expected; });
}

std::uint16_t Module::RequiredInstructionVersion() const {
    std::uint16_t Version = 8;
    for (const auto& Item : Constants) {
        if (Item.Type != Constant::Kind::Function) continue;
        const auto& Code = Item.Function->Code;
        for (std::size_t Pc = 0; Pc < Code.size();) {
            const auto Instruction = static_cast<Op>(Code[Pc]);
            if (Instruction == Op::Try || Instruction == Op::MakeError || Instruction == Op::Throw) return 10;
            if (Instruction == Op::PrepareCallField || Instruction == Op::CallField) Version = 9;
            Pc += 1 + OperandWidth(Instruction);
        }
    }
    return Version;
}

void Module::Validate() const {
    if (Classes.size() > MaxConstants) Invalid("invalid class table");
    std::unordered_set<std::string> Names;
    for (const auto& Type : Classes) {
        if (Type.Name.empty() || !Names.insert(Type.Name).second || Type.ImportName.empty() != Type.ImportAlias.empty()) Invalid("invalid class declaration");
        if (Type.Fields.size() > MaxConstants || Type.Supertypes.size() > MaxConstants) Invalid("oversized class declaration");
        for (const auto* Table : {&Type.Methods, &Type.StaticMethods, &Type.MethodReferences})
            for (const auto& [Name, Function] : *Table)
                if (Function >= Constants.size() || Constants[Function].Type != Constant::Kind::Function)
                    Invalid("invalid method function");
        std::unordered_set<std::string> Fields;
        for (const auto& F : Type.Fields)
            if (F.Default.GetType() == ValueType::Object || !Fields.insert(F.Name).second ||
                Type.Methods.contains(F.Name)) Invalid("invalid field");
    }
    if (Constants.size() > MaxConstants) Invalid("too many constants");
    for (const auto& Item : Constants) {
        if (Item.Type == Constant::Kind::String) ValidateUtf8(Item.Text);
        if (Item.Type == Constant::Kind::Function) {
            if (!Item.Function) Invalid("null function prototype");
            VerifyFunction(*this, *Item.Function);
        }
    }
}
void Builder::Emit(Op Instruction) { Code.push_back(static_cast<std::uint8_t>(Instruction)); }
void Builder::EmitU16(Op Instruction, std::uint16_t Operand) {
    Emit(Instruction); Code.push_back(static_cast<std::uint8_t>(Operand));
    Code.push_back(static_cast<std::uint8_t>(Operand >> 8));
}
void Builder::EmitU32(Op Instruction, std::uint32_t Operand) { Emit(Instruction); WriteU32(Code, Operand); }
std::size_t Builder::EmitJump(Op Instruction) {
    if (Instruction != Op::Jump && Instruction != Op::JumpIf && Instruction != Op::Try) Invalid("not a jump opcode");
    Emit(Instruction); auto Position = Code.size(); WriteU32(Code, 0); return Position;
}
void Builder::PatchJump(std::size_t OperandPosition, std::size_t Target) {
    if (OperandPosition == 0 || OperandPosition + 4 > Code.size()) Invalid("invalid jump patch position");
    auto Delta = static_cast<std::int64_t>(Target) - static_cast<std::int64_t>(OperandPosition + 4);
    if (Delta < std::numeric_limits<std::int32_t>::min() ||
        Delta > std::numeric_limits<std::int32_t>::max()) Invalid("jump offset out of range");
    auto Bits = static_cast<std::uint32_t>(static_cast<std::int32_t>(Delta));
    for (unsigned I = 0; I < 4; ++I) Code[OperandPosition + I] = static_cast<std::uint8_t>(Bits >> (I * 8));
}
} // namespace Feather
