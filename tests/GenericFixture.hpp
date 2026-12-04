#pragma once
#include <Feather/NativeModule.h>

inline void RegisterGenericFixture(Feather::NativeRegistry& Registry) {
    using namespace Feather;
    Registry.Function("Read", {NativeValueType::Number, {}}, [](NativeCallFrame&) { return Value::Number(1); });
    struct Slot { Value Item; };
    auto Box = Registry.Class<Slot>("Map", {"K", "V"});
    auto K = Box.Type("K");
    auto V = Box.Type("V");
    Box.StaticMethod("Create", {Box.Type("Map<K, V>"), {}},
        [Key = Box.Key](NativeCallFrame& F) { return Key.In(F.Machine()).New(); });
    Box.Property("Value", V, [](Slot& S) { return S.Item; });
    Box.Method("Keys", {Box.Type("Array<K>"), {}}, [](NativeCallFrame& F) {
        return Value::FromScript(F.Machine().CreateArray());
    });
    Box.Method("meta:index", {V, {{"key", K}}}, [Key = Box.Key](NativeCallFrame& F) {
        return Key.In(F.Machine()).Get(F.Receiver()).Item;
    });
    Box.Method("meta:index_set", {NativeValueType::Void, {{"key", K}, {"value", V}}}, [Key = Box.Key](NativeCallFrame& F) {
        F.Receiver().AsNativeObject()->SetGcVisibleMember("Item", F.Argument(1));
        Key.In(F.Machine()).Get(F.Receiver()).Item = F.Argument(1);
        return Value{};
    });
}
