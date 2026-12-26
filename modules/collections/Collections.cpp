// collections 原生模块入口：实现保持插入顺序的泛型 Map<K, V>、Set<T> 容器并注册数组算法。
#include <Feather/NativeModule.h>
#include <cmath>
#include <list>
#include <variant>

namespace Feather::Collections
{
void RegisterAlgorithms(NativeRegistry& Registry);

namespace
{
using T = NativeValueType;
using Key = std::variant<std::monostate, bool, double, std::string, Object*>;
using KeyView = std::variant<std::monostate, bool, double, std::string_view, Object*>;

struct KeyHash
{
    using is_transparent = void;

    template <class K> std::size_t operator()(const K& V) const noexcept
    {
        switch (V.index())
        {
        case 0:
            return 0x9e3779b97f4a7c15ULL;
        case 1:
            return std::hash<bool>{}(std::get<1>(V)) ^ 1u;
        case 2:
        {
            double D = std::get<2>(V);
            return std::hash<double>{}(D == 0.0 ? 0.0 : D) ^ 2u;
        }
        case 3:
            return std::hash<std::string_view>{}(std::get<3>(V)) ^ 3u;
        case 4:
            return std::hash<Object*>{}(std::get<4>(V)) ^ 4u;
        }
        return 0;
    }
};

struct KeyEqual
{
    using is_transparent = void;

    template <class A, class B> bool operator()(const A& L, const B& R) const noexcept
    {
        if (L.index() != R.index())
            return false;
        switch (L.index())
        {
        case 0:
            return true;
        case 1:
            return std::get<1>(L) == std::get<1>(R);
        case 2:
            return std::get<2>(L) == std::get<2>(R);
        case 3:
            return std::string_view(std::get<3>(L)) == std::string_view(std::get<3>(R));
        case 4:
            return std::get<4>(L) == std::get<4>(R);
        }
        return false;
    }
};

// 将脚本值转换为零拷贝哈希查找键视图（拒绝 NaN，避免破坏哈希与相等性语义）。
KeyView LookupKeyView(const Value& Input)
{
    switch (Input.GetType())
    {
    case ValueType::Null:
        return std::monostate{};
    case ValueType::Bool:
        return Input.AsBool();
    case ValueType::String:
        return std::string_view(Input.AsString());
    case ValueType::Number:
    case ValueType::Byte:
        if (std::isnan(Input.AsNumber()))
            throw std::invalid_argument("NaN is not a collection key");
        return Input.AsNumber();
    case ValueType::Object:
        return Input.AsObject();
    }
    throw std::logic_error("unknown collection key type");
}

Key OwnKey(const KeyView& View)
{
    switch (View.index())
    {
    case 0:
        return std::monostate{};
    case 1:
        return std::get<1>(View);
    case 2:
        return std::get<2>(View);
    case 3:
        return std::string(std::get<3>(View));
    case 4:
        return std::get<4>(View);
    }
    return std::monostate{};
}

// 接收者通过 SetGcVisibleMember 追踪 Rows；所有持有引用（含原生对象间环引用）
// 均经由 VM 数组槽位保存，以复用正常的 GC 写屏障。
struct OrderedStorage
{
    ScriptObject* Rows;
    // 槽位对 GC 保持紧凑：删除时将末尾槽位交换到空洞，仅更新单个链表节点，同时保持插入遍历顺序不变。
    std::list<std::size_t> Order;
    using Position = std::list<std::size_t>::iterator;
    std::vector<Position> Slots;
    std::unordered_map<Key, Position, KeyHash, KeyEqual> Positions;

    explicit OrderedStorage(ScriptObject* Rows) : Rows(Rows)
    {
    }

    std::size_t Count() const
    {
        return Positions.size();
    }

    bool Has(const Value& KeyValue) const
    {
        return Positions.find(LookupKeyView(KeyValue)) != Positions.end();
    }

    bool Insert(const Value& KeyValue, const Value* Item)
    {
        auto View = LookupKeyView(KeyValue);
        if (auto Existing = Positions.find(View); Existing != Positions.end())
        {
            if (Item)
                Rows->SetRaw(Value::Number(double(*Existing->second * 2 + 1)), *Item);
            return false;
        }
        auto [It, Added] = Positions.try_emplace(OwnKey(View), Order.end());
        const auto Before = Rows->GetArrayLength();
        try
        {
            It->second = Order.insert(Order.end(), Slots.size());
            Slots.push_back(It->second);
            Rows->AppendArray(KeyValue);
            if (Item)
                Rows->AppendArray(*Item);
        }
        catch (...)
        {
            if (Rows->GetArrayLength() > Before)
                Rows->RemoveArrayAt(Before);
            if (It->second != Order.end())
            {
                if (Slots.size() > *It->second)
                    Slots.pop_back();
                Order.erase(It->second);
            }
            Positions.erase(It);
            throw;
        }
        return true;
    }

