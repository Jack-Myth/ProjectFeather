// 独立调试符号镜像的序列化、CRC32 完整性校验、字节码指纹匹配与原子附加实现。
#include <Feather/Program.h>
#include <Feather/Utf8.hpp>

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace Feather
{
namespace
{

constexpr std::uint8_t Magic[8] = {'F', 'T', 'H', 'R', 'R', 'S', 0, 0};
constexpr std::uint16_t FormatVersion = 4;
constexpr std::uint32_t MaxFunctions = 65'536;

[[noreturn]] void Invalid(const char* Message)
{
    throw std::invalid_argument(Message);
}

// 标准 IEEE 802.3 CRC32 校验和，用于验证符号镜像完整性。
std::uint32_t Checksum(std::span<const std::uint8_t> Bytes)
{
    std::uint32_t Crc = 0xffff'ffffu;
    for (auto Byte : Bytes)
    {
        Crc ^= Byte;
        for (unsigned Bit = 0; Bit < 8; ++Bit)
            Crc = (Crc >> 1) ^ ((Crc & 1) ? 0xedb8'8320u : 0u);
    }
    return ~Crc;
}

class Writer
{
public:
    explicit Writer(std::size_t MaxBytes) : MaxBytes(MaxBytes)
    {
    }

    void U8(std::uint8_t Value)
    {
        if (Data.size() >= MaxBytes)
            Invalid("symbol size limit exceeded");
        Data.push_back(Value);
    }

    void U16(std::uint16_t Value)
    {
        for (unsigned I = 0; I < 2; ++I)
            U8(static_cast<std::uint8_t>(Value >> (8 * I)));
    }

    void U32(std::uint32_t Value)
    {
        for (unsigned I = 0; I < 4; ++I)
            U8(static_cast<std::uint8_t>(Value >> (8 * I)));
    }

    void U64(std::uint64_t Value)
    {
        for (unsigned I = 0; I < 8; ++I)
            U8(static_cast<std::uint8_t>(Value >> (8 * I)));
    }

    void String(std::string_view Value)
    {
        if (Value.size() > std::numeric_limits<std::uint32_t>::max())
            Invalid("symbol string too large");
        U32(static_cast<std::uint32_t>(Value.size()));
        for (unsigned char Byte : Value)
            U8(Byte);
    }

    void MagicBytes()
    {
        for (auto Byte : Magic)
            U8(Byte);
    }

    void PatchU32(std::size_t At, std::uint32_t Value)
    {
        for (unsigned I = 0; I < 4; ++I)
            Data[At + I] = Value >> (8 * I);
    }

    std::size_t Size() const
    {
        return Data.size();
    }

    std::span<const std::uint8_t> View() const
    {
        return Data;
    }

    std::vector<std::uint8_t> Finish() &&
    {
        return std::move(Data);
    }

private:
    std::size_t MaxBytes;
    std::vector<std::uint8_t> Data;
};

class Reader
{
public:
    explicit Reader(std::span<const std::uint8_t> Bytes) : Bytes(Bytes)
    {
    }

    std::uint8_t U8()
    {
        Require(1);
        return Bytes[Position++];
    }

    std::uint16_t U16()
    {
        std::uint16_t Result = 0;
        for (unsigned I = 0; I < 2; ++I)
            Result |= std::uint16_t(U8()) << (8 * I);
        return Result;
    }

    std::uint32_t U32()
    {
        std::uint32_t Result = 0;
        for (unsigned I = 0; I < 4; ++I)
            Result |= std::uint32_t(U8()) << (8 * I);
        return Result;
    }

    std::uint64_t U64()
    {
        std::uint64_t Result = 0;
        for (unsigned I = 0; I < 8; ++I)
            Result |= std::uint64_t(U8()) << (8 * I);
        return Result;
    }

    std::string String()
    {
        auto Count = U32();
        Require(Count);
        std::string Result(reinterpret_cast<const char*>(Bytes.data() + Position), Count);
        Position += Count;
        ValidateUtf8(Result);
        return Result;
    }

    bool Done() const
    {
        return Position == Bytes.size();
    }

private:
    void Require(std::size_t Count) const
    {
        if (Count > Bytes.size() - Position)
            Invalid("truncated symbol artifact");
    }

    std::span<const std::uint8_t> Bytes;
    std::size_t Position = 0;
};

std::uint32_t Narrow(std::size_t Value)
{
    if (Value > std::numeric_limits<std::uint32_t>::max())
        Invalid("symbol field too large");
    return static_cast<std::uint32_t>(Value);
}

std::vector<std::uint32_t> FunctionIndices(const Module& Program)
{
    std::vector<std::uint32_t> Result;
    for (std::size_t I = 0; I < Program.Constants.size(); ++I)
        if (Program.Constants[I].Type == Constant::Kind::Function)
            Result.push_back(Narrow(I));
    if (Result.size() > MaxFunctions)
        Invalid("too many symbol functions");
    return Result;
}

} // namespace

bool CompiledProgram::HasDebugSymbols() const
{
    return std::ranges::any_of(Program->Constants,
                               [](const auto& C)
                               {
                                   return C.Type == Constant::Kind::Function &&
                                          (!C.Function->DebugName.empty() || !C.Function->Locations.empty() ||
                                           !C.Function->LocalVariables.empty());
                               });
}

// 导出与当前字节码指纹绑定的调试符号镜像（函数名、源码位置表、局部变量生命周期及末尾 CRC32）。
std::vector<std::uint8_t> SerializeSymbols(const CompiledProgram& Input, std::size_t MaxBytes)
{
    auto ProgramBytes = SerializeProgram(Input);
    const bool Empty = !Input.HasDebugSymbols();
    auto Functions = Empty ? std::vector<std::uint32_t>{} : FunctionIndices(*Input.Program);
    Writer Output(MaxBytes);
    Output.MagicBytes();
    Output.U16(FormatVersion);
    Output.U16(Empty ? 1 : 0);
    Output.U32(0); // 负载长度（包含末尾 4 字节 CRC32 校验和），写入完成后回填。
    Output.U32(Narrow(ProgramBytes.size()));
    Output.U64(Module::Fingerprint(ProgramBytes));
    Output.U32(Narrow(Functions.size()));
    for (auto Index : Functions)
    {
        const auto& Function = *Input.Program->Constants[Index].Function;
        Output.U32(Index);
        Output.String(Function.DebugName);
        Output.U32(Narrow(Function.Locations.size()));
        for (const auto& Entry : Function.Locations)
        {
            Output.U32(Narrow(Entry.Source.ByteOffset));
            Output.U32(Narrow(Entry.Source.Line));
            Output.U32(Narrow(Entry.Source.Column));
            Output.U8(Entry.Breakable ? 1 : 0);
        }
        Output.U32(Narrow(Function.LocalVariables.size()));
        for (const auto& Variable : Function.LocalVariables)
        {
            Output.U32(Variable.Slot);
            Output.U32(Narrow(Variable.StartPc));
            Output.U32(Narrow(Variable.EndPc));
            Output.String(Variable.Name);
        }
    }
    auto PayloadSize = Narrow(Output.Size() - 16 + 4);
    Output.PatchU32(12, PayloadSize);
    Output.U32(Checksum(Output.View()));
    return std::move(Output).Finish();
}

// 校验符号镜像的 CRC32 与字节码指纹，并将调试符号安全附加（或按空符号标志清除）到目标程序。
void AttachSymbols(CompiledProgram& Input, std::span<const std::uint8_t> Bytes, std::size_t MaxBytes)
{
    if (Bytes.size() > MaxBytes)
        Invalid("symbol size limit exceeded");
    if (Bytes.size() < 36)
        Invalid("truncated symbol artifact");
    auto Payload = Bytes.first(Bytes.size() - 4);
    Reader Tail(Bytes.last(4));
    if (Checksum(Payload) != Tail.U32())
        Invalid("symbol checksum mismatch");
    Reader Source(Payload);
    for (auto Byte : Magic)
        if (Source.U8() != Byte)
            Invalid("invalid symbol magic");
    if (Source.U16() != FormatVersion)
        Invalid("unsupported symbol format version");
    std::uint32_t ExpectedSize = 0;
    std::uint64_t ExpectedFingerprint = 0;
    if (Input.Program->BytecodeStripped)
    {
        ExpectedSize = Input.Program->OriginalProgramSize;
        ExpectedFingerprint = Input.Program->OriginalProgramFingerprint;
    }
    else
    {
        auto ProgramBytes = SerializeProgram(Input);
        ExpectedSize = Narrow(ProgramBytes.size());
        ExpectedFingerprint = Module::Fingerprint(ProgramBytes);
    }
    auto Flags = Source.U16();
    if (Flags > 1)
        Invalid("invalid symbol flags");
    if (Source.U32() != Bytes.size() - 16)
        Invalid("invalid symbol payload size");
    if (Source.U32() != ExpectedSize || Source.U64() != ExpectedFingerprint)
        Invalid("symbols do not match bytecode");
    if (Flags == 1)
    {
        if (Source.U32() != 0 || !Source.Done())
            Invalid("invalid empty symbol table");
        std::vector<std::pair<size_t, std::shared_ptr<FunctionPrototype>>> Cleared;
        for (size_t I = 0; I < Input.Program->Constants.size(); ++I)
        {
            const auto& Item = Input.Program->Constants[I];
            if (Item.Type != Constant::Kind::Function)
                continue;
            const auto& F = *Item.Function;
            if (F.DebugName.empty() && F.Locations.empty() && F.LocalVariables.empty())
                continue;
            auto Copy = std::make_shared<FunctionPrototype>(F);
            Copy->DebugName.clear();
            Copy->Locations.clear();
            Copy->LocalVariables.clear();
            Cleared.emplace_back(I, std::move(Copy));
        }
        for (auto& [Index, F] : Cleared)
            Input.Program->Constants[Index].Function = std::move(F);
        return;
    }
    auto Indices = FunctionIndices(*Input.Program);
    if (Source.U32() != Indices.size())
        Invalid("symbol function count mismatch");

    struct FunctionSymbols
    {
        std::string Name;
        std::vector<InstructionLocation> Locations;
        std::vector<LocalVariableInfo> Locals;
    };

    std::vector<FunctionSymbols> Pending;
    Pending.reserve(Indices.size());
    for (auto Index : Indices)
    {
        if (Source.U32() != Index)
            Invalid("invalid symbol function index");
        auto& Symbols = Pending.emplace_back();
        Symbols.Name = Source.String();
        auto Count = Source.U32();
        if (Count > Input.Program->Constants[Index].Function->InstructionCount())
            Invalid("symbol location count exceeds code size");
        Symbols.Locations.reserve(Count);
        for (std::uint32_t I = 0; I < Count; ++I)
        {
            InstructionLocation Entry;
            Entry.Pc = I;
            Entry.Source.ByteOffset = Source.U32();
            Entry.Source.Line = Source.U32();
            Entry.Source.Column = Source.U32();
            auto Breakable = Source.U8();
            if (Breakable > 1)
                Invalid("invalid symbol breakable flag");
            Entry.Breakable = Breakable != 0;
            Symbols.Locations.push_back(Entry);
        }
        auto LocalCount = Source.U32();
        if (LocalCount > Input.Program->Constants[Index].Function->LocalCount)
            Invalid("symbol local variable count exceeds local slots");
        Symbols.Locals.reserve(LocalCount);
        for (std::uint32_t I = 0; I < LocalCount; ++I)
        {
            LocalVariableInfo Variable;
            Variable.Slot = Source.U32();
            Variable.StartPc = Source.U32();
            Variable.EndPc = Source.U32();
            Variable.Name = Source.String();
            Symbols.Locals.push_back(std::move(Variable));
        }
    }
    if (!Source.Done())
        Invalid("trailing symbol data");

    // 先在独立模块副本上写入并验证，避免验证失败时污染调用方共享的函数原型。
    Module Trial = *Input.Program;
    for (std::size_t I = 0; I < Indices.size(); ++I)
    {
        auto Index = Indices[I];
        auto Prototype = std::make_shared<FunctionPrototype>(*Trial.Constants[Index].Function);
        Prototype->DebugName = std::move(Pending[I].Name);
        Prototype->Locations = std::move(Pending[I].Locations);
        Prototype->LocalVariables = std::move(Pending[I].Locals);
        Trial.Constants[Index].Function = std::move(Prototype);
    }
    Trial.Validate();
    for (auto Index : Indices)
        Input.Program->Constants[Index].Function = std::move(Trial.Constants[Index].Function);
}

} // namespace Feather
