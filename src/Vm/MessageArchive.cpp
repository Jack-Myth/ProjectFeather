// 实现跨 VM 消息参数的对象图二进制序列化与反序列化（FTM4 格式），
// 支持循环引用、类实例/泛型类型身份指纹校验、数组、字典对象以及无指针的 ByteBuffer。
#include <algorithm>
#include <unordered_set>
#include <Feather/BinaryArchive.h>
#include <Feather/ByteBuffer.h>
#include "Internal.h"
#include "../Object/MemberTable.hpp"

namespace Feather
{
namespace
{

constexpr std::uint32_t MessageFormat = 0x344d5446; // FTM4

enum class Tag : std::uint8_t
{
    Null = 0,
    Bool = 1,
    Byte = 2,
    Number = 3,
    String = 4,
    Reference,
    Object,
    Array,
    Native,
    Instance,
};

} // namespace

// 对象图归档器：采用“先遍历建表并写出声明壳、再写根参数与成员体”的两阶段编码以支持任意环状引用。
class MessageValueArchive final
{
public:
    explicit MessageValueArchive(BinaryArchive& Archive) : Archive(Archive)
    {
    }

    void Write(const Vm& Source, std::span<const Value> Arguments)
    {
        for (const auto& Argument : Arguments)
            Track(Source, Argument);
        for (std::size_t I = 0; I < Objects.size(); ++I)
        {
            if (!Objects[I].IsScriptObject())
                continue;
            const auto* Object = Objects[I].AsScriptObject();
            Object->VisitReferences(
                [&](VmValue Data)
                {
                    if (Data.IsScriptObject() || Data.IsNativeObject())
                        Track(Source, Vm::ExportValue(Data));
                });
        }

        auto Format = MessageFormat;
        Archive.Access(Format);
        WriteCount(Arguments.size());
        WriteCount(Objects.size());
        for (const auto& Object : Objects)
            WriteDeclaration(Source, Object);
        for (const auto& Argument : Arguments)
            WriteValue(Source, Argument);
        for (const auto& Item : Objects)
        {
            if (!Item.IsScriptObject())
                continue;
            const auto* Object = Item.AsScriptObject();
            if (Object->IsArray())
            {
                WriteCount(Object->Elements().Size);
                for (size_t I = 0; I < Object->Elements().Size; ++I)
                    WriteValue(Source, Vm::ExportValue(Object->Elements().Get(I)));
            }
            else if (Object->Shape)
            {
                WriteCount(Object->Shape->FieldSlots.size());
                for (const auto& [Key, Slot] : Object->Shape->FieldSlots)
                {
                    WriteValue(Source,
                               Key.Type == ValueType::String ? Value::String(Key.Text) : Value::Number(Key.Number));
                    WriteValue(Source, Vm::ExportValue(Object->ReadSlot(Slot)));
                }
            }
            else
            {
                WriteCount(Object->Members()->Count);
                Object->Members()->ForEach(
                    [&](VmValue Key, VmValue Data)
                    {
                        WriteValue(Source, Vm::ExportValue(Key));
                        WriteValue(Source, Vm::ExportValue(Data));
                    });
            }
        }
    }

