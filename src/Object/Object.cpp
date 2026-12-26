// 实现 ProjectFeather 运行时的对象模型：包含宿主对象（NativeObject / NativeObjectType）、
// 脚本对象（ScriptObject，支持 shape/hidden class、紧凑/装箱数组与字典形态）及 VM 小块内存池。
#include <Feather/Runtime.h>
#include "../Vm/Internal.h"
#include "MemberTable.hpp"
#include <Feather/Utf8.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <functional>

namespace Feather
{
// 使用 FNV-1a 对模块 GUID 与类型名组合计算原生类型标识哈希。
std::size_t NativeTypeIdHash::operator()(const NativeTypeId& Input) const noexcept
{
    std::size_t Result = 0xcbf29ce484222325ULL;
    for (auto Byte : Input.Module.Bytes)
        Result = (Result ^ Byte) * 0x100000001b3ULL;
    for (unsigned char Byte : Input.Name)
        Result = (Result ^ Byte) * 0x100000001b3ULL;
    return Result;
}

NativeObjectType::NativeObjectType(Vm& InputMachine, NativeModuleGuid Module, std::string Name)
    : Machine(InputMachine), Id{Module, std::move(Name)}
{
    if (Id.Name.empty())
        throw std::invalid_argument("empty native type name");
    ValidateUtf8(Id.Name);
}

// 将原生实例注册到所属 VM，并在存在泛型类型环境时关联其实例类型信息。
void NativeObjectType::RegisterObject(const std::shared_ptr<NativeObject>& Input)
{
    if (!Input || Input->GetNativeObjectType() != this)
        throw std::invalid_argument("NativeObject belongs to another native type");
    Machine.RegisterNativeObject(Input);
    if (auto* Env = Machine.GetNativeTypeEnvironment(); Env && Env->Base().Native == this)
        Machine.NativeInstanceTypes.insert_or_assign(Input.get(), Vm::NativeTypeEntry{Input, Env});
}

Value NativeObject::Call(std::span<const Value>)
{
    return Value::Error("object is not callable");
}

Value NativeObject::GetMember(const Value&)
{
    return Value::Error("member does not exist");
}

Value NativeObject::SetMember(const Value&, const Value&)
{
    return Value::Error("member is not writable");
}

NativeObject::NativeObject(const NativeObject& Other)
    : Object(Other), Type(Other.Type),
      GcVisibleMembers(Other.GcVisibleMembers ? std::make_unique<GcMembers>(*Other.GcVisibleMembers) : nullptr)
{
}

NativeObject& NativeObject::operator=(const NativeObject& Other)
{
    if (this != &Other)
    {
        GcVisibleMembers = Other.GcVisibleMembers ? std::make_unique<GcMembers>(*Other.GcVisibleMembers) : nullptr;
        Type = Other.Type;
    }
    return *this;
}

NativeObject::NativeObject(NativeObject&& Other) noexcept
    : Type(Other.Type), GcVisibleMembers(std::move(Other.GcVisibleMembers))
{
}

NativeObject& NativeObject::operator=(NativeObject&& Other) noexcept
{
    if (this != &Other)
    {
        Type = Other.Type;
        GcVisibleMembers = std::move(Other.GcVisibleMembers);
    }
    return *this;
}

void NativeObject::SetGcVisibleMember(std::string Name, Value Input)
{
    if (!GcVisibleMembers)
        GcVisibleMembers = std::make_unique<GcMembers>();
    GcVisibleMembers->insert_or_assign(std::move(Name), std::move(Input));
}

void NativeObject::RemoveGcVisibleMember(const std::string& Name)
{
    if (GcVisibleMembers && GcVisibleMembers->erase(Name) && GcVisibleMembers->empty())
        GcVisibleMembers.reset();
}

// 根据 InitialShape 初始化对象尾随存储：无 shape 为数组，有类模板则拷贝默认字段，否则初始化内联槽位。
ScriptObject::ScriptObject(Vm* InputOwner, const TypeDescriptor* Type, ObjectShape* InitialShape) noexcept
    : Owner(InputOwner), AllocationId(InputOwner->TotalAllocatedScriptObjects), InstanceType(Type), Shape(InitialShape)
{
    if (!Shape)
    {
        State = ScriptIndexed;
        const auto& Element = *ArrayElementType();
        ::new (this + 1) ArrayStorage(Element);
        Elements().StoreMask = ElementMask = Element.Kind == TypeKind::Dynamic     ? UINT8_MAX
                                             : Element.Kind == TypeKind::Primitive ? PrimitiveTypeMask(Element.Name)
                                                                                   : 0;
    }
    else
    {
        auto* Data = InlineFields();
        if (Shape->Class)
        {
            const auto& Defaults = Shape->Class->Defaults;
            if (!Defaults.empty())
                std::memcpy(Data, Defaults.data(), Defaults.size() * sizeof(VmValue));
        }
        else
            ::new (Data) VmValue[InlineSlotCount];
    }
}

const std::shared_ptr<const Module>& ScriptObject::GetClassOwner() const
{
    static const std::shared_ptr<const Module> Empty;
    return Shape && Shape->Class ? Shape->Class->Owner : Empty;
}

const Module* ScriptObject::GetClassModule() const
{
    return GetClassOwner().get();
}

std::uint32_t ScriptObject::GetClassIndex() const
{
    return Shape && Shape->Class ? Shape->Class->Index : 0;
}

ScriptObject::~ScriptObject()
{
    if (Shape)
        ReleaseSlots();
    else if (IsArray())
    {
        auto& E = Elements();
        if (!E.IsInline())
            Owner->Pool.Release(E.Data, E.ExternalBytes());
    }
    else
        std::destroy_at(&Payload<Dictionary>());
}

std::size_t Vm::StoragePool::AllocationSize(std::size_t Bytes) noexcept
{
    return Bytes <= MaxBytes ? (Bytes + Unit - 1) / Unit * Unit : Bytes;
}

// 基于固定步长分桶的 slab 空闲链表分配器，用于数组缓冲区和外置对象槽位的小块复用。
void* Vm::StoragePool::Allocate(std::size_t Bytes)
{
    static_assert(sizeof(Link) <= Unit && Unit % alignof(ScriptObject) == 0);
    if (!Bytes)
        return nullptr;
    if (Bytes > MaxBytes)
        return ::operator new(Bytes);
    const auto BlockBytes = AllocationSize(Bytes);
    auto& Head = Free[BlockBytes / Unit - 1];
    if (!Head)
    {
        constexpr std::size_t SlabBytes = 16384;
        auto& Slab = Slabs.emplace_back(std::make_unique_for_overwrite<std::byte[]>(SlabBytes));
        for (auto I = SlabBytes / BlockBytes; I; --I)
            Head = ::new (Slab.get() + (I - 1) * BlockBytes) Link{Head};
    }
    auto* Block = Head;
    Head = Block->Next;
    return ::new (Block) std::byte[BlockBytes];
}

void Vm::StoragePool::Release(void* Data, std::size_t Bytes) noexcept
{
    if (!Data)
        return;
    if (Bytes > MaxBytes)
    {
        ::operator delete(Data);
        return;
    }
    auto& Head = Free[AllocationSize(Bytes) / Unit - 1];
    Head = ::new (Data) Link{Head};
}

ScriptObject::ArrayStorage::ArrayStorage(const TypeDescriptor& Element) noexcept
    : Kind(Element.Kind == TypeKind::Primitive ? PrimitiveStorage(Element.Name) : StorageKind::Boxed)
{
    Capacity = sizeof(Inline) / Stride();
}

void ScriptObject::GrowArray()
{
    ReserveArray(Elements().Capacity * 2);
}

void ScriptObject::ReserveArray(std::size_t Capacity)
{
    if (!IsArray())
        throw std::logic_error("ReserveArray requires an array");
    auto& E = Elements();
    if (Capacity <= E.Capacity)
        return;
    // 即使是紧凑存储的数值/字节数组，后续也可能拓宽为装箱 VmValue 存储，需按装箱上限校验溢出。
    if (Capacity > PTRDIFF_MAX / sizeof(VmValue))
        throw std::length_error("array capacity overflow");
    const auto Stride = E.Stride();
    auto* Buffer = Owner->Pool.Allocate(Capacity * Stride);
    if (E.Size)
        std::memcpy(Buffer, E.Data, E.Size * Stride);
    if (!E.IsInline())
        Owner->Pool.Release(E.Data, E.Capacity * Stride);
    else if (State & ScriptInBlock)
        Vm::NurseryBlock::FromObject(this)->RegisterExternal(this);
    E.Data = Buffer;
    E.Capacity = Capacity;
}

// 将紧凑存储的动态数组原地或异地拓宽为装箱 VmValue 存储（逆序构造避免内联缓冲区覆盖）。
void ScriptObject::WidenArray()
{
    auto& E = Elements();
    // 只有动态数组才会拓宽；即使优化器预测了更窄的布局，其初始容量仍按装箱槽位数计。
    auto* Buffer = E.IsInline() ? reinterpret_cast<VmValue*>(E.Inline)
                                : static_cast<VmValue*>(Owner->Pool.Allocate(E.Capacity * sizeof(VmValue)));
    for (auto I = E.Size; I; --I)
        std::construct_at(Buffer + I - 1, E.Get(I - 1));
    if (!E.IsInline())
        Owner->Pool.Release(E.Data, E.Capacity * E.Stride());
    E.Data = Buffer;
    E.Kind = StorageKind::Boxed;
}

void ScriptObject::ArrayStorage::Erase(std::size_t Index)
{
    auto* Position = static_cast<std::byte*>(Data) + Index * Stride();
    std::memmove(Position, Position + Stride(), (--Size - Index) * Stride());
}

void ScriptObject::ReserveSlots(std::size_t Count)
{
    if (Count <= (ExternalCapacity ? ExternalCapacity : InlineSlotCount))
        return;
    const auto OldCount = Shape->FieldSlots.size();
    const auto Capacity = std::max(Count, OldCount * 2);
    if (Capacity > UINT32_MAX)
        throw std::length_error("object field capacity overflow");
    auto* Storage = ::new (Owner->Pool.Allocate(Capacity * sizeof(VmValue))) VmValue[Capacity];
    std::copy_n(Slots(), OldCount, Storage);
    ReleaseSlots();
    ::new (this + 1) VmValue*(Storage);
    ExternalCapacity = static_cast<std::uint32_t>(Capacity);
    if (State & ScriptInBlock)
        Vm::NurseryBlock::FromObject(this)->RegisterExternal(this);
}

void ScriptObject::ReleaseSlots() noexcept
{
    if (ExternalCapacity)
        Owner->Pool.Release(Slots(), ExternalCapacity * sizeof(VmValue));
}

// 当字段数、转移分支或 VM 全局 shape 数量超限时，将对象从 shape/hidden class 形态退化为字典模式。
void ScriptObject::TransitionToDictionary()
{
    auto Dictionary = std::make_unique<MemberTable>(Shape->FieldSlots.size());
    for (const auto& [Name, Slot] : Shape->FieldSlots)
    {
        auto Key = Name.Type == ValueType::String ? Owner->BoxString(Name.Text) : VmValue::FromNumber(Name.Number);
        WriteBarrier(Key);
        Dictionary->Set(LookupKey(Key), Slots()[Slot], [&] { return Key; });
    }
    ReleaseSlots();
    ::new (this + 1) ScriptObject::Dictionary(std::move(Dictionary));
    ExternalCapacity = 0;
    Shape = nullptr;
    if (State & ScriptInBlock)
        Vm::NurseryBlock::FromObject(this)->RegisterExternal(this);
}

bool ScriptObject::Key::operator==(const Key& Other) const
{
    if (Type != Other.Type)
        return false;
    return Type == ValueType::String ? Text == Other.Text : Number == Other.Number;
}

std::size_t ScriptObject::KeyHash::operator()(std::string_view Text) const
{
    return VmString::ComputeHash(Text);
}

bool ScriptObject::Key::operator==(const VmString& Other) const
{
    return *this == Other.View();
}

std::size_t ScriptObject::KeyHash::operator()(const VmString& Input) const
{
    return Input.EnsureHash();
}

std::size_t ScriptObject::KeyHash::operator()(const Key& Input) const
{
    if (Input.Type == ValueType::String)
        return (*this)(std::string_view(Input.Text));
    double Normalized = Input.Number == 0 ? 0 : Input.Number;
    return std::hash<std::uint64_t>{}(std::bit_cast<std::uint64_t>(Normalized));
}

ScriptObject::LookupKey::LookupKey(const Value& Input)
    : Type(Input.GetType()), Text(Type == ValueType::String ? std::string_view(Input.AsString()) : std::string_view{}),
      Number(Input.IsNumeric() ? Input.AsNumber() : std::numeric_limits<double>::quiet_NaN()), Public(&Input)
{
}

ScriptObject::LookupKey::LookupKey(VmValue Input)
    : Type(Input.ValueTypeTag()), Text(Input.IsString() ? std::string_view(Input.AsString()) : std::string_view{}),
      Number(Input.IsNumeric() ? Input.NumericValue() : std::numeric_limits<double>::quiet_NaN()),
      Box(Input.IsString() ? Input.StringBox() : nullptr)
{
}

std::optional<ScriptObject::Key> ScriptObject::LookupKey::ToKey() const
{
    if (Type == ValueType::String)
        return Key{Type, std::string(Text)};
    if (!std::isnan(Number))
        return Key{ValueType::Number, {}, Number};
    return std::nullopt;
}

std::optional<Value> ScriptObject::GetRaw(const Value& Input) const
{
    auto Result = GetFieldValue(LookupKey(Input));
    if (!Result)
        return std::nullopt;
    return Vm::ExportValue(*Result);
}

// 按对象当前形态（数组、shape 槽位、字典）读取成员；数组同时提供 Length 与内置方法查找。
std::optional<VmValue> ScriptObject::GetFieldValue(const LookupKey& Input) const
{
    if (IsArray())
    {
        if (Input.Type == ValueType::String)
        {
            if (Input.Text == "Length")
                return VmValue::FromNumberRaw(static_cast<double>(GetArrayLength()));
            if (auto Method = GetArrayMethod(Input.Text))
                return Owner->ImportValue(*Method);
            return std::nullopt;
        }
        const auto Index = GetArrayIndex(Input.Number);
        if (!Index)
            return std::nullopt;
        return Elements().Get(*Index);
    }
    if (Shape)
    {
        if (Input.Type == ValueType::String)
        {
            auto Found = Shape->FieldSlots.find(Input.Text);
            if (Found == Shape->FieldSlots.end())
                return std::nullopt;
            return ReadSlot(Found->second);
        }
        auto Key = Input.ToKey();
        if (!Key)
            return std::nullopt;
        auto Found = Shape->FieldSlots.find(*Key);
        if (Found == Shape->FieldSlots.end())
            return std::nullopt;
        return ReadSlot(Found->second);
    }
    const auto& Bucket = Members()->Buckets[Members()->Locate(Input, MemberTable::HashOf(Input))];
    if (Bucket.Key.IsNull())
        return std::nullopt;
    return Bucket.Value;
}

Value ScriptObject::SetRaw(const Value& InputKey, const Value& Input)
{
    return Vm::ExportValue(SetFieldValue(LookupKey(InputKey), Owner->ImportValue(Input)));
}

Value ScriptObject::SetRawString(std::string_view Key, const Value& Input)
{
    ValidateUtf8(Key);
    return Vm::ExportValue(SetFieldValue(LookupKey(Key), Owner->ImportValue(Input)));
}

VmValue ScriptObject::StoreClassSlot(unsigned Slot, VmValue Input)
{
    const auto& Contract = *Shape->Class->Fields.at(Slot);
    if (!Owner->Accepts(Contract, Vm::ExportValue(Input)))
        return Owner->ImportValue(Value::Error("expected " + Contract.Text()));
    WriteSlot(Slot, Input);
    return Input;
}

// 按对象形态写入成员：类实例走类型契约校验，动态对象执行 shape 转移或退化为字典，并触发 GC 写屏障。
VmValue ScriptObject::SetFieldValue(const LookupKey& InputKey, VmValue Input)
{
    if (Shape && Shape->Class)
    {
        if (Input.IsRaised())
            return Input;
        if (InputKey.Type != ValueType::String)
            return Owner->ImportValue(Value::Error("expected class field name"));
        auto Slot = Shape->FieldSlots.find(InputKey.Text);
        if (Slot == Shape->FieldSlots.end())
            return Owner->ImportValue(Value::Error("undeclared class field"));
        return StoreClassSlot(Slot->second, Input);
    }
    if (IsArray())
    {
        if (InputKey.Type == ValueType::String)
            return Owner->ImportValue(Value::Error("array members are read-only"));
        const auto Index = GetArrayIndex(InputKey.Number);
        if (!Index)
            return Owner->ImportValue(Value::Error("invalid array index"));
        return SetArrayValue(*Index, Input);
    }
    WriteBarrier(Input);
    if (Shape)
    {
        if (InputKey.Type == ValueType::String)
        {
            if (const auto Found = Shape->FieldSlots.find(InputKey.Text); Found != Shape->FieldSlots.end())
            {
                Slots()[Found->second] = Input;
                return Input;
            }
        }
        auto Key = InputKey.ToKey();
        if (!Key)
            return Owner->ImportValue(Value::Error("invalid ScriptObject key"));
        if (InputKey.Type != ValueType::String)
        {
            if (const auto Found = Shape->FieldSlots.find(*Key); Found != Shape->FieldSlots.end())
            {
                Slots()[Found->second] = Input;
                return Input;
            }
        }
        if (const auto Next = Shape->Transitions.find(*Key); Next != Shape->Transitions.end())
        {
            ReserveSlots(Shape->FieldSlots.size() + 1);
            Slots()[Shape->FieldSlots.size()] = Input;
            Shape = Next->second;
            return Input;
        }
        if (!Owner || Shape->FieldSlots.size() >= ObjectShape::MaxFields ||
            Shape->Transitions.size() >= ObjectShape::MaxTransitions ||
            Owner->Shapes.size() >= ObjectShape::MaxVmShapes)
        {
            TransitionToDictionary();
            SetDictionaryField(InputKey, Input);
            return Input;
        }
        auto NewShape = std::make_unique<ObjectShape>();
        NewShape->FieldSlots = Shape->FieldSlots;
        const auto NewSlot = static_cast<std::uint32_t>(Shape->FieldSlots.size());
        NewShape->FieldSlots.emplace(*Key, NewSlot);
        auto* NextShape = NewShape.get();
        Owner->Shapes.push_back(std::move(NewShape));
        Shape->Transitions.emplace(std::move(*Key), NextShape);
        ReserveSlots(Shape->FieldSlots.size() + 1);
        Slots()[Shape->FieldSlots.size()] = Input;
        Shape = NextShape;
        return Input;
    }
    if (InputKey.Type != ValueType::String && std::isnan(InputKey.Number))
        return Owner->ImportValue(Value::Error("invalid ScriptObject key"));
    if (InputKey.Type == ValueType::String && Members()->Fixed(InputKey.Text))
        return Owner->ImportValue(Value::Error("module function is read-only"));
    SetDictionaryField(InputKey, Input);
    return Input;
}

void ScriptObject::SetDictionaryField(const LookupKey& Key, VmValue Input)
{
    Members()->Set(Key, Input,
                   [&]
                   {
                       VmValue Materialized;
                       if (Key.Type != ValueType::String)
                           Materialized = VmValue::FromNumber(Key.Number);
                       else if (Key.Box)
                           Materialized = VmValue::FromString(Key.Box);
                       else
                           Materialized = Key.Public ? Owner->ImportValue(*Key.Public) : Owner->BoxString(Key.Text);
                       WriteBarrier(Materialized);
                       return Materialized;
                   });
}

void ScriptObject::AppendArray(const Value& Input)
{
    if (!IsArray())
        throw std::logic_error("AppendArray requires an array");
    if (!AppendArrayValue(Owner->ImportValue(Input)))
        throw std::invalid_argument("invalid array element");
}

bool ScriptObject::InsertArrayValue(std::size_t Index, VmValue Input)
{
    if (Index > Elements().Size || !AcceptsElement(Input))
        return false;
    PrepareArrayWrite(Input);
    if (Elements().Size == Elements().Capacity)
        GrowArray();
    const auto Stride = Elements().Stride();
    auto* Position = static_cast<std::byte*>(Elements().Data) + Index * Stride;
    std::memmove(Position + Stride, Position, (Elements().Size - Index) * Stride);
    Elements().Set(Index, Input);
    ++Elements().Size;
    if (Elements().Kind == StorageKind::Boxed)
        WriteBarrier(Input);
    return true;
}

void ScriptObject::ClearArray()
{
    Elements().Size = 0;
}

bool ScriptObject::RemoveArrayAt(std::size_t Index)
{
    if (!IsArray())
        throw std::logic_error("RemoveArrayAt requires an array");
    if (Index >= Elements().Size)
        return false;
    Elements().Erase(Index);
    return true;
}

void ScriptObject::SwapArrayElements(std::size_t First, std::size_t Second)
{
    if (!IsArray())
        throw std::logic_error("SwapArrayElements requires an array");
    // 两端引用均已归属当前对象（含已记录的跨代记忆集边），交换无需额外写屏障。
    if (First >= Elements().Size || Second >= Elements().Size)
        throw std::out_of_range("array index out of range");
    auto Saved = Elements().Get(First);
    Elements().Set(First, Elements().Get(Second));
    Elements().Set(Second, Saved);
}

std::size_t ScriptObject::GetArrayLength() const
{
    if (!IsArray())
        throw std::logic_error("GetArrayLength requires an array");
    return Elements().Size;
}

Value ScriptObject::GetArrayElement(std::size_t Index) const
{
    if (!IsArray())
        throw std::logic_error("GetArrayElement requires an array");
    if (Index >= Elements().Size)
        throw std::out_of_range("array index out of range");
    return Vm::ExportValue(Elements().Get(Index));
}

bool ScriptObject::AppendArrayVmValue(VmValue Input)
{
    return IsArray() && AppendArrayValue(Input);
}

VmValue ScriptObject::GetArrayVmValue(std::size_t Index) const noexcept
{
    return Elements().Get(Index);
}

bool ScriptObject::SetArrayVmValue(std::size_t Index, VmValue Input)
{
    if (!IsArray() || Index >= Elements().Size || !AcceptsElement(Input))
        return false;
    PrepareArrayWrite(Input);
    Elements().Set(Index, Input);
    if (Elements().Kind == StorageKind::Boxed)
        WriteBarrier(Input);
    return true;
}

void ScriptObject::PopArrayVmValue() noexcept
{
    if (Elements().Size)
        --Elements().Size;
}

void ScriptObject::ClearArrayVmValues() noexcept
{
    Elements().Size = 0;
}

Value ScriptObject::JoinArrayStrings(std::string_view Separator) const
{
    const auto Count = GetArrayLength();
    std::string Out;
    size_t Size = 0;
    if (Count > 1)
    {
        if (Separator.size() > Out.max_size() / (Count - 1))
            throw std::length_error("joined string too long");
        Size = Separator.size() * (Count - 1);
    }
    for (size_t I = 0; I < Count; ++I)
    {
        auto Item = Elements().Get(I);
        if (!Item.IsString())
            return Value::Error("Join expects string elements");
        const auto Length = Item.StringBox()->Length;
        if (Length > Out.max_size() - Size)
            throw std::length_error("joined string too long");
        Size += Length;
    }
    Out.reserve(Size);
    for (size_t I = 0; I < Count; ++I)
    {
        if (I)
            Out.append(Separator);
        Out.append(Elements().Get(I).AsString());
    }
    return Value::String(std::move(Out));
}

std::vector<Value> ScriptObject::ExportArrayElements() const
{
    std::vector<Value> Result;
    Result.reserve(GetArrayLength());
    for (size_t I = 0; I < Elements().Size; ++I)
        Result.push_back(Vm::ExportValue(Elements().Get(I)));
    return Result;
}

std::vector<std::pair<Value, Value>> ScriptObject::GetOwnEntries() const
{
    if (IsArray())
        throw std::logic_error("GetOwnEntries requires a non-array object");
    std::vector<std::pair<Value, Value>> Entries;
    Entries.reserve(Shape ? Shape->FieldSlots.size() : Members()->Count);
    auto Append = [&](const Key& Name, VmValue Field)
    {
        Entries.emplace_back(Name.Type == ValueType::String ? Value::String(Name.Text) : Value::Number(Name.Number),
                             Vm::ExportValue(Field));
    };
    if (Shape)
    {
        for (const auto& [Name, Slot] : Shape->FieldSlots)
            Append(Name, ReadSlot(Slot));
    }
    else
    {
        Members()->ForEach([&](VmValue Key, VmValue Field)
                           { Entries.emplace_back(Vm::ExportValue(Key), Vm::ExportValue(Field)); });
    }
    return Entries;
}

Value ErrorObject::GetMember(const Value& Key)
{
    if (Key.GetType() == ValueType::String && Key.AsString() == "message")
        return Value::String(Message);
    return Value::Error("member does not exist");
}
} // namespace Feather