    bool Remove(const Value& KeyValue, std::size_t Width)
    {
        auto It = Positions.find(LookupKeyView(KeyValue));
        if (It == Positions.end())
            return false;
        auto Node = It->second;
        auto Index = *Node;
        auto Last = Slots.size() - 1;
        if (Index != Last)
        {
            for (std::size_t I = 0; I < Width; ++I)
                Rows->SwapArrayElements(Index * Width + I, Last * Width + I);
            Slots[Index] = Slots.back();
            *Slots[Index] = Index;
        }
        Slots.pop_back();
        Order.erase(Node);
        Positions.erase(It);
        for (std::size_t I = 0; I < Width; ++I)
            Rows->RemoveArrayAt(Rows->GetArrayLength() - 1);
        return true;
    }

    void Clear()
    {
        Positions.clear();
        Order.clear();
        Slots.clear();
        while (Rows->GetArrayLength())
            Rows->RemoveArrayAt(Rows->GetArrayLength() - 1);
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
                         NativeCallMode Mode = NativeCallMode::Framed)
    {
        Class.Method(
            std::move(Name), std::move(Sig),
            [Key = Class.Key, Body](NativeCallFrame& F) { return Body(Key.In(F.Machine()).Get(F.Receiver()), F); },
            Mode);
    };
    Class.StaticMethod("Create", {Self, {}},
                       [Key = Class.Key](NativeCallFrame& F) { return Create(Key.In(F.Machine())); });
    Class.Property("Count", T::Number, [](Storage& S) { return Value::Number(double(S.Count())); });
    Bind(
        "IsEmpty", {T::Bool, {}}, [](Storage& S, NativeCallFrame&) { return Value::Bool(S.Count() == 0); },
        NativeCallMode::Replayable);
    Bind(
        "Has", {T::Bool, {KeyParam}},
        [](Storage& S, NativeCallFrame& F) { return Value::Bool(S.Has(F.Argument(0))); }, NativeCallMode::Replayable);
    Bind(
        "Remove", {T::Bool, {KeyParam}},
        [Width](Storage& S, NativeCallFrame& F) { return Value::Bool(S.Remove(F.Argument(0), Width)); },
        NativeCallMode::Replayable);
    Bind("Clear", {T::Void, {}},
         [](Storage& S, NativeCallFrame&)
         {
             S.Clear();
             return Value{};
         });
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
        auto It = S.Positions.find(LookupKeyView(F.Argument(0)));
        if (It != S.Positions.end())
            return S.Rows->GetArrayElement(*It->second * 2 + 1);
        return F.Arguments().size() == 2 ? F.Argument(1) : Value::Error("Map key not found");
    };
    Bind("Get", {V, {Key}}, Get, NativeCallMode::Replayable);
    Bind("GetOrDefault", {V, {Key, {"fallback", V}}}, Get, NativeCallMode::Replayable);
    Bind("meta:index", {V, {Key}}, Get, NativeCallMode::Replayable);
    Bind(
        "Set", {V, {Key, Item}},
        [](MapStorage& S, NativeCallFrame& F)
        {
            S.Insert(F.Argument(0), &F.Argument(1));
            return F.Argument(1);
        },
        NativeCallMode::Replayable);
    Bind(
        "meta:index_set", {T::Void, {Key, Item}},
        [](MapStorage& S, NativeCallFrame& F)
        {
            S.Insert(F.Argument(0), &F.Argument(1));
            return Value{};
        },
        NativeCallMode::Replayable);
    auto Column = [&](const char* Name, const char* Type, std::size_t Offset)
    {
        Bind(Name, {Map.Type(Type), {}},
             [Offset](MapStorage& S, NativeCallFrame& F)
             {
                 auto* Result = F.CreateArrayOfParameter(Offset);
                 for (auto I : S.Order)
                     Result->AppendArray(S.Rows->GetArrayElement(I * 2 + Offset));
                 return Value::FromScript(Result);
             });
    };
    Column("Keys", "Array<K>", 0);
    Column("Values", "Array<V>", 1);
    Bind("Entries", {T::Array, {}},
         [](MapStorage& S, NativeCallFrame& F)
         {
             auto* Result = F.Machine().CreateArray();
             for (auto I : S.Order)
             {
                 auto* Pair = F.Machine().CreateScriptObject();
                 Pair->SetRaw(Value::String("Key"), S.Rows->GetArrayElement(I * 2));
                 Pair->SetRaw(Value::String("Value"), S.Rows->GetArrayElement(I * 2 + 1));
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
        [](SetStorage& S, NativeCallFrame& F) { return Value::Bool(S.Insert(F.Argument(0), nullptr)); },
        NativeCallMode::Replayable);
    Bind("ToArray", {Set.Type("Array<T>"), {}},
         [](SetStorage& S, NativeCallFrame& F)
         {
             auto* Result = F.CreateArrayOfParameter(0);
             for (auto I : S.Order)
                 Result->AppendArray(S.Rows->GetArrayElement(I));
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
                 for (auto I : S.Order)
                 {
                     auto V = S.Rows->GetArrayElement(I);
                     if (Op == Operation::Union || Other.Has(V) == (Op == Operation::Intersect))
                         Out.Insert(V, nullptr);
                 }
                 if (Op == Operation::Union)
                     for (auto I : Other.Order)
                         Out.Insert(Other.Rows->GetArrayElement(I), nullptr);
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
