#include <Feather/NativeModule.h>
#include <cmath>
#include <list>
#include <variant>

namespace Feather::Collections {
void RegisterAlgorithms(NativeRegistry& Registry);

namespace {
using T = NativeValueType;
using Key = std::variant<std::monostate, bool, double, std::string, Object*>;

Key LookupKey(const Value& Input) {
    switch (Input.GetType()) {
    case ValueType::Null: return std::monostate{};
    case ValueType::Bool: return Input.AsBool();
    case ValueType::String: return Input.AsString();
    case ValueType::Number:
    case ValueType::Byte:
        if (std::isnan(Input.AsNumber())) throw std::invalid_argument("NaN is not a collection key");
        return Input.AsNumber();
    case ValueType::Object: return Input.AsObject();
    }
    throw std::logic_error("unknown collection key type");
}

// The receiver traces Rows via SetGcVisibleMember. All owning edges, including
// native-to-native cycles, go through VM array slots with normal write barriers.
struct OrderedStorage {
    ScriptObject* Rows;
    // Slots are dense for GC. Moving the last slot into a hole on removal
    // updates one list node and leaves iteration order intact.
    std::list<std::size_t> Order;
    using Position = std::list<std::size_t>::iterator;
    std::vector<Position> Slots;
    std::unordered_map<Key, Position> Positions;
    explicit OrderedStorage(ScriptObject* Rows) : Rows(Rows) {}

