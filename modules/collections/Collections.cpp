// collections 原生模块入口：实现保持插入顺序的泛型 Map<K, V>、Set<T> 容器并注册数组算法。
#include <Feather/NativeModule.h>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace Feather::Collections
{
void RegisterAlgorithms(NativeRegistry& Registry);

namespace
{
using T = NativeValueType;

constexpr std::int32_t EmptyBucket = -1;
constexpr std::int32_t TombstoneBucket = -2;

inline std::size_t Mix64(std::uint64_t X) noexcept
{
    X ^= X >> 30;
    X *= 0xbf58476d1ce4e5b9ULL;
    X ^= X >> 27;
    X *= 0x94d049bb133111ebULL;
    X ^= X >> 31;
    return static_cast<std::size_t>(X);
}

// 计算 VmValue 键哈希；遇到 Raised 或 NaN 时返回 false 交由慢路径报错。
inline bool TryHashVmKey(VmValue Key, std::size_t& OutHash) noexcept
{
    if (Key.IsRaised())
        return false;
    if (Key.IsString())
    {
        OutHash = Key.StringBox()->EnsureHash();
        return true;
    }
    if (Key.IsNumeric())
    {
        double D = Key.NumericValue();
        if (std::isnan(D))
            return false;
        if (D == 0.0)
            D = 0.0;
        OutHash = Mix64(std::bit_cast<std::uint64_t>(D) ^ 0x243f6a8885a308d3ULL);
        return true;
    }
    if (Key.IsNull())
    {
        OutHash = 0x9e3779b97f4a7c15ULL;
        return true;
    }
    if (Key.IsBool())
    {
        OutHash = Key.AsBool() ? 0x517cc1b727220a95ULL : 0x2545f4914f6cdd1dULL;
        return true;
    }
    if (Key.IsScriptObject())
    {
        OutHash = Mix64(reinterpret_cast<std::uintptr_t>(Key.AsScriptObject()) ^ 0x13198a2e03707344ULL);
        return true;
    }
    if (Key.IsNativeObject())
    {
        OutHash = Mix64(reinterpret_cast<std::uintptr_t>(Key.AsNativeObject()) ^ 0x13198a2e03707344ULL);
        return true;
    }
    return false;
}

inline bool VmKeyEquals(VmValue A, VmValue B) noexcept
{
    if (A.Bits == B.Bits)
        return true;
    if (A.IsString())
    {
        if (!B.IsString())
            return false;
        const auto* L = A.StringBox();
        const auto* R = B.StringBox();
        return L->Length == R->Length && L->EnsureHash() == R->EnsureHash() &&
               (L->Length == 0 || std::memcmp(L->Data, R->Data, L->Length) == 0);
    }
    if (A.IsNumeric())
        return B.IsNumeric() && A.NumericValue() == B.NumericValue();
    return false;
}

// 缓存容器实例的泛型类型参数，使常见基础类型与脚本类在 RawMethod 快路径下仅需 1~2 条判断。
struct FastTypeSlot
{
    enum class Kind : std::uint8_t
    {
        Any,
        String,
        Number,
        Bool,
        Byte,
        ScriptType,
        Slow
    };

    Kind Tag = Kind::Any;
    const TypeDescriptor* Descriptor = nullptr;

    static FastTypeSlot From(const TypeDescriptor* Desc) noexcept
    {
        if (!Desc || Desc->Kind == TypeKind::Dynamic)
            return {Kind::Any, nullptr};
        if (Desc->Kind == TypeKind::Primitive)
        {
            if (Desc->Name == "string")
                return {Kind::String, Desc};
            if (Desc->Name == "number")
                return {Kind::Number, Desc};
            if (Desc->Name == "bool")
                return {Kind::Bool, Desc};
            if (Desc->Name == "byte")
                return {Kind::Byte, Desc};
            return {Kind::Slow, Desc};
        }
        if ((Desc->Kind == TypeKind::DeclRef || Desc->Kind == TypeKind::Apply) && Desc->Base().Owner != nullptr &&
            Desc->Base().ClassIndex != UINT32_MAX)
            return {Kind::ScriptType, Desc};
        return {Kind::Slow, Desc};
    }

    bool FastMatches(VmValue V) const noexcept
    {
        if (V.IsRaised())
            return false;
        switch (Tag)
        {
        case Kind::Any:
            return true;
        case Kind::String:
            return V.IsString();
        case Kind::Number:
            return V.IsNumber();
        case Kind::Bool:
            return V.IsBool();
        case Kind::Byte:
            return V.IsByte();
        case Kind::ScriptType:
            return V.IsNull() || (V.IsScriptObject() && V.AsScriptObject()->GetTypeDescriptor() == Descriptor);
        case Kind::Slow:
            return false;
        }
        return false;
    }
};

// 接收者通过 SetGcVisibleMember 追踪 Rows；所有持有引用（含原生对象间环引用）
// 均经由 VM 数组槽位保存，以复用正常的 GC 写屏障。
struct OrderedStorage
{
    struct Entry
    {
        VmValue Key;
        std::size_t Hash = 0;
        std::int32_t Prev = -1;
        std::int32_t Next = -1;
    };

    ScriptObject* Rows;
    std::vector<Entry> Entries;
    std::vector<std::int32_t> Buckets;
    std::size_t UsedBuckets = 0;
    std::int32_t Head = -1;
    std::int32_t Tail = -1;
    bool TypesResolved = false;
    FastTypeSlot KeyType;
    FastTypeSlot ValueType;

    explicit OrderedStorage(ScriptObject* Rows) : Rows(Rows)
    {
    }

    std::size_t Count() const noexcept
    {
        return Entries.size();
    }

    void EnsureTypes(Vm& Machine, const NativeObject& Self, bool HasValue) noexcept
    {
        if (TypesResolved)
            return;
        TypesResolved = true;
        const auto* Env = Machine.NativeInstanceEnvironment(Self);
        if (Env && Env->Kind == TypeKind::Apply)
        {
            if (Env->Children.size() > 1)
                KeyType = FastTypeSlot::From(Env->Children[1]);
            if (HasValue && Env->Children.size() > 2)
                ValueType = FastTypeSlot::From(Env->Children[2]);
        }
    }

    void Rehash(std::size_t NewCapacity)
    {
        Buckets.assign(NewCapacity, EmptyBucket);
        const std::size_t Mask = NewCapacity - 1;
        for (std::int32_t I = 0; I < static_cast<std::int32_t>(Entries.size()); ++I)
        {
            std::size_t Pos = Entries[I].Hash & Mask;
            while (Buckets[Pos] != EmptyBucket)
                Pos = (Pos + 1) & Mask;
            Buckets[Pos] = I;
        }
        UsedBuckets = Entries.size();
    }

    void EnsureCapacityForInsert()
    {
        if (Buckets.empty())
            Rehash(16);
        else if ((UsedBuckets + 1) * 10 >= Buckets.size() * 7)
            Rehash(Entries.size() * 2 >= Buckets.size() ? Buckets.size() * 2 : Buckets.size());
    }

    // 返回条目下标（未命中返回 -1）；调用方须保证 Hash 已由 TryHashVmKey 计算。
    std::int32_t FindSlot(VmValue Key, std::size_t Hash) const noexcept
    {
        if (Buckets.empty())
            return -1;
        const std::size_t Mask = Buckets.size() - 1;
        std::size_t Pos = Hash & Mask;
        for (;;)
        {
            const auto Slot = Buckets[Pos];
            if (Slot == EmptyBucket)
                return -1;
            if (Slot >= 0)
            {
                const auto& E = Entries[Slot];
                if (E.Hash == Hash && VmKeyEquals(E.Key, Key))
                    return Slot;
            }
            Pos = (Pos + 1) & Mask;
        }
    }

    bool HasVm(VmValue Key) const
    {
        std::size_t Hash = 0;
        if (!TryHashVmKey(Key, Hash))
            throw std::invalid_argument("NaN is not a collection key");
        return FindSlot(Key, Hash) >= 0;
    }

    bool InsertVm(VmValue Key, const VmValue* Item)
    {
        std::size_t Hash = 0;
        if (!TryHashVmKey(Key, Hash))
            throw std::invalid_argument("NaN is not a collection key");
        if (!Buckets.empty())
        {
            const std::size_t Mask = Buckets.size() - 1;
            std::size_t Pos = Hash & Mask;
            for (;;)
            {
                const auto Slot = Buckets[Pos];
                if (Slot == EmptyBucket)
                    break;
                if (Slot >= 0 && Entries[Slot].Hash == Hash && VmKeyEquals(Entries[Slot].Key, Key))
                {
                    if (Item)
                        Rows->SetArrayVmValue(static_cast<std::size_t>(Slot) * 2 + 1, *Item);
                    return false;
                }
                Pos = (Pos + 1) & Mask;
            }
        }
        EnsureCapacityForInsert();
        const std::size_t Mask = Buckets.size() - 1;
        std::size_t Pos = Hash & Mask;
        std::size_t InsertPos = Buckets.size();
        for (;;)
        {
            const auto Slot = Buckets[Pos];
            if (Slot == EmptyBucket)
            {
                if (InsertPos == Buckets.size())
                {
                    InsertPos = Pos;
                    ++UsedBuckets;
                }
                break;
            }
            if (Slot == TombstoneBucket && InsertPos == Buckets.size())
                InsertPos = Pos;
            Pos = (Pos + 1) & Mask;
        }
        const auto NewIndex = static_cast<std::int32_t>(Entries.size());
        const auto Before = Rows->GetArrayLength();
        try
        {
            if (!Rows->AppendArrayVmValue(Key))
                throw std::invalid_argument("invalid collection key");
            if (Item && !Rows->AppendArrayVmValue(*Item))
                throw std::invalid_argument("invalid collection value");
            Entry E{Key, Hash, Tail, -1};
            Entries.push_back(E);
            if (Tail >= 0)
                Entries[Tail].Next = NewIndex;
            else
                Head = NewIndex;
            Tail = NewIndex;
            Buckets[InsertPos] = NewIndex;
        }
        catch (...)
        {
            while (Rows->GetArrayLength() > Before)
                Rows->PopArrayVmValue();
            throw;
        }
        return true;
    }

    bool RemoveVm(VmValue Key, std::size_t Width)
    {
        std::size_t Hash = 0;
        if (!TryHashVmKey(Key, Hash))
            throw std::invalid_argument("NaN is not a collection key");
        if (Buckets.empty())
            return false;
        const std::size_t Mask = Buckets.size() - 1;
        std::size_t Pos = Hash & Mask;
        std::int32_t Index = -1;
        for (;;)
        {
            const auto Slot = Buckets[Pos];
            if (Slot == EmptyBucket)
                return false;
            if (Slot >= 0 && Entries[Slot].Hash == Hash && VmKeyEquals(Entries[Slot].Key, Key))
            {
                Index = Slot;
                break;
            }
            Pos = (Pos + 1) & Mask;
        }
        // 从插入顺序双向链表中摘除 Index
        const auto Prev = Entries[Index].Prev;
        const auto Next = Entries[Index].Next;
        if (Prev >= 0)
            Entries[Prev].Next = Next;
        else
            Head = Next;
        if (Next >= 0)
            Entries[Next].Prev = Prev;
        else
            Tail = Prev;
        Buckets[Pos] = TombstoneBucket;

        const auto Last = static_cast<std::int32_t>(Entries.size()) - 1;
        if (Index != Last)
        {
            for (std::size_t I = 0; I < Width; ++I)
                Rows->SwapArrayElements(static_cast<std::size_t>(Index) * Width + I,
                                        static_cast<std::size_t>(Last) * Width + I);
            Entries[Index] = Entries[Last];
            if (Entries[Index].Prev >= 0)
                Entries[Entries[Index].Prev].Next = Index;
            else
                Head = Index;
            if (Entries[Index].Next >= 0)
                Entries[Entries[Index].Next].Prev = Index;
            else
                Tail = Index;
            // 更新桶中指向 Last 的下标为 Index
            std::size_t MovePos = Entries[Index].Hash & Mask;
            while (Buckets[MovePos] != Last)
                MovePos = (MovePos + 1) & Mask;
            Buckets[MovePos] = Index;
        }
        Entries.pop_back();
        for (std::size_t I = 0; I < Width; ++I)
            Rows->PopArrayVmValue();
        return true;
    }

    void Clear() noexcept
    {
        Entries.clear();
        Buckets.clear();
        UsedBuckets = 0;
        Head = -1;
        Tail = -1;
        Rows->ClearArrayVmValues();
    }
};

struct MapStorage : OrderedStorage
{
    using OrderedStorage::OrderedStorage;
};

struct SetStorage : OrderedStorage
{
    using OrderedStorage::OrderedStorage;
};

template <class Storage, bool HasValue>
inline Storage* UnwrapAndEnsure(Vm& Machine, VmValue Receiver) noexcept
{
    auto* S = NativeClass<Storage>::FastGet(Receiver);
    if (!S)
        return nullptr;
    S->EnsureTypes(Machine, *Receiver.AsNativeObject(), HasValue);
    return S;
}

template <class Storage, bool HasValue>
bool RawIsEmpty(Vm& Machine, const VmValue* Args, std::size_t Count, VmValue& Out) noexcept
{
    if (Count != 1)
        return false;
    auto* S = UnwrapAndEnsure<Storage, HasValue>(Machine, Args[0]);
    if (!S)
        return false;
    Out = VmValue::FromBool(S->Count() == 0);
    return true;
}

template <class Storage, bool HasValue>
bool RawHas(Vm& Machine, const VmValue* Args, std::size_t Count, VmValue& Out) noexcept
{
    if (Count != 2)
        return false;
    auto* S = UnwrapAndEnsure<Storage, HasValue>(Machine, Args[0]);
    if (!S || !S->KeyType.FastMatches(Args[1]))
        return false;
    std::size_t Hash = 0;
    if (!TryHashVmKey(Args[1], Hash))
        return false;
    Out = VmValue::FromBool(S->FindSlot(Args[1], Hash) >= 0);
    return true;
}

template <class Storage, std::size_t Width>
bool RawRemove(Vm& Machine, const VmValue* Args, std::size_t Count, VmValue& Out) noexcept
{
    if (Count != 2)
        return false;
    auto* S = UnwrapAndEnsure<Storage, Width == 2>(Machine, Args[0]);
    if (!S || !S->KeyType.FastMatches(Args[1]))
        return false;
    std::size_t Hash = 0;
    if (!TryHashVmKey(Args[1], Hash))
        return false;
    try
    {
        Out = VmValue::FromBool(S->RemoveVm(Args[1], Width));
        return true;
    }
    catch (...)
    {
        return false;
    }
}

template <class Storage, bool HasValue>
bool RawClear(Vm& Machine, const VmValue* Args, std::size_t Count, VmValue& Out) noexcept
{
    if (Count != 1)
        return false;
    auto* S = UnwrapAndEnsure<Storage, HasValue>(Machine, Args[0]);
    if (!S)
        return false;
    S->Clear();
    Out = VmValue::Null();
    return true;
}

bool RawMapGet(Vm& Machine, const VmValue* Args, std::size_t Count, VmValue& Out) noexcept
{
    if (Count != 2)
        return false;
    auto* S = UnwrapAndEnsure<MapStorage, true>(Machine, Args[0]);
    if (!S || !S->KeyType.FastMatches(Args[1]))
        return false;
    std::size_t Hash = 0;
    if (!TryHashVmKey(Args[1], Hash))
        return false;
    const auto Slot = S->FindSlot(Args[1], Hash);
    if (Slot < 0)
        return false;
    Out = S->Rows->GetArrayVmValue(static_cast<std::size_t>(Slot) * 2 + 1);
    return true;
}

bool RawMapGetOrDefault(Vm& Machine, const VmValue* Args, std::size_t Count, VmValue& Out) noexcept
{
    if (Count != 3)
        return false;
    auto* S = UnwrapAndEnsure<MapStorage, true>(Machine, Args[0]);
    if (!S || !S->KeyType.FastMatches(Args[1]) || !S->ValueType.FastMatches(Args[2]))
        return false;
    std::size_t Hash = 0;
    if (!TryHashVmKey(Args[1], Hash))
        return false;
    const auto Slot = S->FindSlot(Args[1], Hash);
    Out = Slot >= 0 ? S->Rows->GetArrayVmValue(static_cast<std::size_t>(Slot) * 2 + 1) : Args[2];
    return true;
}

template <bool ReturnValue>
bool RawMapSet(Vm& Machine, const VmValue* Args, std::size_t Count, VmValue& Out) noexcept
{
    if (Count != 3)
        return false;
    auto* S = UnwrapAndEnsure<MapStorage, true>(Machine, Args[0]);
    if (!S || !S->KeyType.FastMatches(Args[1]) || !S->ValueType.FastMatches(Args[2]))
        return false;
    std::size_t Hash = 0;
    if (!TryHashVmKey(Args[1], Hash))
        return false;
    try
    {
        S->InsertVm(Args[1], &Args[2]);
        Out = ReturnValue ? Args[2] : VmValue::Null();
        return true;
    }
    catch (...)
    {
        return false;
    }
}

bool RawSetAdd(Vm& Machine, const VmValue* Args, std::size_t Count, VmValue& Out) noexcept
{
    if (Count != 2)
        return false;
    auto* S = UnwrapAndEnsure<SetStorage, false>(Machine, Args[0]);
    if (!S || !S->KeyType.FastMatches(Args[1]))
        return false;
    std::size_t Hash = 0;
    if (!TryHashVmKey(Args[1], Hash))
        return false;
    try
    {
        Out = VmValue::FromBool(S->InsertVm(Args[1], nullptr));
        return true;
    }
    catch (...)
    {
        return false;
    }
}

template <class Storage> Value Create(NativeClass<Storage>& Class)
{
    auto* Rows = Class.GetVm().CreateArray();
    auto Result = Class.New(Rows);
    Result.AsNativeObject()->SetGcVisibleMember("items", Value::FromScript(Rows));
    return Result;
}

template <class Storage>
auto RegisterCommon(NativeRegistry::ClassRegistration<Storage>& Class, NativeValueType Self, NativeParameter KeyParam,
                    std::size_t Width)
{
    auto Bind = [&Class](std::string Name, NativeSignature Sig, auto Body,
                         NativeCallMode Mode = NativeCallMode::Framed, RawNativeEntry Raw = nullptr)
    {
        Class.Method(
            std::move(Name), std::move(Sig),
            [Key = Class.Key, Body](NativeCallFrame& F) { return Body(Key.In(F.Machine()).Get(F.Receiver()), F); },
            Mode, Raw);
    };
    Class.StaticMethod("Create", {Self, {}},
                       [Key = Class.Key](NativeCallFrame& F) { return Create(Key.In(F.Machine())); });
    Class.Property("Count", T::Number, [](Storage& S) { return Value::Number(double(S.Count())); });
    Bind(
        "IsEmpty", {T::Bool, {}}, [](Storage& S, NativeCallFrame&) { return Value::Bool(S.Count() == 0); },
        NativeCallMode::Replayable, Width == 2 ? &RawIsEmpty<Storage, true> : &RawIsEmpty<Storage, false>);
    Bind(
        "Has", {T::Bool, {KeyParam}},
        [](Storage& S, NativeCallFrame& F) { return Value::Bool(S.HasVm(F.Machine().ImportValue(F.Argument(0)))); },
        NativeCallMode::Replayable, Width == 2 ? &RawHas<Storage, true> : &RawHas<Storage, false>);
    Bind(
        "Remove", {T::Bool, {KeyParam}},
        [Width](Storage& S, NativeCallFrame& F)
        { return Value::Bool(S.RemoveVm(F.Machine().ImportValue(F.Argument(0)), Width)); },
        NativeCallMode::Replayable, Width == 2 ? &RawRemove<Storage, 2> : &RawRemove<Storage, 1>);
    Bind(
        "Clear", {T::Void, {}},
        [](Storage& S, NativeCallFrame&)
        {
            S.Clear();
            return Value{};
        },
        NativeCallMode::Replayable, Width == 2 ? &RawClear<Storage, true> : &RawClear<Storage, false>);
    return Bind;
}

// 注册泛型 Map<K, V> 类型及其索引元方法、键值视图与增删查改接口。
void RegisterMap(NativeRegistry& Registry)
{
    auto Map = Registry.Class<MapStorage>("Map", {"K", "V"});
    NativeParameter Key{"key", Map.Type("K")}, Item{"value", Map.Type("V")};
    auto V = Item.Type;
    auto Bind = RegisterCommon(Map, Map.Type("Map<K, V>"), Key, 2);
    auto Get = [](MapStorage& S, NativeCallFrame& F)
    {
        auto KeyVm = F.Machine().ImportValue(F.Argument(0));
        std::size_t Hash = 0;
        if (!TryHashVmKey(KeyVm, Hash))
            throw std::invalid_argument("NaN is not a collection key");
        const auto Slot = S.FindSlot(KeyVm, Hash);
        if (Slot >= 0)
            return S.Rows->GetArrayElement(static_cast<std::size_t>(Slot) * 2 + 1);
        return F.Arguments().size() == 2 ? F.Argument(1) : Value::Error("Map key not found");
    };
    Bind("Get", {V, {Key}}, Get, NativeCallMode::Replayable, &RawMapGet);
    Bind("GetOrDefault", {V, {Key, {"fallback", V}}}, Get, NativeCallMode::Replayable, &RawMapGetOrDefault);
    Bind("meta:index", {V, {Key}}, Get, NativeCallMode::Replayable, &RawMapGet);
    Bind(
        "Set", {V, {Key, Item}},
        [](MapStorage& S, NativeCallFrame& F)
        {
            auto KeyVm = F.Machine().ImportValue(F.Argument(0));
            auto ValVm = F.Machine().ImportValue(F.Argument(1));
            S.InsertVm(KeyVm, &ValVm);
            return F.Argument(1);
        },
        NativeCallMode::Replayable, &RawMapSet<true>);
    Bind(
        "meta:index_set", {T::Void, {Key, Item}},
        [](MapStorage& S, NativeCallFrame& F)
        {
            auto KeyVm = F.Machine().ImportValue(F.Argument(0));
            auto ValVm = F.Machine().ImportValue(F.Argument(1));
            S.InsertVm(KeyVm, &ValVm);
            return Value{};
        },
        NativeCallMode::Replayable, &RawMapSet<false>);
    auto Column = [&](const char* Name, const char* Type, std::size_t Offset)
    {
        Bind(Name, {Map.Type(Type), {}},
             [Offset](MapStorage& S, NativeCallFrame& F)
             {
                 auto* Result = F.CreateArrayOfParameter(Offset);
                 for (auto I = S.Head; I >= 0; I = S.Entries[I].Next)
                     Result->AppendArrayVmValue(S.Rows->GetArrayVmValue(static_cast<std::size_t>(I) * 2 + Offset));
                 return Value::FromScript(Result);
             });
    };
    Column("Keys", "Array<K>", 0);
    Column("Values", "Array<V>", 1);
    Bind("Entries", {T::Array, {}},
         [](MapStorage& S, NativeCallFrame& F)
         {
             auto* Result = F.Machine().CreateArray();
             for (auto I = S.Head; I >= 0; I = S.Entries[I].Next)
             {
                 auto* Pair = F.Machine().CreateScriptObject();
                 Pair->SetRaw(Value::String("Key"), S.Rows->GetArrayElement(static_cast<std::size_t>(I) * 2));
                 Pair->SetRaw(Value::String("Value"), S.Rows->GetArrayElement(static_cast<std::size_t>(I) * 2 + 1));
                 Result->AppendArray(Value::FromScript(Pair));
             }
             return Value::FromScript(Result);
         });
}

// 注册泛型 Set<T> 类型及其集合运算（Union、Intersect、Difference）。
void RegisterSet(NativeRegistry& Registry)
{
    auto Set = Registry.Class<SetStorage>("Set", {"T"});
    auto Self = Set.Type("Set<T>");
    NativeParameter Item{"value", Set.Type("T")};
    auto Bind = RegisterCommon(Set, Self, Item, 1);
    Bind(
        "Add", {T::Bool, {Item}},
        [](SetStorage& S, NativeCallFrame& F)
        { return Value::Bool(S.InsertVm(F.Machine().ImportValue(F.Argument(0)), nullptr)); },
        NativeCallMode::Replayable, &RawSetAdd);
    Bind("ToArray", {Set.Type("Array<T>"), {}},
         [](SetStorage& S, NativeCallFrame& F)
         {
             auto* Result = F.CreateArrayOfParameter(0);
             for (auto I = S.Head; I >= 0; I = S.Entries[I].Next)
                 Result->AppendArrayVmValue(S.Rows->GetArrayVmValue(static_cast<std::size_t>(I)));
             return Value::FromScript(Result);
         });
    enum class Operation
    {
        Union,
        Intersect,
        Difference
    };
    auto Combine = [&](const char* Name, Operation Op)
    {
        Bind(Name, {Self, {{"other", Self}}},
             [Key = Set.Key, Op](SetStorage& S, NativeCallFrame& F)
             {
                 auto& Type = Key.In(F.Machine());
                 auto& Other = Type.Get(F.Argument(0));
                 auto* Environment = F.GetTypeEnvironment();
                 auto Result = Environment ? F.Machine().CallFactory(
                                                 Type.ClassValue().AsNativeObject()->GetMember(Value::String("Create")),
                                                 {}, *Environment)
                                           : Create(Type);
                 if (Result.IsError())
                     return Result;
                 auto& Out = Type.Get(Result);
                 for (auto I = S.Head; I >= 0; I = S.Entries[I].Next)
                 {
                     auto V = S.Rows->GetArrayVmValue(static_cast<std::size_t>(I));
                     if (Op == Operation::Union || Other.HasVm(V) == (Op == Operation::Intersect))
                         Out.InsertVm(V, nullptr);
                 }
                 if (Op == Operation::Union)
                     for (auto I = Other.Head; I >= 0; I = Other.Entries[I].Next)
                         Out.InsertVm(Other.Rows->GetArrayVmValue(static_cast<std::size_t>(I)), nullptr);
                 return Result;
             });
    };
    Combine("Union", Operation::Union);
    Combine("Intersect", Operation::Intersect);
    Combine("Difference", Operation::Difference);
}
} // namespace
} // namespace Feather::Collections

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModule()
{
    static const Feather::NativeModuleDescriptor Descriptor{
        {{0x45, 0x82, 0x3a, 0xad, 0x19, 0xda, 0x4f, 0x33, 0xac, 0x21, 0xa9, 0xbc, 0x14, 0x73, 0x68, 0x04}},
        "collections",
        nullptr};
    return &Descriptor;
}

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypes(Feather::NativeRegistry& Registry)
{
    Feather::Collections::RegisterMap(Registry);
    Feather::Collections::RegisterSet(Registry);
    Feather::Collections::RegisterAlgorithms(Registry);
}