    // 反序列化前先为所有对象创建空壳并挂入 VM GC 根，防止后续分配触发 GC 回收未完成填充的对象。
    std::vector<Value> Read(Vm& Target)
    {
        std::uint32_t Format = 0;
        Archive.Access(Format);
        if (Format != MessageFormat)
            throw std::invalid_argument("invalid message archive format");
        const auto ArgumentCount = ReadCount();
        const auto ObjectCount = ReadCount();

        // 在解析引用前先创建所有对象壳；分配过程中可能随时触发 GC。
        std::vector<RootHandle> Roots;
        Objects.reserve(ObjectCount);
        for (std::uint32_t I = 0; I < ObjectCount; ++I)
        {
            auto Object = ReadDeclaration(Target);
            if (Object.IsScriptObject())
                Roots.push_back(Target.AddToRoot(Object));
            Objects.push_back(std::move(Object));
        }
        if (ArgumentCount > Archive.Remaining())
            throw std::invalid_argument("invalid message argument count");
        std::vector<Value> Arguments;
        Arguments.reserve(ArgumentCount);
        for (std::uint32_t I = 0; I < ArgumentCount; ++I)
            Arguments.push_back(ReadValue(Target));
        for (const auto& Item : Objects)
        {
            if (!Item.IsScriptObject())
                continue;
            auto* Object = Item.AsScriptObject();
            const auto Count = ReadCount();
            if (Object->GetClassModule() &&
                Count != Object->GetClassModule()->Classes[Object->GetClassIndex()].Fields.size())
                throw std::invalid_argument("message class field count mismatch");
            if (Object->IsArray())
            {
                for (std::uint32_t I = 0; I < Count; ++I)
                    Object->AppendArray(ReadValue(Target));
            }
            else
            {
                std::unordered_set<std::string> ClassFields;
                for (std::uint32_t I = 0; I < Count; ++I)
                {
                    auto Key = ReadValue(Target);
                    bool Duplicate = Object->GetClassModule() ? Key.GetType() != ValueType::String ||
                                                                    !ClassFields.insert(Key.AsString()).second
                                                              : Object->GetRaw(Key).has_value();
                    if (Duplicate)
                        throw std::invalid_argument("invalid or duplicate message object key");
                    auto Stored = Object->SetRaw(Key, ReadValue(Target));
                    if (Stored.IsError())
                        throw std::invalid_argument("invalid message field: " +
                                                    static_cast<ErrorObject*>(Stored.AsObject())->GetMessage());
                }
            }
        }
        if (Archive.Remaining() != 0)
            throw std::invalid_argument("trailing message archive data");
        return Arguments;
    }

private:
    void Track(const Vm& Source, const Value& Input)
    {
        if (Input.GetType() != ValueType::Object)
            return;
        Source.ValidateOwnedValue(Input);
        if (Ids.contains(Input.AsObject()))
            return;
        Ids.emplace(Input.AsObject(), CheckedCount(Objects.size()));
        Objects.push_back(Input);
    }

    void WriteDeclaration(const Vm& Source, const Value& Input)
    {
        if (Input.IsScriptObject())
        {
            auto* Object = Input.AsScriptObject();
            if (auto Owner = Object->GetClassModule())
            {
                WriteTag(Tag::Instance);
                WriteType(Source, *Object->InstanceType, 0);
                return;
            }
            if (Object->IsArray())
            {
                WriteTag(Tag::Array);
                WriteType(Source, *Object->ArrayElementType(), 0);
            }
            else
                WriteTag(Tag::Object);
            return;
        }
        const auto* Buffer = ByteBufferData(Input);
        const auto& Native = Input.AsNativeObject();
        if (!Buffer || static_cast<ByteBufferView*>(Native.get())->PointerFields ||
            (Native->GcVisibleMembers && !Native->GcVisibleMembers->empty()))
            throw std::invalid_argument("object type is not supported by message archives");
        const auto& Id = Native->GetNativeObjectType()->GetId();
        WriteTag(Tag::Native);
        for (auto Byte : Id.Module.Bytes)
            Archive.Access(Byte);
        Archive.WriteBytes(Id.Name);
        Archive.WriteBytes(*Buffer);
    }

    // 递归序列化 TypeDescriptor（限制深度 64）：为脚本类/枚举附带模块 ID、源码指纹与字节码身份校验信息。
    void WriteType(const Vm& Source, const TypeDescriptor& T, unsigned Depth)
    {
        if (Depth >= 64)
            throw std::invalid_argument("message type too deep");
        auto Kind = static_cast<std::uint8_t>(T.Kind);
        Archive.Access(Kind);
        Archive.WriteBytes(T.Name);
        std::uint8_t Origin = T.Native ? 2 : T.Owner ? 1 : 0;
        Archive.Access(Origin);
        if (T.Native)
        {
            for (auto B : T.Native->GetId().Module.Bytes)
                Archive.Access(B);
        }
        else if (T.Owner)
        {
            std::string Id;
            std::string_view Identity;
            auto Fingerprint = T.Owner->SourceIdentity.value_or(0);
            if (T.Owner != Source.Program.get())
            {
                const auto& M = *Source.ModuleByProgram.at(T.Owner);
                if (!M.Identity)
                    throw std::invalid_argument("missing class module identity");
                Id = M.Id;
                Identity = {reinterpret_cast<const char*>(M.Identity->data()), M.Identity->size()};
            }
            else if (!T.Owner->SourceIdentity)
                throw std::invalid_argument("missing entry class identity");
            Archive.WriteBytes(Id);
            Archive.Access(Fingerprint);
            Archive.WriteBytes(Identity);
        }
        WriteCount(T.Children.size());
        for (auto* Child : T.Children)
            WriteType(Source, *Child, Depth + 1);
    }

