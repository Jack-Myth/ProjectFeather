#include <Feather/Runtime.h>
#include "../Vm/Internal.h"
#include "MemberTable.hpp"
#include <Feather/Utf8.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <functional>

namespace Feather {
std::size_t NativeTypeIdHash::operator()(const NativeTypeId& Input) const noexcept {
    std::size_t Result = 0xcbf29ce484222325ULL;
    for (auto Byte : Input.Module.Bytes)
        Result = (Result ^ Byte) * 0x100000001b3ULL;
    for (unsigned char Byte : Input.Name)
        Result = (Result ^ Byte) * 0x100000001b3ULL;
    return Result;
}

NativeObjectType::NativeObjectType(Vm& InputMachine, NativeModuleGuid Module,
                                   std::string Name)
    : Machine(InputMachine), Id{Module, std::move(Name)} {
    if (Id.Name.empty()) throw std::invalid_argument("empty native type name");
    ValidateUtf8(Id.Name);
}

void NativeObjectType::RegisterObject(const std::shared_ptr<NativeObject>& Input) {
    if (!Input || Input->GetNativeObjectType() != this)
        throw std::invalid_argument("NativeObject belongs to another native type");
    Machine.RegisterNativeObject(Input);
    if (auto* Env = Machine.GetNativeTypeEnvironment(); Env && Env->Base().Native == this)
        Machine.NativeInstanceTypes.insert_or_assign(Input.get(), Vm::NativeTypeEntry{Input, Env});
}

Value NativeObject::Call(const std::vector<Value>&) { return Value::Error("object is not callable"); }
Value NativeObject::GetMember(const Value&) { return Value::Error("member does not exist"); }
Value NativeObject::SetMember(const Value&, const Value&) { return Value::Error("member is not writable"); }
void NativeObject::SetGcVisibleMember(std::string Name, Value Input) {
    GcVisibleMembers.insert_or_assign(std::move(Name), std::move(Input));
}
void NativeObject::RemoveGcVisibleMember(const std::string& Name) {
    GcVisibleMembers.erase(Name);
}

ScriptObject::ScriptObject(Vm* InputOwner) noexcept
    : Owner(InputOwner), AllocationId(InputOwner->TotalAllocatedScriptObjects),
      Shape(InputOwner->RootShape) {}

ScriptObject::~ScriptObject() {
    if (IsArray()) std::destroy_at(&Elements);
}

ScriptObject::ArrayStorage::ArrayStorage(const TypeDescriptor& Element) noexcept
    : ElementType(&Element), StorageKind(Element.Kind == TypeKind::Primitive && Element.Name == "bool"
                                          ? Kind::Bool8 : Kind::Boxed) {}

ScriptObject::ArrayStorage::~ArrayStorage() { Release(); }

void ScriptObject::ArrayStorage::Release() noexcept {
    if (StorageKind == Kind::Bool8) delete[] static_cast<std::uint8_t*>(Data);
    else delete[] static_cast<VmValue*>(Data);
}

void ScriptObject::ArrayStorage::Grow() {
    if (Capacity > SIZE_MAX / Stride() / 2) throw std::length_error("array capacity overflow");
    const auto Next = Capacity ? Capacity * 2 : 4;
    void* Buffer;
    if (StorageKind == Kind::Bool8) Buffer = new std::uint8_t[Next];
    else Buffer = new VmValue[Next];
    static_assert(std::is_trivially_copyable_v<VmValue>);
    if (Size) std::memcpy(Buffer, Data, Size * Stride());
    Release();
    Data = Buffer;
    Capacity = Next;
}

void ScriptObject::ArrayStorage::Insert(std::size_t Index, VmValue Input) {
    if (Size == Capacity) Grow();
    auto* Position = static_cast<std::byte*>(Data) + Index * Stride();
    std::memmove(Position + Stride(), Position, (Size - Index) * Stride());
    Set(Index, Input);
    ++Size;
}

void ScriptObject::ArrayStorage::Erase(std::size_t Index) {
    auto* Position = static_cast<std::byte*>(Data) + Index * Stride();
    std::memmove(Position, Position + Stride(), (--Size - Index) * Stride());
}

void ScriptObject::ResizeSlots(std::size_t Count) {
    if (Count > SlotCapacity) {
        const auto Capacity = std::max(Count, Slots.Count * 2);
        auto Storage = std::make_unique<VmValue[]>(Capacity);
        std::copy_n(Slots.Data, Slots.Count, Storage.get());
        ExtraSlots = std::move(Storage);
        SlotCapacity = Capacity;
    }
    // Shape-guarded native field accesses read this base for both inline and overflow storage.
    Slots = {ExtraSlots ? ExtraSlots.get() : InlineSlots, Count};
}

void ScriptObject::TransitionToDictionary() {
    auto Dictionary = std::make_unique<MemberTable>(Slots.Count);
    for (const auto& [Name, Slot] : Shape->FieldSlots) {
        auto Key = Name.Type == ValueType::String ? Owner->BoxString(Name.Text) : VmValue::FromNumber(Name.Number);
        Dictionary->Set(LookupKey(Key), Slots.Data[Slot], [&] { return Key; });
    }
    Members = std::move(Dictionary);
    Slots = {InlineSlots, 0};
    ExtraSlots.reset();
    SlotCapacity = std::size(InlineSlots);
    Shape = nullptr;
}

bool ScriptObject::Key::operator==(const Key& Other) const {
    if (Type != Other.Type) return false;
    return Type == ValueType::String ? Text == Other.Text : Number == Other.Number;
}
std::size_t ScriptObject::KeyHash::operator()(std::string_view Text) const {
    return std::hash<std::string_view>{}(Text);
}
bool ScriptObject::Key::operator==(const VmString& Other) const {
    return *this == std::string_view(*Other.Text);
}
std::size_t ScriptObject::KeyHash::operator()(const VmString& Input) const {
    return Input.Hash;
}
std::size_t ScriptObject::KeyHash::operator()(const Key& Input) const {
    if (Input.Type == ValueType::String)
        return (*this)(std::string_view(Input.Text));
    double Normalized = Input.Number == 0 ? 0 : Input.Number;
    return std::hash<std::uint64_t>{}(std::bit_cast<std::uint64_t>(Normalized));
}
ScriptObject::LookupKey::LookupKey(const Value& Input)
    : Type(Input.GetType()), Text(Type == ValueType::String ? std::string_view(Input.AsString()) : std::string_view{}),
      Number(Input.IsNumeric() ? Input.AsNumber() : std::numeric_limits<double>::quiet_NaN()), Public(&Input) {}
ScriptObject::LookupKey::LookupKey(VmValue Input)
    : Type(Input.ValueTypeTag()), Text(Input.IsString() ? std::string_view(Input.AsString()) : std::string_view{}),
      Number(Input.IsNumeric() ? Input.NumericValue() : std::numeric_limits<double>::quiet_NaN()),
      Box(Input.IsString() ? Input.StringBox() : nullptr) {}
std::optional<ScriptObject::Key> ScriptObject::LookupKey::ToKey() const {
    if (Type == ValueType::String) return Key{Type, std::string(Text)};
    if (!std::isnan(Number)) return Key{ValueType::Number, {}, Number};
    return std::nullopt;
}
std::optional<Value> ScriptObject::GetRaw(const Value& Input) const {
    auto Result = GetFieldValue(LookupKey(Input));
    if (!Result) return std::nullopt;
    return Vm::ExportValue(*Result);
}
std::optional<VmValue> ScriptObject::GetFieldValue(const LookupKey& Input) const {
    if (IsArray()) {
        if (Input.Type == ValueType::String) {
            if (Input.Text == "Length")
                return VmValue::FromNumberRaw(static_cast<double>(GetArrayLength()));
            if (auto Method = GetArrayMethod(Input.Text)) return Owner->ImportValue(*Method);
            return std::nullopt;
        }
        const auto Index = GetArrayIndex(Input.Number);
        if (!Index) return std::nullopt;
        return Elements.Get(*Index);
    }
    if (Shape) {
        if (Input.Type == ValueType::String) {
            auto Found = Shape->FieldSlots.find(Input.Text);
            if (Found == Shape->FieldSlots.end()) return std::nullopt;
            return Slots.Data[Found->second];
        }
        auto Key = Input.ToKey();
        if (!Key) return std::nullopt;
        auto Found = Shape->FieldSlots.find(*Key);
        if (Found == Shape->FieldSlots.end()) return std::nullopt;
        return Slots.Data[Found->second];
    }
    const auto& Bucket = Members->Buckets[Members->Locate(Input, MemberTable::HashOf(Input))];
    if (Bucket.Key.IsNull()) return std::nullopt;
    return Bucket.Value;
}
Value ScriptObject::SetRaw(const Value& InputKey, const Value& Input) {
    return Vm::ExportValue(SetFieldValue(LookupKey(InputKey), Owner->ImportValue(Input)));
}
Value ScriptObject::SetRawString(std::string_view Key, const Value& Input) {
    ValidateUtf8(Key);
    return Vm::ExportValue(SetFieldValue(LookupKey(Key), Owner->ImportValue(Input)));
}
VmValue ScriptObject::StoreClassSlot(unsigned Slot, VmValue Input) {
    const auto& Field = ClassModule->Classes[ClassIndex].Fields[Slot];
    auto* Contract = (*FieldContracts)[Slot];
    auto V = Vm::ExportValue(Input);
    if (!(Contract ? Owner->Accepts(*Contract, V) : ClassModule->Accepts(Field.Type, V)))
        return Owner->ImportValue(Value::Error("expected " + (Contract ? Contract->Text() : Field.Type)));
    WriteBarrier(Input);
    Slots.Data[Slot] = Input;
    return Input;
}
VmValue ScriptObject::SetFieldValue(const LookupKey& InputKey, VmValue Input) {
    if (ClassModule) {
        if (Input.IsRaised()) return Input;
        if (InputKey.Type != ValueType::String) return Owner->ImportValue(Value::Error("expected class field name"));
        auto Slot = Shape->FieldSlots.find(InputKey.Text);
        if (Slot == Shape->FieldSlots.end()) return Owner->ImportValue(Value::Error("undeclared class field"));
        return StoreClassSlot(Slot->second, Input);
    }
    if (IsArray()) {
        if (InputKey.Type == ValueType::String) return Owner->ImportValue(Value::Error("array members are read-only"));
        const auto Index = GetArrayIndex(InputKey.Number);
        if (!Index) return Owner->ImportValue(Value::Error("invalid array index"));
        return SetArrayValue(*Index, Input);
    }
    WriteBarrier(Input);
    if (Shape) {
        if (InputKey.Type == ValueType::String) {
            if (const auto Found = Shape->FieldSlots.find(InputKey.Text);
                Found != Shape->FieldSlots.end()) {
                Slots.Data[Found->second] = Input;
                return Input;
            }
        }
        auto Key = InputKey.ToKey();
        if (!Key) return Owner->ImportValue(Value::Error("invalid ScriptObject key"));
        if (InputKey.Type != ValueType::String) {
            if (const auto Found = Shape->FieldSlots.find(*Key);
                Found != Shape->FieldSlots.end()) {
                Slots.Data[Found->second] = Input;
                return Input;
            }
        }
        if (const auto Next = Shape->Transitions.find(*Key); Next != Shape->Transitions.end()) {
            ResizeSlots(Slots.Count + 1);
            Slots.Values().back() = Input;
            Shape = Next->second;
            return Input;
        }
        if (!Owner || Shape->FieldSlots.size() >= ObjectShape::MaxFields ||
            Shape->Transitions.size() >= ObjectShape::MaxTransitions ||
            Owner->Shapes.size() >= ObjectShape::MaxVmShapes) {
            TransitionToDictionary();
            SetDictionaryField(InputKey, Input);
            return Input;
        }
        auto NewShape = std::make_unique<ObjectShape>();
        NewShape->FieldSlots = Shape->FieldSlots;
        const auto NewSlot = static_cast<std::uint32_t>(Slots.Count);
        NewShape->FieldSlots.emplace(*Key, NewSlot);
        auto* NextShape = NewShape.get();
        Owner->Shapes.push_back(std::move(NewShape));
        Shape->Transitions.emplace(std::move(*Key), NextShape);
        ResizeSlots(Slots.Count + 1);
        Slots.Values().back() = Input;
        Shape = NextShape;
        return Input;
    }
    if (InputKey.Type != ValueType::String && std::isnan(InputKey.Number))
        return Owner->ImportValue(Value::Error("invalid ScriptObject key"));
    SetDictionaryField(InputKey, Input);
    return Input;
}

void ScriptObject::SetDictionaryField(const LookupKey& Key, VmValue Input) {
    Members->Set(Key, Input, [&] {
        if (Key.Type != ValueType::String) return VmValue::FromNumber(Key.Number);
        if (Key.Box) return VmValue::FromString(Key.Box);
        return Key.Public ? Owner->ImportValue(*Key.Public) : Owner->BoxString(Key.Text);
    });
}

void ScriptObject::AppendArray(const Value& Input) {
    if (!IsArray()) throw std::logic_error("AppendArray requires an array");
    if (!AppendArrayValue(Owner->ImportValue(Input))) throw std::invalid_argument("invalid array element");
}

bool ScriptObject::InsertArrayValue(std::size_t Index, VmValue Input) {
    if (Index > Elements.Size || !AcceptsElement(Input)) return false;
    Elements.Insert(Index, Input);
    if (Elements.StorageKind == ArrayStorage::Kind::Boxed) WriteBarrier(Input);
    return true;
}

void ScriptObject::ClearArray() {
    Elements.Size = 0;
}

bool ScriptObject::RemoveArrayAt(std::size_t Index) {
    if (!IsArray()) throw std::logic_error("RemoveArrayAt requires an array");
    if (Index >= Elements.Size) return false;
    Elements.Erase(Index);
    return true;
}

void ScriptObject::SwapArrayElements(std::size_t First, std::size_t Second) {
    if (!IsArray()) throw std::logic_error("SwapArrayElements requires an array");
    // Both edges already belong to this owner, including any remembered young edges.
    if (First >= Elements.Size || Second >= Elements.Size) throw std::out_of_range("array index out of range");
    auto Saved = Elements.Get(First);
    Elements.Set(First, Elements.Get(Second));
    Elements.Set(Second, Saved);
}

std::size_t ScriptObject::GetArrayLength() const {
    if (!IsArray()) throw std::logic_error("GetArrayLength requires an array");
    return Elements.Size;
}

Value ScriptObject::GetArrayElement(std::size_t Index) const {
    if (!IsArray()) throw std::logic_error("GetArrayElement requires an array");
    if (Index >= Elements.Size) throw std::out_of_range("array index out of range");
    return Vm::ExportValue(Elements.Get(Index));
}
Value ScriptObject::JoinArrayStrings(std::string_view Separator) const {
    const auto Count = GetArrayLength();
    std::string Out;
    size_t Size = 0;
    if (Count > 1) {
        if (Separator.size() > Out.max_size() / (Count - 1)) throw std::length_error("joined string too long");
        Size = Separator.size() * (Count - 1);
    }
    for (size_t I = 0; I < Count; ++I) {
        auto Item = Elements.Get(I);
        if (!Item.IsString()) return Value::Error("Join expects string elements");
        const auto Length = Item.StringBox()->Length;
        if (Length > Out.max_size() - Size) throw std::length_error("joined string too long");
        Size += Length;
    }
    Out.reserve(Size);
    for (size_t I = 0; I < Count; ++I) {
        if (I) Out.append(Separator);
        Out.append(Elements.Get(I).AsString());
    }
    return Value::String(std::move(Out));
}
std::vector<Value> ScriptObject::ExportArrayElements() const {
    std::vector<Value> Result;
    Result.reserve(GetArrayLength());
    for (size_t I = 0; I < Elements.Size; ++I) Result.push_back(Vm::ExportValue(Elements.Get(I)));
    return Result;
}

std::vector<std::pair<Value, Value>> ScriptObject::GetOwnEntries() const {
    if (IsArray()) throw std::logic_error("GetOwnEntries requires a non-array object");
    std::vector<std::pair<Value, Value>> Entries;
    Entries.reserve(Shape ? Slots.Count : Members->Count);
    auto Append = [&](const Key& Name, VmValue Field) {
        Entries.emplace_back(Name.Type == ValueType::String ? Value::String(Name.Text) : Value::Number(Name.Number),
                             Vm::ExportValue(Field));
    };
    if (Shape) {
        for (const auto& [Name, Slot] : Shape->FieldSlots) Append(Name, Slots.Data[Slot]);
    } else {
        Members->ForEach([&](VmValue Key, VmValue Field) { Entries.emplace_back(Vm::ExportValue(Key), Vm::ExportValue(Field)); });
    }
    return Entries;
}

Value ErrorObject::GetMember(const Value& Key) {
    if (Key.GetType() == ValueType::String && Key.AsString() == "message")
        return Value::String(Message);
    return Value::Error("member does not exist");
}
} // namespace Feather