    std::size_t Count() const { return Positions.size(); }
    bool Has(const Value& KeyValue) const { return Positions.contains(LookupKey(KeyValue)); }
    bool Insert(const Value& KeyValue, const Value* Item) {
        auto [It, Added] = Positions.try_emplace(LookupKey(KeyValue), Order.end());
        if (!Added) {
            if (Item) Rows->SetRaw(Value::Number(double(*It->second * 2 + 1)), *Item);
            return false;
        }
        const auto Before = Rows->GetArrayLength();
        try {
            It->second = Order.insert(Order.end(), Slots.size());
            Slots.push_back(It->second);
            Rows->AppendArray(KeyValue);
            if (Item) Rows->AppendArray(*Item);
        } catch (...) {
            if (Rows->GetArrayLength() > Before) Rows->RemoveArrayAt(Before);
            if (It->second != Order.end()) {
                if (Slots.size() > *It->second) Slots.pop_back();
                Order.erase(It->second);
            }
            Positions.erase(It);
            throw;
        }
        return true;
    }
    bool Remove(const Value& KeyValue, std::size_t Width) {
        auto It = Positions.find(LookupKey(KeyValue));
        if (It == Positions.end()) return false;
        auto Node = It->second;
        auto Index = *Node;
        auto Last = Slots.size() - 1;
        if (Index != Last) {
            for (std::size_t I = 0; I < Width; ++I)
                Rows->SwapArrayElements(Index * Width + I, Last * Width + I);
            Slots[Index] = Slots.back();
            *Slots[Index] = Index;
        }
        Slots.pop_back();
        Order.erase(Node);
        Positions.erase(It);
        for (std::size_t I = 0; I < Width; ++I) Rows->RemoveArrayAt(Rows->GetArrayLength() - 1);
        return true;
    }
    void Clear() {
        Positions.clear();
        Order.clear();
        Slots.clear();
        while (Rows->GetArrayLength()) Rows->RemoveArrayAt(Rows->GetArrayLength() - 1);
    }
};

struct MapStorage : OrderedStorage { using OrderedStorage::OrderedStorage; };
struct SetStorage : OrderedStorage { using OrderedStorage::OrderedStorage; };

template<class Storage>
Value Create(NativeClass<Storage>& Class) {
    auto* Rows = Class.GetVm().CreateArray();
    auto Result = Class.New(Rows);
    Result.AsNativeObject()->SetGcVisibleMember("items", Value::FromScript(Rows));
    return Result;
}

template<class Storage>
auto RegisterCommon(NativeRegistry::ClassRegistration<Storage>& Class, NativeValueType Self,
                    NativeParameter KeyParam, std::size_t Width) {
    auto Bind = [&Class](std::string Name, NativeSignature Sig, auto Body) {
        Class.Method(std::move(Name), std::move(Sig), [Key = Class.Key, Body](NativeCallFrame& F) {
            return Body(Key.In(F.Machine()).Get(F.Receiver()), F);
        });
    };
    Class.StaticMethod("Create", {Self, {}}, [Key = Class.Key](NativeCallFrame& F) { return Create(Key.In(F.Machine())); });
    Class.Property("Count", T::Number, [](Storage& S) { return Value::Number(double(S.Count())); });
    Bind("IsEmpty", {T::Bool, {}}, [](Storage& S, NativeCallFrame&) { return Value::Bool(S.Count() == 0); });
    Bind("Has", {T::Bool, {KeyParam}}, [](Storage& S, NativeCallFrame& F) { return Value::Bool(S.Has(F.Argument(0))); });
    Bind("Remove", {T::Bool, {KeyParam}}, [Width](Storage& S, NativeCallFrame& F) {
        return Value::Bool(S.Remove(F.Argument(0), Width));
    });
    Bind("Clear", {T::Void, {}}, [](Storage& S, NativeCallFrame&) { S.Clear(); return Value{}; });
    return Bind;
}

void RegisterMap(NativeRegistry& Registry) {
    auto Map = Registry.Class<MapStorage>("Map", {"K", "V"});
    NativeParameter Key{"key", Map.Type("K")}, Item{"value", Map.Type("V")};
    auto V = Item.Type;
    auto Bind = RegisterCommon(Map, Map.Type("Map<K, V>"), Key, 2);
    auto Get = [](MapStorage& S, NativeCallFrame& F) {
        auto It = S.Positions.find(LookupKey(F.Argument(0)));
        if (It != S.Positions.end()) return S.Rows->GetArrayElement(*It->second * 2 + 1);
        return F.Arguments().size() == 2 ? F.Argument(1) : Value::Error("Map key not found");
    };
    Bind("Get", {V, {Key}}, Get);
    Bind("GetOrDefault", {V, {Key, {"fallback", V}}}, Get);
    Bind("meta:index", {V, {Key}}, Get);
    Bind("Set", {V, {Key, Item}}, [](MapStorage& S, NativeCallFrame& F) {
        S.Insert(F.Argument(0), &F.Argument(1));
        return F.Argument(1);
    });
    Bind("meta:index_set", {T::Void, {Key, Item}}, [](MapStorage& S, NativeCallFrame& F) {
        S.Insert(F.Argument(0), &F.Argument(1));
        return Value{};
    });
    auto Column = [&](const char* Name, const char* Type, std::size_t Offset) {
        Bind(Name, {Map.Type(Type), {}}, [Offset](MapStorage& S, NativeCallFrame& F) {
            auto* Result = F.CreateArrayOfParameter(Offset);
            for (auto I : S.Order) Result->AppendArray(S.Rows->GetArrayElement(I * 2 + Offset));
            return Value::FromScript(Result);
        });
    };
    Column("Keys", "Array<K>", 0);
    Column("Values", "Array<V>", 1);
    Bind("Entries", {T::Array, {}}, [](MapStorage& S, NativeCallFrame& F) {
        auto* Result = F.Machine().CreateArray();
        for (auto I : S.Order) {
            auto* Pair = F.Machine().CreateScriptObject();
            Pair->SetRaw(Value::String("Key"), S.Rows->GetArrayElement(I * 2));
            Pair->SetRaw(Value::String("Value"), S.Rows->GetArrayElement(I * 2 + 1));
            Result->AppendArray(Value::FromScript(Pair));
        }
        return Value::FromScript(Result);
    });
}

void RegisterSet(NativeRegistry& Registry) {
    auto Set = Registry.Class<SetStorage>("Set", {"T"});
    auto Self = Set.Type("Set<T>");
    NativeParameter Item{"value", Set.Type("T")};
    auto Bind = RegisterCommon(Set, Self, Item, 1);
    Bind("Add", {T::Bool, {Item}}, [](SetStorage& S, NativeCallFrame& F) {
        return Value::Bool(S.Insert(F.Argument(0), nullptr));
    });
    Bind("ToArray", {Set.Type("Array<T>"), {}}, [](SetStorage& S, NativeCallFrame& F) {
        auto* Result = F.CreateArrayOfParameter(0);
        for (auto I : S.Order) Result->AppendArray(S.Rows->GetArrayElement(I));
        return Value::FromScript(Result);
    });
    enum class Operation { Union, Intersect, Difference };
    auto Combine = [&](const char* Name, Operation Op) {
        Bind(Name, {Self, {{"other", Self}}}, [Key = Set.Key, Op](SetStorage& S, NativeCallFrame& F) {
            auto& Type = Key.In(F.Machine());
            auto& Other = Type.Get(F.Argument(0));
            auto* Environment = F.GetTypeEnvironment();
            auto Result = Environment
                ? F.Machine().CallFactory(Type.ClassValue().AsNativeObject()->GetMember(Value::String("Create")), {}, *Environment)
                : Create(Type);
            if (Result.IsError()) return Result;
            auto& Out = Type.Get(Result);
            for (auto I : S.Order) {
                auto V = S.Rows->GetArrayElement(I);
                if (Op == Operation::Union || Other.Has(V) == (Op == Operation::Intersect))
                    Out.Insert(V, nullptr);
            }
            if (Op == Operation::Union)
                for (auto I : Other.Order) Out.Insert(Other.Rows->GetArrayElement(I), nullptr);
            return Result;
        });
    };
    Combine("Union", Operation::Union);
    Combine("Intersect", Operation::Intersect);
    Combine("Difference", Operation::Difference);
}
}
}

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModuleV3() {
    static const Feather::NativeModuleDescriptor Descriptor{
        {{0x45,0x82,0x3a,0xad,0x19,0xda,0x4f,0x33,0xac,0x21,0xa9,0xbc,0x14,0x73,0x68,0x04}}, "collections", nullptr};
    return &Descriptor;
}

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypesV3(Feather::NativeRegistry& Registry) {
    Feather::Collections::RegisterMap(Registry);
    Feather::Collections::RegisterSet(Registry);
    Feather::Collections::RegisterAlgorithms(Registry);
}
