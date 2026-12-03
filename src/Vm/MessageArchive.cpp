#include <algorithm>
#include <unordered_set>
#include <Feather/BinaryArchive.hpp>
#include <Feather/ByteBuffer.hpp>
#include "Internal.hpp"

namespace Feather {
namespace {

constexpr std::uint32_t MessageFormat = 0x324d5446; // FTM2

enum class Tag : std::uint8_t {
    Null = 0, Bool = 1, Byte = 2, Number = 3, String = 4,
    Reference, Object, Array, Native, Instance,
};

} // namespace

class MessageValueArchive final {
public:
    explicit MessageValueArchive(BinaryArchive& Archive) : Archive(Archive) {}

    void Write(const Vm& Source, std::span<const Value> Arguments) {
        for (const auto& Argument : Arguments) Track(Source, Argument);
        for (std::size_t I = 0; I < Objects.size(); ++I) {
            if (!Objects[I].IsScriptObject()) continue;
            const auto* Object = Objects[I].AsScriptObject();
            for (const auto& Data : Object->Slots.Values()) Track(Source, Vm::ExportValue(Data));
            if (Object->Members)
                for (const auto& [_, Data] : *Object->Members) Track(Source, Vm::ExportValue(Data));
            if (Object->Elements) for (auto Element : *Object->Elements) Track(Source, Vm::ExportValue(Element));
        }

        auto Format = MessageFormat;
        Archive.Access(Format);
        WriteCount(Arguments.size());
        WriteCount(Objects.size());
        for (const auto& Object : Objects) WriteDeclaration(Source, Object);
        for (const auto& Argument : Arguments) WriteValue(Source, Argument);
        for (const auto& Item : Objects) {
            if (!Item.IsScriptObject()) continue;
            const auto* Object = Item.AsScriptObject();
            if (Object->IsArray()) {
                const auto& Elements = *Object->Elements;
                WriteCount(Elements.size());
                for (const auto& Element : Elements) WriteValue(Source, Vm::ExportValue(Element));
            } else if (Object->Shape) {
                WriteCount(Object->Shape->FieldSlots.size());
                for (const auto& [Key, Slot] : Object->Shape->FieldSlots) {
                    WriteValue(Source, Key.Type == ValueType::String ? Value::String(Key.Text)
                                                                   : Value::Number(Key.Number));
                    WriteValue(Source, Vm::ExportValue(Object->Slots.Data[Slot]));
                }
            } else {
                WriteCount(Object->Members->size());
                for (const auto& [Key, Data] : *Object->Members) {
                    WriteValue(Source, Key.Type == ValueType::String ? Value::String(Key.Text)
                                                                   : Value::Number(Key.Number));
                    WriteValue(Source, Vm::ExportValue(Data));
                }
            }
        }
    }

    std::vector<Value> Read(Vm& Target) {
        std::uint32_t Format = 0;
        Archive.Access(Format);
        if (Format != MessageFormat) throw std::invalid_argument("invalid message archive format");
        const auto ArgumentCount = ReadCount();
        const auto ObjectCount = ReadCount();

        // Create every shell before resolving references. GC may run while allocating.
        std::vector<RootHandle> Roots;
        Objects.reserve(ObjectCount);
        for (std::uint32_t I = 0; I < ObjectCount; ++I) {
            auto Object = ReadDeclaration(Target);
            if (Object.IsScriptObject()) Roots.push_back(Target.AddToRoot(Object));
            Objects.push_back(std::move(Object));
        }
        if (ArgumentCount > Archive.Remaining())
            throw std::invalid_argument("invalid message argument count");
        std::vector<Value> Arguments;
        Arguments.reserve(ArgumentCount);
        for (std::uint32_t I = 0; I < ArgumentCount; ++I) Arguments.push_back(ReadValue(Target));
        for (const auto& Item : Objects) {
            if (!Item.IsScriptObject()) continue;
            auto* Object = Item.AsScriptObject();
            const auto Count = ReadCount();
            if (Object->GetClassModule() && Count != Object->GetClassModule()->Classes[Object->ClassIndex].Fields.size())
                throw std::invalid_argument("message class field count mismatch");
            if (Object->IsArray()) {
                for (std::uint32_t I = 0; I < Count; ++I) Object->AppendArray(ReadValue(Target));
            } else {
                std::unordered_set<std::string> ClassFields;
                for (std::uint32_t I = 0; I < Count; ++I) {
                    auto Key = ReadValue(Target);
                    bool Duplicate = Object->GetClassModule()
                        ? Key.GetType() != ValueType::String || !ClassFields.insert(Key.AsString()).second
                        : Object->GetRaw(Key).has_value();
                    if (Duplicate || Object->SetRaw(Key, ReadValue(Target)).IsError())
                        throw std::invalid_argument("invalid or duplicate message object key");
                }
            }
        }
        if (Archive.Remaining() != 0) throw std::invalid_argument("trailing message archive data");
        return Arguments;
    }

private:
    void Track(const Vm& Source, const Value& Input) {
        if (Input.GetType() != ValueType::Object) return;
        Source.ValidateOwnedValue(Input);
        if (Ids.contains(Input.AsObject())) return;
        Ids.emplace(Input.AsObject(), CheckedCount(Objects.size()));
        Objects.push_back(Input);
    }

