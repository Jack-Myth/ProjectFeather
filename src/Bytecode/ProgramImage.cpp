// 编译程序（CompiledProgram）的二进制字节码镜像序列化、反序列化校验及 VM 模块加载实现。
#include "Instruction.h"
#include "../Identifier.hpp"
#include <Feather/Program.h>
#include <Feather/Utf8.hpp>

#include <algorithm>
#include <bit>
#include <limits>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace Feather
{
namespace
{

// 二进制字节码文件头魔数、当前格式版本号与头部定长（16 字节）。
constexpr std::uint8_t Magic[8] = {'F', 'T', 'H', 'R', 'R', 'G', 0, 0};
constexpr std::uint16_t FormatVersion = 35;
constexpr std::uint16_t FlagBytecodeStripped = 1;
constexpr std::size_t HeaderSize = 16;
constexpr std::uint32_t MaxEntries = 65'536;

[[noreturn]] void Invalid(const char* Message)
{
    throw std::invalid_argument(Message);
}

// 带总字节上限检查的小端二进制写入器。
class Writer
{
public:
    explicit Writer(std::size_t Limit) : Limit(Limit)
    {
    }

    void U8(std::uint8_t Input)
    {
        Ensure(1);
        Data.push_back(Input);
    }

    void U16(std::uint16_t Input)
    {
        for (unsigned I = 0; I < 2; ++I)
            U8(static_cast<std::uint8_t>(Input >> (8 * I)));
    }

    void U32(std::uint32_t Input)
    {
        for (unsigned I = 0; I < 4; ++I)
            U8(static_cast<std::uint8_t>(Input >> (8 * I)));
    }

    void U64(std::uint64_t Input)
    {
        for (unsigned I = 0; I < 8; ++I)
            U8(static_cast<std::uint8_t>(Input >> (8 * I)));
    }

    void Raw(std::span<const std::uint8_t> Input)
    {
        Ensure(Input.size());
        Data.insert(Data.end(), Input.begin(), Input.end());
    }

    void Blob(std::span<const std::uint8_t> Input)
    {
        if (Input.size() > std::numeric_limits<std::uint32_t>::max())
            Invalid("bytecode field too large");
        U32(static_cast<std::uint32_t>(Input.size()));
        Raw(Input);
    }

    void String(const std::string& Input)
    {
        Blob({reinterpret_cast<const std::uint8_t*>(Input.data()), Input.size()});
    }

    void PatchU32(std::size_t Offset, std::uint32_t Input)
    {
        for (unsigned I = 0; I < 4; ++I)
            Data[Offset + I] = static_cast<std::uint8_t>(Input >> (8 * I));
    }

    std::size_t Size() const
    {
        return Data.size();
    }

    std::vector<std::uint8_t> Finish() &&
    {
        return std::move(Data);
    }

private:
    void Ensure(std::size_t Count) const
    {
        if (Count > Limit || Data.size() > Limit - Count)
            Invalid("bytecode size limit exceeded");
    }

    std::size_t Limit;
    std::vector<std::uint8_t> Data;
};

// 带越界与 UTF-8 校验的小端二进制读取器。
class Reader
{
public:
    explicit Reader(std::span<const std::uint8_t> Input) : Input(Input)
    {
    }

    std::uint8_t U8()
    {
        Require(1);
        return Input[Position++];
    }

    std::uint16_t U16()
    {
        std::uint16_t Result = 0;
        for (unsigned I = 0; I < 2; ++I)
            Result |= std::uint16_t(U8()) << (I * 8);
        return Result;
    }

    std::uint32_t U32()
    {
        std::uint32_t Result = 0;
        for (unsigned I = 0; I < 4; ++I)
            Result |= std::uint32_t(U8()) << (I * 8);
        return Result;
    }

    std::uint64_t U64()
    {
        std::uint64_t Result = 0;
        for (unsigned I = 0; I < 8; ++I)
            Result |= std::uint64_t(U8()) << (I * 8);
        return Result;
    }

    std::span<const std::uint8_t> Raw(std::size_t Count)
    {
        Require(Count);
        auto Result = Input.subspan(Position, Count);
        Position += Count;
        return Result;
    }

    std::span<const std::uint8_t> Blob()
    {
        return Raw(U32());
    }

    std::string String()
    {
        auto Bytes = Blob();
        std::string Result(Bytes.begin(), Bytes.end());
        ValidateUtf8(Result);
        return Result;
    }

    bool Done() const
    {
        return Position == Input.size();
    }

private:
    void Require(std::size_t Count) const
    {
        if (Count > Input.size() - Position)
            Invalid("truncated bytecode artifact");
    }

    std::span<const std::uint8_t> Input;
    std::size_t Position = 0;
};

void WriteDefault(Writer& Output, const std::optional<Value>& Input)
{
    if (!Input)
    {
        Output.U8(0);
        return;
    }
    switch (Input->GetType())
    {
    case ValueType::Null:
        Output.U8(1);
        break;
    case ValueType::Bool:
        Output.U8(Input->AsBool() ? 3 : 2);
        break;
    case ValueType::Byte:
        Output.U8(6);
        Output.U8(Input->AsByte());
        break;
    case ValueType::Number:
        Output.U8(4);
        Output.U64(std::bit_cast<std::uint64_t>(Input->AsNumber()));
        break;
    case ValueType::String:
        Output.U8(5);
        Output.String(Input->AsString());
        break;
    case ValueType::Object:
        Invalid("object default is not serializable");
    }
}

std::optional<Value> ReadDefault(Reader& Input)
{
    switch (Input.U8())
    {
    case 0:
        return std::nullopt;
    case 1:
        return Value{};
    case 2:
        return Value::Bool(false);
    case 3:
        return Value::Bool(true);
    case 4:
        return Value::Number(std::bit_cast<double>(Input.U64()));
    case 5:
        return Value::String(Input.String());
    case 6:
        return Value::Byte(Input.U8());
    default:
        Invalid("invalid default value tag");
    }
}

// 序列化/反序列化前的程序级一致性校验（模块合法性、初始化函数、顶层 def 与导出表）。
void ValidateProgram(const CompiledProgram& Input)
{
    if (!Input.Program)
        Invalid("missing bytecode module");
    Input.Program->Validate();
    auto FunctionAt = [&](std::uint32_t Index)
    {
        return Index < Input.Program->Constants.size() &&
               Input.Program->Constants[Index].Type == Constant::Kind::Function &&
               !Input.Program->Constants[Index].Function->CaptureCount;
    };
    if (!FunctionAt(Input.Initializer) || Input.Program->Constants[Input.Initializer].Function->ParameterCount != 0)
        Invalid("invalid initializer index");
    for (const auto& [Name, B] : Input.Program->Bindings)
    {
        if (B.Kind == BindingKind::Def && (!Input.Functions.contains(Name) || Input.Functions.at(Name) != B.Target ||
                                           Input.Program->DeclarationInitializer != Input.Initializer))
            Invalid("inconsistent def declaration");
    }
    if (Input.Functions.size() > MaxEntries)
        Invalid("too many named functions");
    for (const auto& [Name, Index] : Input.Functions)
        if (!IsProgramIdentifier(Name) || !FunctionAt(Index))
            Invalid("invalid named function");
    if (Input.Exports.size() > MaxEntries)
        Invalid("too many exports");
    std::unordered_set<std::string> SeenExports;
    for (const auto& Name : Input.Exports)
        if (!IsProgramIdentifier(Name) || !SeenExports.insert(Name).second)
            Invalid("invalid or duplicate export");
}

} // namespace

// 将已编译程序编码为带魔数与负载长度的二进制字节码镜像（要求 IEEE 754 双精度）。
std::vector<std::uint8_t> SerializeProgram(const CompiledProgram& Input, std::size_t MaxBytes,
                                           std::optional<std::uint64_t> SourceBytes)
{
    static_assert(std::numeric_limits<double>::is_iec559 && sizeof(double) == 8);
    ValidateProgram(Input);
    Writer Output(MaxBytes);
    const bool Stripped = Input.Program->BytecodeStripped;
    Output.Raw(Magic);
    Output.U16(FormatVersion);
    Output.U16(Stripped ? FlagBytecodeStripped : 0);
    Output.U32(0);
    Output.U64(SourceBytes.value_or(std::numeric_limits<std::uint64_t>::max()));
    if (Stripped)
    {
        Output.U32(Input.Program->OriginalProgramSize);
        Output.U64(Input.Program->OriginalProgramFingerprint);
    }
    Output.U32(static_cast<std::uint32_t>(Input.Program->Constants.size()));
    for (const auto& Item : Input.Program->Constants)
    {
        switch (Item.Type)
        {
        case Constant::Kind::Byte:
            Output.U8(3);
            Output.U8(Item.ByteValue);
            break;
        case Constant::Kind::Number:
            Output.U8(0);
            Output.U64(std::bit_cast<std::uint64_t>(Item.Numeric));
            break;
        case Constant::Kind::String:
            Output.U8(1);
            Output.String(Item.Text);
            break;
        case Constant::Kind::ImportedMethod:
        case Constant::Kind::Function:
            Output.U8(Item.Type == Constant::Kind::Function ? 2 : 4);
            Output.U32(Item.Function->ParameterCount);
            Output.U32(Item.Function->CaptureCount);
            Output.U32(Item.Function->LocalCount);
            Output.U32(Item.Function->MaxRegisters);
            Output.U32(static_cast<std::uint32_t>(Item.Function->Defaults.size()));
            for (const auto& Default : Item.Function->Defaults)
                WriteDefault(Output, Default);
            if (Stripped && Item.Type == Constant::Kind::Function)
            {
                Output.U32(Item.Function->OriginalInstructionCount);
                Output.U32(Item.Function->EntryClearEnd);
                Output.U8(Item.Function->VerifiedFlags);
                Output.U8(Item.Function->SiteMask);
                Output.U32(static_cast<std::uint32_t>(Item.Function->ExportBindings.size()));
                for (const auto& B : Item.Function->ExportBindings)
                {
                    Output.U32(B.Pc);
                    Output.U32(B.AliasConst);
                    Output.U32(B.MemberConst);
                    Output.U32(B.ScalarSig);
                }
            }
            else
            {
                Output.U32(static_cast<std::uint32_t>(Item.Function->Code.size()));
                for (const auto& I : Item.Function->Code)
                {
                    Output.U8(static_cast<std::uint8_t>(I.Code));
                    Output.U8(I.Flags);
                    Output.U16(I.A);
                    switch (Bytecode::Describe(I.Code).Layout)
                    {
                    case Bytecode::Form::ABC:
                        Output.U16(I.BC.B);
                        Output.U16(I.BC.C);
                        break;
                    case Bytecode::Form::ABx:
                        Output.U32(I.Bx);
                        break;
                    case Bytecode::Form::AsBx:
                        Output.U32(std::bit_cast<std::uint32_t>(I.sBx));
                        break;
                    }
                }
                Output.U32(static_cast<std::uint32_t>(Item.Function->Handlers.size()));
                for (const auto& H : Item.Function->Handlers)
                {
                    Output.U32(H.Start);
                    Output.U32(H.End);
                    Output.U32(H.CatchPc);
                    Output.U16(H.CatchLocal);
                    Output.U16(H.LiveTemporaries);
                }
            }
            Output.U32(static_cast<std::uint32_t>(Item.Function->ParameterTypes.size()));
            for (const auto& T : Item.Function->ParameterTypes)
                Output.String(T);
            Output.U32(Item.Function->DeclaredType ? *Item.Function->DeclaredType : UINT32_MAX);
            Output.U32(Item.Function->DeclaredRest ? *Item.Function->DeclaredRest : UINT32_MAX);
            Output.U8(Item.Function->ProvenResult);
            Output.String(Item.Function->ReturnType);
            Output.String(Item.Function->RestType);
            break;
        }
    }
    Output.U32(Input.Initializer);
    std::vector<std::pair<std::string, std::uint32_t>> Functions(Input.Functions.begin(), Input.Functions.end());
    std::sort(Functions.begin(), Functions.end());
    Output.U32(static_cast<std::uint32_t>(Functions.size()));
    for (const auto& [Name, Index] : Functions)
    {
        Output.String(Name);
        Output.U32(Index);
    }
    Output.U8(Input.UsesQuickOperators ? 1 : 0);
    auto Exports = Input.Exports;
    std::sort(Exports.begin(), Exports.end());
    Output.U32(static_cast<std::uint32_t>(Exports.size()));
    for (const auto& Name : Exports)
        Output.String(Name);
    Output.U32(static_cast<std::uint32_t>(Input.Program->Classes.size()));
    for (const auto& Type : Input.Program->Classes)
    {
        Output.String(Type.Name);
        Output.U8(Type.Interface);
        Output.U8(Type.NativeModule.has_value());
        if (Type.NativeModule)
            Output.Raw(Type.NativeModule->Bytes);
        Output.String(Type.ImportAlias);
        Output.String(Type.ImportName);
        Output.U64(Type.ImportFingerprint);
        Output.String(Type.DirectParent);
        Output.U32(Type.InheritedFields);
        Output.U32(static_cast<std::uint32_t>(Type.DeclaredMethods.size()));
        for (const auto& M : Type.DeclaredMethods)
        {
            Output.String(M.Name);
            Output.U8(M.Override);
        }
        Output.String(Type.DefinitionPath);
        Output.String(Type.DefinitionName);
        Output.U64(Type.DefinitionFingerprint);
        Output.U8(Type.PartialImport);
        Output.U32(static_cast<std::uint32_t>(Type.Supertypes.size()));
        for (const auto& Name : Type.Supertypes)
            Output.String(Name);
        Output.U32(static_cast<std::uint32_t>(Type.Fields.size()));
        for (const auto& F : Type.Fields)
        {
            Output.String(F.Name);
            Output.String(F.Type);
            WriteDefault(Output, F.Default);
            Output.U16(F.Contract);
            Output.U8(static_cast<std::uint8_t>(F.Initializer));
        }
        Output.U32(static_cast<std::uint32_t>(Type.BaseContracts.size()));
        for (auto Id : Type.BaseContracts)
            Output.U16(Id);
        Output.U32(static_cast<std::uint32_t>(Type.MemberContracts.size()));
        for (const auto& [Name, Id] : Type.MemberContracts)
        {
            Output.String(Name);
            Output.U16(Id);
        }
        for (const auto* Table : {&Type.Methods, &Type.StaticMethods, &Type.MethodReferences})
        {
            Output.U32(static_cast<std::uint32_t>(Table->size()));
            for (const auto& [Name, Function] : *Table)
            {
                Output.String(Name);
                Output.U32(Function);
            }
        }
        Output.U32(Type.Constructor.value_or(UINT32_MAX));
        Output.U32(static_cast<std::uint32_t>(Type.Access.size()));
        for (const auto& [Name, A] : Type.Access)
        {
            Output.String(Name);
            Output.U8(static_cast<std::uint8_t>(A.Level));
            Output.String(A.Owner);
        }
        Output.U8(Type.Signature.has_value());
        if (Type.Signature)
        {
            const auto& S = *Type.Signature;
            auto Strings = [&](const auto& V)
            {
                Output.U32(static_cast<std::uint32_t>(V.size()));
                for (const auto& Item : V)
                    Output.String(Item);
            };
            Strings(S.Parameters);
            Strings(S.Supertypes);
            Output.U32(static_cast<std::uint32_t>(S.Fields.size()));
            for (const auto& [Name, T] : S.Fields)
            {
                Output.String(Name);
                Output.String(T);
            }
            Output.U32(static_cast<std::uint32_t>(S.Methods.size()));
            for (const auto& [Name, M] : S.Methods)
            {
                Output.String(Name);
                Strings(M.Parameters);
                Output.String(M.Result);
                Output.String(M.Rest);
                if (Type.NativeModule || Type.Interface)
                {
                    Output.U8(M.Static);
                    if (M.Defaults.size() != M.Parameters.size())
                        Invalid("invalid native method defaults");
                    for (const auto& D : M.Defaults)
                        WriteDefault(Output, D);
                }
            }
        }
    }
    Output.U32(static_cast<std::uint32_t>(Input.Program->ClassAliases.size()));
    for (const auto& [Name, Route] : Input.Program->ClassAliases)
    {
        Output.String(Name);
        Output.String(Route.first);
        Output.U64(Route.second);
    }
    Output.U32(static_cast<std::uint32_t>(Input.Program->Enums.size()));
    for (const auto& E : Input.Program->Enums)
    {
        Output.String(E.Name);
        Output.String(E.ImportAlias);
        Output.String(E.ImportName);
        Output.U64(E.ImportFingerprint);
        Output.String(E.DefinitionPath);
        Output.String(E.DefinitionName);
        Output.U32(static_cast<std::uint32_t>(E.Entries.size()));
        for (const auto& Entry : E.Entries)
        {
            Output.String(Entry.Name);
            Output.U32(std::bit_cast<std::uint32_t>(Entry.Value));
        }
    }
    Output.U32(static_cast<std::uint32_t>(Input.Program->Types.size()));
    for (const auto& T : Input.Program->Types)
    {
        Output.U8(static_cast<std::uint8_t>(T.Kind));
        Output.String(T.Name);
        Output.U16(T.Parameter);
        Output.U16(static_cast<TypeId>(T.Children.size()));
        for (auto Id : T.Children)
            Output.U16(Id);
    }
    Output.U32(static_cast<std::uint32_t>(Input.Program->Bindings.size()));
    for (const auto& [Name, B] : Input.Program->Bindings)
    {
        Output.String(Name);
        Output.U8(static_cast<std::uint8_t>(B.Kind));
        Output.U16(B.Target);
    }
    for (const auto* Refs : {&Input.Program->FieldRefs, &Input.Program->MethodRefs})
    {
        Output.U32(static_cast<std::uint32_t>(Refs->size()));
        for (const auto& R : *Refs)
        {
            Output.U16(R.Owner);
            Output.String(R.Name);
            if (Refs == &Input.Program->FieldRefs)
                Output.U32(R.Application ? *R.Application : UINT32_MAX);
        }
    }
    Output.U32(static_cast<std::uint32_t>(Input.Program->ImportedFunctions.size()));
    for (auto& R : Input.Program->ImportedFunctions)
    {
        Output.String(R.Alias);
        Output.U16(R.Name);
        Output.U16(R.Target);
        Output.U64(R.Fingerprint);
        Output.U16(R.Signature);
        Output.U32(R.Rest ? *R.Rest : UINT32_MAX);
        Output.U16(R.Required);
        Output.U8(R.ProvenResult);
    }
    auto PayloadSize = Output.Size() - HeaderSize;
    if (PayloadSize > std::numeric_limits<std::uint32_t>::max())
        Invalid("bytecode artifact too large");
    Output.PatchU32(12, static_cast<std::uint32_t>(PayloadSize));
    return std::move(Output).Finish();
}

// 从二进制字节码镜像解码并重建 CompiledProgram，校验格式、大小上限与源码长度缓存指纹。
CompiledProgram DeserializeProgram(std::span<const std::uint8_t> Bytes, std::size_t MaxBytes,
                                   std::optional<std::uint64_t> ExpectedSourceBytes)
{
    static_assert(std::numeric_limits<double>::is_iec559 && sizeof(double) == 8);
    if (Bytes.size() > MaxBytes)
        Invalid("bytecode size limit exceeded");
    Reader Input(Bytes);
    for (auto Byte : Magic)
        if (Input.U8() != Byte)
            Invalid("invalid bytecode magic");
    if (Input.U16() != FormatVersion)
        Invalid("unsupported bytecode format version");
    const auto Flags = Input.U16();
    if (Flags & ~FlagBytecodeStripped)
        Invalid("invalid bytecode reserved field");
    const bool Stripped = (Flags & FlagBytecodeStripped) != 0;
    if (Bytes.size() < HeaderSize || Input.U32() != Bytes.size() - HeaderSize)
        Invalid("invalid bytecode payload size");
    const auto SourceBytes = Input.U64();
    if (ExpectedSourceBytes && *ExpectedSourceBytes != SourceBytes)
        Invalid("source size differs from bytecode cache");
    CompiledProgram Result;
    Result.Program = std::make_shared<Module>();
    if (Stripped)
    {
        Result.Program->BytecodeStripped = true;
        Result.Program->OriginalProgramSize = Input.U32();
        Result.Program->OriginalProgramFingerprint = Input.U64();
    }
    auto OptionalType = [&]() -> std::optional<TypeId>
    {
        auto Id = Input.U32();
        if (Id == UINT32_MAX)
            return {};
        if (Id > UINT16_MAX)
            Invalid("type index out of range");
        return static_cast<TypeId>(Id);
    };
    auto ConstantCount = Input.U32();
    if (ConstantCount > MaxEntries)
        Invalid("too many bytecode constants");
    Result.Program->Constants.reserve(ConstantCount);
    for (std::uint32_t I = 0; I < ConstantCount; ++I)
    {
        auto Tag = Input.U8();
        switch (Tag)
        {
        case 3:
            Result.Program->AddByte(Input.U8());
            break;
        case 0:
            Result.Program->AddNumber(std::bit_cast<double>(Input.U64()));
            break;
        case 1:
            Result.Program->AddString(Input.String());
            break;
        case 4:
        case 2:
        {
            auto Function = std::make_shared<FunctionPrototype>();
            Function->ParameterCount = Input.U32();
            Function->CaptureCount = Input.U32();
            Function->LocalCount = Input.U32();
            Function->MaxRegisters = Input.U32();
            auto DefaultCount = Input.U32();
            if (Function->ParameterCount > MaxEntries || Function->LocalCount > MaxEntries ||
                DefaultCount != Function->ParameterCount)
                Invalid("invalid bytecode function slots");
            Function->Defaults.reserve(DefaultCount);
            for (std::uint32_t J = 0; J < DefaultCount; ++J)
                Function->Defaults.push_back(ReadDefault(Input));
            if (Stripped && Tag == 2)
            {
                Function->OriginalInstructionCount = Input.U32();
                Function->EntryClearEnd = Input.U32();
                Function->VerifiedFlags = Input.U8();
                Function->SiteMask = Input.U8();
                if (Function->OriginalInstructionCount < 1 || Function->OriginalInstructionCount > 131072 ||
                    Function->EntryClearEnd > Function->MaxRegisters || Function->VerifiedFlags > 3 ||
                    Function->SiteMask > 0x3F)
                    Invalid("invalid stripped bytecode metadata");
                auto BindingCount = Input.U32();
                if (BindingCount > MaxEntries)
                    Invalid("too many export bindings");
                Function->ExportBindings.reserve(BindingCount);
                for (std::uint32_t J = 0; J < BindingCount; ++J)
                {
                    ExportBindingInfo B{Input.U32(), Input.U32(), Input.U32(), Input.U32()};
                    if (B.Pc >= Function->OriginalInstructionCount || B.AliasConst >= ConstantCount ||
                        B.MemberConst >= ConstantCount)
                        Invalid("invalid export binding metadata");
                    Function->ExportBindings.push_back(B);
                }
            }
            else
            {
                auto Count = Input.U32();
                if ((Tag == 4) != (Count == 0) || Count > 131072)
                    Invalid("invalid instruction count");
                Reader Code(Input.Raw(std::size_t(Count) * 8));
                Function->Code.reserve(Count);
                while (Count--)
                {
                    Instruction I{static_cast<Op>(Code.U8()), Code.U8(), Code.U16()};
                    switch (Bytecode::Describe(I.Code).Layout)
                    {
                    case Bytecode::Form::ABC:
                        I.BC = {Code.U16(), Code.U16()};
                        break;
                    case Bytecode::Form::ABx:
                        I.Bx = Code.U32();
                        break;
                    case Bytecode::Form::AsBx:
                        I.sBx = std::bit_cast<std::int32_t>(Code.U32());
                        break;
                    }
                    Function->Code.push_back(I);
                }
                Count = Input.U32();
                if (Count > 2 * Function->Code.size())
                    Invalid("invalid handler count");
                Reader Regions(Input.Raw(std::size_t(Count) * 16));
                while (Count--)
                {
                    HandlerRegion H{Regions.U32(), Regions.U32(), Regions.U32(), Regions.U16(), Regions.U16()};
                    Function->Handlers.push_back(H);
                }
            }
            auto N = Input.U32();
            if (N != Function->ParameterCount)
                Invalid("invalid parameter type count");
            while (N--)
                Function->ParameterTypes.push_back(Input.String());
            Function->DeclaredType = OptionalType();
            Function->DeclaredRest = OptionalType();
            const auto Proof = Input.U8();
            if (Proof > 1)
                Invalid("invalid result proof flag");
            Function->ProvenResult = Proof != 0;
            Function->ReturnType = Input.String();
            Function->RestType = Input.String();
            Result.Program->AddFunction(std::move(Function));
            if (Tag == 4)
                Result.Program->Constants.back().Type = Constant::Kind::ImportedMethod;
            break;
        }
        default:
            Invalid("invalid bytecode constant tag");
        }
    }
    Result.Initializer = Input.U32();
    Result.Program->DeclarationInitializer = Result.Initializer;
    auto FunctionCount = Input.U32();
    if (FunctionCount > MaxEntries)
        Invalid("too many named functions");
    for (std::uint32_t I = 0; I < FunctionCount; ++I)
    {
        auto Name = Input.String();
        auto Index = Input.U32();
        if (!Result.Functions.emplace(std::move(Name), Index).second)
            Invalid("duplicate named function");
    }
    auto Flag = Input.U8();
    if (Flag > 1)
        Invalid("invalid bytecode flags");
    Result.UsesQuickOperators = Flag == 1;
    auto Count = Input.U32();
    if (Count > MaxEntries)
        Invalid("invalid export count");
    Result.Exports.reserve(Count);
    for (std::uint32_t I = 0; I < Count; ++I)
        Result.Exports.push_back(Input.String());
    if (!std::is_sorted(Result.Exports.begin(), Result.Exports.end()))
        Invalid("unsorted exports");
    auto CountEntries = [&]()
    {
        auto N = Input.U32();
        if (N > MaxEntries)
            Invalid("oversized class table");
        return N;
    };
    auto Types = CountEntries();
    while (Types--)
    {
        auto& Type = Result.Program->Classes.emplace_back();
        Type.Name = Input.String();
        auto Kind = Input.U8();
        if (Kind > 1)
            Invalid("invalid type kind");
        Type.Interface = Kind != 0;
        auto Native = Input.U8();
        if (Native > 1)
            Invalid("invalid native type flag");
        if (Native)
        {
            auto& Id = Type.NativeModule.emplace();
            for (auto& B : Id.Bytes)
                B = Input.U8();
        }
        Type.ImportAlias = Input.String();
        Type.ImportName = Input.String();
        Type.ImportFingerprint = Input.U64();
        Type.DirectParent = Input.String();
        Type.InheritedFields = Input.U32();
        for (auto N = CountEntries(); N; --N)
        {
            auto Name = Input.String();
            auto Override = Input.U8();
            if (Override > 1)
                Invalid("invalid override flag");
            Type.DeclaredMethods.push_back({std::move(Name), Override != 0});
        }
        Type.DefinitionPath = Input.String();
        Type.DefinitionName = Input.String();
        Type.DefinitionFingerprint = Input.U64();
        auto Partial = Input.U8();
        if (Partial > 1)
            Invalid("invalid imported class projection");
        Type.PartialImport = Partial != 0;
        for (auto N = CountEntries(); N; --N)
            Type.Supertypes.push_back(Input.String());
        for (auto N = CountEntries(); N; --N)
        {
            auto Name = Input.String();
            auto FieldType = Input.String();
            auto Default = ReadDefault(Input);
            if (!Default)
                Invalid("missing field default");
            auto Contract = Input.U16();
            auto Flag = Input.U8();
            if (Flag > static_cast<unsigned>(FieldDefault::EmptyArray))
                Invalid("invalid field initializer");
            Type.Fields.push_back({std::move(Name), std::move(FieldType), std::move(*Default), Contract,
                                   static_cast<FieldDefault>(Flag)});
        }
        for (auto N = CountEntries(); N; --N)
            Type.BaseContracts.push_back(Input.U16());
        for (auto N = CountEntries(); N; --N)
        {
            auto Name = Input.String();
            if (!Type.MemberContracts.emplace(std::move(Name), Input.U16()).second)
                Invalid("duplicate member declaration");
        }
        for (auto* Table : {&Type.Methods, &Type.StaticMethods, &Type.MethodReferences})
        {
            for (auto N = CountEntries(); N; --N)
            {
                auto Name = Input.String();
                if (!Table->emplace(std::move(Name), Input.U32()).second)
                    Invalid("duplicate method");
            }
        }
        auto Id = Input.U32();
        if (Id != UINT32_MAX)
            Type.Constructor = Id;
        for (auto N = CountEntries(); N; --N)
        {
            auto Name = Input.String();
            auto Level = Input.U8();
            if (Level < 1 || Level > 2 ||
                !Type.Access.emplace(Name, MemberAccess{static_cast<Visibility>(Level), Input.String()}).second)
                Invalid("invalid visibility");
        }
        auto HasSignature = Input.U8();
        if (HasSignature > 1)
            Invalid("invalid class signature");
        if (HasSignature)
        {
            auto& S = Type.Signature.emplace();
            auto Strings = [&](auto& V)
            {
                for (auto N = CountEntries(); N; --N)
                    V.push_back(Input.String());
            };
            Strings(S.Parameters);
            Strings(S.Supertypes);
            for (auto N = CountEntries(); N; --N)
            {
                auto Name = Input.String();
                S.Fields.emplace(Name, Input.String());
            }
            for (auto N = CountEntries(); N; --N)
            {
                auto& M = S.Methods[Input.String()];
                Strings(M.Parameters);
                M.Result = Input.String();
                M.Rest = Input.String();
                if (Type.NativeModule || Type.Interface)
                {
                    auto Flag = Input.U8();
                    if (Flag > 1)
                        Invalid("invalid native method flag");
                    M.Static = Flag != 0;
                    for (size_t I = 0; I < M.Parameters.size(); ++I)
                        M.Defaults.push_back(ReadDefault(Input));
                }
            }
        }
    }
    for (auto N = CountEntries(); N; --N)
    {
        auto Name = Input.String();
        auto Target = Input.String();
        auto Fingerprint = Input.U64();
        if (!Result.Program->ClassAliases.emplace(Name, std::pair{Target, Fingerprint}).second)
            Invalid("duplicate imported class alias");
    }
    for (auto N = CountEntries(); N; --N)
    {
        auto& E = Result.Program->Enums.emplace_back();
        E.Name = Input.String();
        E.ImportAlias = Input.String();
        E.ImportName = Input.String();
        E.ImportFingerprint = Input.U64();
        E.DefinitionPath = Input.String();
        E.DefinitionName = Input.String();
        for (auto M = CountEntries(); M; --M)
        {
            E.Entries.push_back({Input.String(), std::bit_cast<std::int32_t>(Input.U32())});
        }
    }
    for (auto N = CountEntries(); N; --N)
    {
        TypeExpression T{static_cast<TypeKind>(Input.U8()), Input.String()};
        T.Parameter = Input.U16();
        for (auto M = Input.U16(); M; --M)
            T.Children.push_back(Input.U16());
        Result.Program->Types.push_back(std::move(T));
    }
    for (auto N = CountEntries(); N; --N)
    {
        auto Name = Input.String();
        DeclarationBinding B{static_cast<BindingKind>(Input.U8()), Input.U16()};
        if (!Result.Program->Bindings.emplace(std::move(Name), B).second)
            Invalid("duplicate declaration binding");
    }
    for (auto* Refs : {&Result.Program->FieldRefs, &Result.Program->MethodRefs})
        for (auto N = CountEntries(); N; --N)
        {
            auto& Ref = Refs->emplace_back(MemberReference{Input.U16(), Input.String()});
            if (Refs == &Result.Program->FieldRefs)
                Ref.Application = OptionalType();
        }
    for (auto N = CountEntries(); N; --N)
    {
        ImportedFunctionRef Ref{Input.String(), Input.U16(),    Input.U16(), Input.U64(),
                                Input.U16(),    OptionalType(), Input.U16()};
        auto Proof = Input.U8();
        if (Proof > 1)
            Invalid("invalid imported result proof");
        Ref.ProvenResult = Proof != 0;
        Result.Program->ImportedFunctions.push_back(std::move(Ref));
    }
    if (!Input.Done())
    {
        Invalid("trailing bytecode data");
    }
    ValidateProgram(Result);
    if (Result.Program->BytecodeStripped)
        Result.Program->SourceIdentity = Result.Program->OriginalProgramFingerprint;
    else if (!Result.Program->Classes.empty() || !Result.Program->Enums.empty())
        Result.Program->SourceIdentity = Module::Fingerprint(SerializeProgram(Result, MaxBytes));
    return Result;
}

Value CompiledProgram::Initialize(Vm& Machine) const
{
    if (!Program || !Machine.IsBuiltFrom(Program))
        throw std::invalid_argument("compiled program belongs to another VM module");
    return Machine.Run(Initializer);
}

void CompiledProgram::LoadInto(Vm& Machine, std::string Id) const
{
    if (!Program)
        throw std::invalid_argument("missing compiled module");
    auto Identity = SerializeProgram(*this);
    Machine.LoadModule(std::move(Id), Program, Exports, Identity);
}

Value CompiledProgram::InitializeModule(Vm& Machine, std::string_view Id) const
{
    if (!Program || !Machine.IsModuleBuiltFrom(Id, Program, SerializeProgram(*this)))
        throw std::invalid_argument("compiled program belongs to another VM module");
    return Machine.InitializeModule(Id, Initializer);
}

} // namespace Feather