    // 反序列化并严格校验 TypeDescriptor：核对目标 VM 中的原生类型或模块身份指纹、声明存在性与泛型参数个数。
    const TypeDescriptor* ReadType(Vm& Target, unsigned Depth)
    {
        if (Depth >= 64)
            throw std::invalid_argument("message type too deep");
        std::uint8_t Kind = 0, Origin = 0;
        Archive.Access(Kind);
        TypeDescriptor T{static_cast<TypeKind>(Kind)};
        Archive.Access(T.Name);
        Archive.Access(Origin);
        if (T.Kind > TypeKind::Qualified || T.Kind == TypeKind::TypeParam || Origin > 2 ||
            (Origin && T.Kind != TypeKind::DeclRef))
            throw std::invalid_argument("invalid message type");
        if (Origin == 2)
        {
            NativeTypeId Id{{}, T.Name};
            for (auto& B : Id.Module.Bytes)
                Archive.Access(B);
            T.Native = Target.FindNativeObjectType(Id);
            if (!T.Native)
                throw std::invalid_argument("missing native type in message");
        }
        else if (Origin == 1)
        {
            std::string Id, Identity;
            std::uint64_t Fingerprint = 0;
            Archive.Access(Id);
            Archive.Access(Fingerprint);
            Archive.Access(Identity);
            auto Owner = Target.Program;
            if (!Id.empty())
            {
                auto M = Target.LoadedModules.find(Id);
                if (M == Target.LoadedModules.end() || !M->second->Identity ||
                    !std::ranges::equal(Identity, *M->second->Identity, {},
                                        [](char B) { return static_cast<std::uint8_t>(B); }))
                    throw std::invalid_argument("class module identity mismatch");
                Owner = M->second->Program;
            }
            else if (!Identity.empty())
                throw std::invalid_argument("invalid entry class identity");
            if (Owner->SourceIdentity != Fingerprint)
                throw std::invalid_argument("entry class identity mismatch");
            T.Owner = Owner.get();
            if (std::ranges::find(Owner->Classes, T.Name, &ClassLayout::Name) == Owner->Classes.end() &&
                std::ranges::find(Owner->Enums, T.Name, &EnumLayout::Name) == Owner->Enums.end())
                throw std::invalid_argument("unknown message type declaration");
        }
        auto Count = ReadCount();
        if (Count > UINT16_MAX || (T.Kind == TypeKind::Apply               ? Count < 2
                                   : T.Kind == TypeKind::FunctionSignature ? !Count
                                   : T.Kind == TypeKind::Qualified         ? Count != 1
                                                                           : Count != 0))
            throw std::invalid_argument("invalid message type arguments");
        while (Count--)
            T.Children.push_back(ReadType(Target, Depth + 1));
        if (T.Owner)
            return Target.DeclarationType(*T.Owner, T.Name);
        if (T.Kind == TypeKind::Apply)
        {
            const auto& Base = *T.Children.front();
            if (Base.Kind != TypeKind::DeclRef)
                throw std::invalid_argument("invalid message applied type");
            if (Base.Owner)
            {
                if (Base.ClassIndex == UINT32_MAX)
                    throw std::invalid_argument("invalid message type arity");
                const auto& C = Base.Owner->Classes.at(Base.ClassIndex);
                if (!C.Signature || C.Signature->Parameters.size() != T.Children.size() - 1)
                    throw std::invalid_argument("invalid message type arity");
            }
        }
        return &*Target.Descriptors.insert(std::move(T)).first;
    }