    void WriteDeclaration(const Vm& Source, const Value& Input) {
        if (Input.IsScriptObject()) {
            auto* Object = Input.AsScriptObject();
            if (auto Owner = Object->GetClassModule()) {
                WriteTag(Tag::Instance);
                std::string ModuleId;
                std::string_view Identity;
                if (Owner != Source.Program.get()) {
                    const auto& Module = *Source.ModuleByProgram.at(Owner);
                    if (!Module.Identity) throw std::invalid_argument("missing class module identity");
                    ModuleId = Module.Id;
                    Identity = {reinterpret_cast<const char*>(Module.Identity->data()), Module.Identity->size()};
                }
                if (ModuleId.empty()) {
                    if (!Owner->SourceIdentity) throw std::invalid_argument("missing entry class identity");
                    auto Id = *Owner->SourceIdentity; Archive.Access(Id);
                } else { std::uint64_t Empty = 0; Archive.Access(Empty); }
                Archive.WriteBytes(ModuleId);
                Archive.WriteBytes(Identity);
                Archive.WriteBytes(Owner->Classes[Object->GetClassIndex()].Name);
                return;
            }
            WriteTag(Input.AsScriptObject()->IsArray() ? Tag::Array : Tag::Object);
            return;
        }
        const auto* Buffer = ByteBufferData(Input);
        const auto& Native = Input.AsNativeObject();
        if (!Buffer || static_cast<ByteBufferView*>(Native.get())->PointerFields || !Native->GcVisibleMembers.empty())
            throw std::invalid_argument("object type is not supported by message archives");
        const auto& Id = Native->GetNativeObjectType()->GetId();
        WriteTag(Tag::Native);
        for (auto Byte : Id.Module.Bytes) Archive.Access(Byte);
        Archive.WriteBytes(Id.Name);
        Archive.WriteBytes(*Buffer);
    }

    Value ReadDeclaration(Vm& Target) {
        switch (ReadTag()) {
        case Tag::Instance: {
            std::string ModuleId, Identity, Name;
            std::uint64_t EntryIdentity = 0; Archive.Access(EntryIdentity);
            Archive.Access(ModuleId); Archive.Access(Identity); Archive.Access(Name);
            auto Owner = Target.Program;
            if (!ModuleId.empty()) {
                auto It = Target.LoadedModules.find(ModuleId);
                if (It == Target.LoadedModules.end() || !It->second->Identity ||
                    Identity.size() != It->second->Identity->size() ||
                    !std::equal(Identity.begin(), Identity.end(), It->second->Identity->begin(),
                        [](char A, std::uint8_t B) { return static_cast<std::uint8_t>(A) == B; }))
                    throw std::invalid_argument("class module identity mismatch");
                Owner = It->second->Program;
            } else if (!Identity.empty() || Owner->SourceIdentity != EntryIdentity) throw std::invalid_argument("entry class identity mismatch");
            auto It = std::find_if(Owner->Classes.begin(), Owner->Classes.end(),
                [&](const auto& C) { return C.Name == Name && !C.Interface; });
            if (It == Owner->Classes.end()) throw std::invalid_argument("unknown message class");
            return Value::FromScript(Target.CreateInstance(Owner, static_cast<std::uint32_t>(It - Owner->Classes.begin())));
        }
        case Tag::Object: return Value::FromScript(Target.CreateScriptObject());
        case Tag::Array: return Value::FromScript(Target.CreateArray());
        case Tag::Native: {
            NativeTypeId Id;
            for (auto& Byte : Id.Module.Bytes) Archive.Access(Byte);
            Archive.Access(Id.Name);
            if (Id != ByteBufferLibrary::GetTypeId())
                throw std::invalid_argument("unknown native type in message archive");
            std::string Bytes;
            Archive.Access(Bytes);
            return ByteBufferLibrary(Target).Create(std::move(Bytes));
        }
        default: throw std::invalid_argument("invalid message object declaration");
        }
    }

