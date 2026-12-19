#pragma once
#include <Feather/NativeModule.h>

inline void RegisterGenericFixture(Feather::NativeRegistry& Registry)
{
    using namespace Feather;
    Registry.Function("Read", {NativeValueType::Number, {}}, [](NativeCallFrame&) { return Value::Number(1); });

    struct Slot
    {
        Value Item;
    };

    auto IO = Registry.Class<Slot>("IO");
    auto Handle = IO.Class<Slot>("Handle");
    auto Make = [Key = Handle.Key](NativeCallFrame& Frame)
    {
        return Key.In(Frame.Machine()).New(Frame.Argument(0));
    };
    Handle.Constructor({{"value", NativeValueType::Number}}, Make);
    Handle.StaticMethod("Open", {Handle.Key.Id, {{"value", NativeValueType::Number}}}, Make);
    Handle.Method("Read", {NativeValueType::Number, {}}, [Key = Handle.Key](NativeCallFrame& Frame)
                  { return Key.In(Frame.Machine()).Get(Frame.Receiver()).Item; });
    auto Resource = IO.ResourceClass<NativeClass<Slot>>("Resource");
    IO.StaticMethod("Acquire", {Resource, {}}, [Resource](NativeCallFrame& Frame)
                    { return static_cast<NativeClass<Slot>*>(Frame.Machine().FindNativeObjectType(Resource))->New(); });
    auto State = IO.Enum("State", {{"Closed", 0}, {"Open", 3}});
    Handle.Property("State", State, [](Slot&) { return Value::Number(3); });
    IO.StaticMethod("BadState", {State, {}}, [](NativeCallFrame&) { return Value::Number(8); });
    IO.StaticMethod("StateOf", {State, {{"handle", Handle.Key.Id}}}, [](NativeCallFrame&) { return Value::Number(3); });
    auto Box = Registry.Class<Slot>("Map", {"K", "V"});
    auto K = Box.Type("K");
    auto V = Box.Type("V");
    Box.StaticMethod("Create", {Box.Type("Map<K, V>"), {}},
                     [Key = Box.Key](NativeCallFrame& F) { return Key.In(F.Machine()).New(); });
    Box.Property("Value", V, [](Slot& S) { return S.Item; });
    Box.Method("Keys", {Box.Type("Array<K>"), {}},
               [](NativeCallFrame& F) { return Value::FromScript(F.CreateArrayOfParameter(0)); });
    Box.Method("meta:index", {V, {{"key", K}}},
               [Key = Box.Key](NativeCallFrame& F) { return Key.In(F.Machine()).Get(F.Receiver()).Item; });
    Box.Method("meta:index_set", {NativeValueType::Void, {{"key", K}, {"value", V}}},
               [Key = Box.Key](NativeCallFrame& F)
               {
                   F.Receiver().AsNativeObject()->SetGcVisibleMember("Item", F.Argument(1));
                   Key.In(F.Machine()).Get(F.Receiver()).Item = F.Argument(1);
                   return Value{};
               });
}