    Value ReadDeclaration(Vm& Target)
    {
        switch (ReadTag())
        {
        case Tag::Instance:
        {
            auto* Type = ReadType(Target, 0);
            auto* Definition = Type->Base().Owner;
            if (!Definition)
                throw std::invalid_argument("invalid message class");
            auto Owner =
                Definition == Target.Program.get() ? Target.Program : Target.ModuleByProgram.at(Definition)->Program;
            if (Type->Base().ClassIndex == UINT32_MAX)
                throw std::invalid_argument("unknown message class");
            return Value::FromScript(Target.CreateInstance(Owner, Type->Base().ClassIndex, Type));
        }
        case Tag::Object:
            return Value::FromScript(Target.CreateScriptObject());
        case Tag::Array:
        {
            return Value::FromScript(Target.CreateArray(ReadType(Target, 0)));
        }
        case Tag::Native:
        {
            NativeTypeId Id;
            for (auto& Byte : Id.Module.Bytes)
                Archive.Access(Byte);
            Archive.Access(Id.Name);
            if (Id != ByteBufferLibrary::GetTypeId())
                throw std::invalid_argument("unknown native type in message archive");
            std::string Bytes;
            Archive.Access(Bytes);
            return ByteBufferLibrary(Target).Create(std::move(Bytes));
        }
        default:
            throw std::invalid_argument("invalid message object declaration");
        }
    }

    void WriteValue(const Vm& Source, const Value& Input)
    {
        switch (Input.GetType())
        {
        case ValueType::Null:
            WriteTag(Tag::Null);
            break;
        case ValueType::Bool:
        {
            WriteTag(Tag::Bool);
            auto Data = Input.AsBool();
            Archive.Access(Data);
            break;
        }
        case ValueType::Byte:
        {
            WriteTag(Tag::Byte);
            auto Data = Input.AsByte();
            Archive.Access(Data);
            break;
        }
        case ValueType::Number:
        {
            WriteTag(Tag::Number);
            auto Data = Input.AsNumber();
            Archive.Access(Data);
            break;
        }
        case ValueType::String:
            WriteTag(Tag::String);
            Archive.WriteBytes(Input.AsString());
            break;
        case ValueType::Object:
        {
            WriteTag(Tag::Reference);
            auto Id = Ids.at(Input.AsObject());
            Archive.Access(Id);
            break;
        }
        }
    }

    Value ReadValue(Vm& Target)
    {
        switch (ReadTag())
        {
        case Tag::Null:
            return {};
        case Tag::Bool:
        {
            bool Data = false;
            Archive.Access(Data);
            return Value::Bool(Data);
        }
        case Tag::Byte:
        {
            std::uint8_t Data = 0;
            Archive.Access(Data);
            return Value::Byte(Data);
        }
        case Tag::Number:
        {
            double Data = 0;
            Archive.Access(Data);
            return Value::Number(Data);
        }
        case Tag::String:
        {
            std::string Data;
            Archive.Access(Data);
            return Value::String(std::move(Data));
        }
        case Tag::Reference:
        {
            std::uint32_t Id = 0;
            Archive.Access(Id);
            if (Id >= Objects.size())
                throw std::invalid_argument("invalid message object reference");
            return Objects[Id];
        }
        default:
            throw std::invalid_argument("unknown message value type");
        }
    }

    void WriteTag(Tag Type)
    {
        auto Byte = static_cast<std::uint8_t>(Type);
        Archive.Access(Byte);
    }

    Tag ReadTag()
    {
        std::uint8_t Byte = 0;
        Archive.Access(Byte);
        return static_cast<Tag>(Byte);
    }

    static std::uint32_t CheckedCount(std::size_t Count)
    {
        if (Count > std::numeric_limits<std::uint32_t>::max())
            throw std::invalid_argument("message archive has too many entries");
        return static_cast<std::uint32_t>(Count);
    }

    void WriteCount(std::size_t Count)
    {
        auto Field = CheckedCount(Count);
        Archive.Access(Field);
    }

    std::uint32_t ReadCount()
    {
        std::uint32_t Count = 0;
        Archive.Access(Count);
        if (Count > Archive.Remaining())
            throw std::invalid_argument("invalid message entry count");
        return Count;
    }

    BinaryArchive& Archive;
    std::vector<Value> Objects;
    std::unordered_map<const Object*, std::uint32_t> Ids;
};

std::vector<std::uint8_t> Vm::SerializeArguments(std::span<const Value> Arguments) const
{
    BinaryArchive Archive;
    MessageValueArchive(Archive).Write(*this, Arguments);
    return std::move(Archive).Finish();
}

std::vector<Value> Vm::DeserializeArguments(std::span<const std::uint8_t> Bytes)
{
    BinaryArchive Archive(Bytes);
    return MessageValueArchive(Archive).Read(*this);
}

} // namespace Feather
