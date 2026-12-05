#include <Feather/Runtime.h>
#include "../Vm/Internal.h"
#include <Feather/Utf8.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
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
    auto Dictionary = std::make_unique<MemberMap>();
    Dictionary->reserve(Slots.Count + 1);
    for (const auto& [FieldKey, Slot] : Shape->FieldSlots)
        Dictionary->emplace(FieldKey, Slots.Data[Slot]);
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
      Number(Input.IsNumeric() ? Input.AsNumber() : std::numeric_limits<double>::quiet_NaN()) {}
ScriptObject::LookupKey::LookupKey(VmValue Input)
    : Type(Input.ValueTypeTag()), Text(Input.IsString() ? std::string_view(Input.AsString()) : std::string_view{}),
      Number(Input.IsNumeric() ? Input.NumericValue() : std::numeric_limits<double>::quiet_NaN()) {}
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
    if (Elements) {
        if (Input.Type == ValueType::String) {
            if (Input.Text == "Length")
                return VmValue::FromNumberRaw(static_cast<double>(GetArrayLength()));
            if (auto Method = GetArrayMethod(Input.Text)) return Owner->ImportValue(*Method);
            return std::nullopt;
        }
        const auto Index = GetArrayIndex(Input.Number);
        if (!Index) return std::nullopt;
        return (*Elements)[*Index];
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
    if (Input.Type == ValueType::String) {
        auto Found = Members->find(Input.Text);
        if (Found == Members->end()) return std::nullopt;
        return Found->second;
    }
    auto Key = Input.ToKey();
    if (!Key) return std::nullopt;
    auto Found = Members->find(*Key);
    if (Found == Members->end()) return std::nullopt;
    return Found->second;
}
Value ScriptObject::SetRaw(const Value& InputKey, const Value& Input) {
    return Vm::ExportValue(SetFieldValue(LookupKey(InputKey), Owner->ImportValue(Input)));
}
VmValue ScriptObject::SetFieldValue(const LookupKey& InputKey, VmValue Input) {
    WriteBarrier(Input);
    if (ClassModule) {
        if (InputKey.Type != ValueType::String) return Owner->ImportValue(Value::Error("expected class field name"));
        auto Slot = Shape->FieldSlots.find(InputKey.Text);
        if (Slot == Shape->FieldSlots.end()) return Owner->ImportValue(Value::Error("undeclared class field"));
        const auto& Field = ClassModule->Classes[ClassIndex].Fields[Slot->second];
        if (!ClassModule->Accepts(Field.Type, Vm::ExportValue(Input))) return Owner->ImportValue(Value::Error("expected " + Field.Type));
        Slots.Data[Slot->second] = Input;
        return Input;
    }
    if (Elements) {
        if (InputKey.Type == ValueType::String) return Owner->ImportValue(Value::Error("array members are read-only"));
        const auto Index = GetArrayIndex(InputKey.Number);
        if (!Index) return Owner->ImportValue(Value::Error("invalid array index"));
        (*Elements)[*Index] = Input;
        return Input;
    }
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
            Members->emplace(std::move(*Key), Input);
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
    if (InputKey.Type == ValueType::String) {
        if (auto Found = Members->find(InputKey.Text); Found != Members->end()) {
            Found->second = Input;
            return Input;
        }
    }
    auto Key = InputKey.ToKey();
    if (!Key) return Owner->ImportValue(Value::Error("invalid ScriptObject key"));
    Members->insert_or_assign(std::move(*Key), Input);
    return Input;
}

void ScriptObject::AppendArray(const Value& Input) {
    if (!Elements) throw std::logic_error("AppendArray requires an array");
    AppendArrayValue(Owner->ImportValue(Input));
}

void ScriptObject::ClearArray() {
    Elements->clear();
#if FEATHER_ENABLE_CODEGEN
    ArrayView.Count = 0;
#endif
}

bool ScriptObject::RemoveArrayAt(std::size_t Index) {
    if (!Elements) throw std::logic_error("RemoveArrayAt requires an array");
    if (Index >= Elements->size()) return false;
    Elements->erase(Elements->begin() + static_cast<std::ptrdiff_t>(Index));
#if FEATHER_ENABLE_CODEGEN
    ArrayView.Count = Elements->size();
#endif
    return true;
}

void ScriptObject::SwapArrayElements(std::size_t First, std::size_t Second) {
    if (!Elements) throw std::logic_error("SwapArrayElements requires an array");
    // Both edges already belong to this owner, including any remembered young edges.
    std::swap(Elements->at(First), Elements->at(Second));
}

std::size_t ScriptObject::GetArrayLength() const {
    if (!Elements) throw std::logic_error("GetArrayLength requires an array");
    return Elements->size();
}

Value ScriptObject::GetArrayElement(std::size_t Index) const {
    if (!Elements) throw std::logic_error("GetArrayElement requires an array");
    return Vm::ExportValue(Elements->at(Index));
}
std::vector<Value> ScriptObject::ExportArrayElements() const {
    std::vector<Value> Result;
    Result.reserve(GetArrayLength());
    for (auto Element : *Elements) Result.push_back(Vm::ExportValue(Element));
    return Result;
}

std::vector<std::pair<Value, Value>> ScriptObject::GetOwnEntries() const {
    if (IsArray()) throw std::logic_error("GetOwnEntries requires a non-array object");
    std::vector<std::pair<Value, Value>> Entries;
    Entries.reserve(Shape ? Slots.Count : Members->size());
    auto Append = [&](const Key& Name, VmValue Field) {
        Entries.emplace_back(Name.Type == ValueType::String ? Value::String(Name.Text) : Value::Number(Name.Number),
                             Vm::ExportValue(Field));
    };
    if (Shape) {
        for (const auto& [Name, Slot] : Shape->FieldSlots) Append(Name, Slots.Data[Slot]);
    } else {
        for (const auto& [Name, Field] : *Members) Append(Name, Field);
    }
    return Entries;
}

Value ErrorObject::GetMember(const Value& Key) {
    if (Key.GetType() == ValueType::String && Key.AsString() == "message")
        return Value::String(Message);
    return Value::Error("member does not exist");
}
} // namespace Feather