    void WriteValue(const Vm& Source, const Value& Input) {
        switch (Input.GetType()) {
        case ValueType::Null: WriteTag(Tag::Null); break;
        case ValueType::Bool: {
            WriteTag(Tag::Bool);
            auto Data = Input.AsBool(); Archive.Access(Data); break;
        }
        case ValueType::Byte: {
            WriteTag(Tag::Byte);
            auto Data = Input.AsByte(); Archive.Access(Data); break;
        }
        case ValueType::Number: {
            WriteTag(Tag::Number);
            auto Data = Input.AsNumber(); Archive.Access(Data); break;
        }
        case ValueType::String:
            WriteTag(Tag::String); Archive.WriteBytes(Input.AsString()); break;
        case ValueType::Object: {
            WriteTag(Tag::Reference);
            auto Id = Ids.at(Input.AsObject()); Archive.Access(Id); break;
        }
        }
    }

    Value ReadValue(Vm& Target) {
        switch (ReadTag()) {
        case Tag::Null: return {};
        case Tag::Bool: {
            bool Data = false; Archive.Access(Data); return Value::Bool(Data);
        }
        case Tag::Byte: {
            std::uint8_t Data = 0; Archive.Access(Data); return Value::Byte(Data);
        }
        case Tag::Number: {
            double Data = 0; Archive.Access(Data); return Value::Number(Data);
        }
        case Tag::String: {
            std::string Data; Archive.Access(Data); return Value::String(std::move(Data));
        }
        case Tag::Reference: {
            std::uint32_t Id = 0;
            Archive.Access(Id);
            if (Id >= Objects.size()) throw std::invalid_argument("invalid message object reference");
            return Objects[Id];
        }
        default: throw std::invalid_argument("unknown message value type");
        }
    }

    void WriteTag(Tag Type) {
        auto Byte = static_cast<std::uint8_t>(Type);
        Archive.Access(Byte);
    }
    Tag ReadTag() {
        std::uint8_t Byte = 0;
        Archive.Access(Byte);
        return static_cast<Tag>(Byte);
    }
    static std::uint32_t CheckedCount(std::size_t Count) {
        if (Count > std::numeric_limits<std::uint32_t>::max())
            throw std::invalid_argument("message archive has too many entries");
        return static_cast<std::uint32_t>(Count);
    }
    void WriteCount(std::size_t Count) {
        auto Field = CheckedCount(Count);
        Archive.Access(Field);
    }
    std::uint32_t ReadCount() {
        std::uint32_t Count = 0;
        Archive.Access(Count);
        if (Count > Archive.Remaining()) throw std::invalid_argument("invalid message entry count");
        return Count;
    }

    BinaryArchive& Archive;
    std::vector<Value> Objects;
    std::unordered_map<const Object*, std::uint32_t> Ids;
};

std::vector<std::uint8_t> Vm::SerializeArguments(std::span<const Value> Arguments) const {
    BinaryArchive Archive;
    MessageValueArchive(Archive).Write(*this, Arguments);
    return std::move(Archive).Finish();
}

std::vector<Value> Vm::DeserializeArguments(std::span<const std::uint8_t> Bytes) {
    BinaryArchive Archive(Bytes);
    return MessageValueArchive(Archive).Read(*this);
}

} // namespace Feather
