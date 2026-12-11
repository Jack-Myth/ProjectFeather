#pragma once
#include "../Vm/Internal.h"
#include <Feather/ByteBuffer.h>
namespace Feather {
// Offsets are local to this runtime build. No STL layout is exposed to code.
struct NativeObjectLayout {
    static const ObjectShape* ShapeOf(const ScriptObject& Object) { return Object.Shape; }
    static constexpr int Shape = offsetof(ScriptObject, Shape);
    static constexpr int Locations = offsetof(ObjectShape, Locations);
    static constexpr int Fields = offsetof(ScriptObject, Slots) + offsetof(ScriptObject::StorageView, Data);
    static constexpr int FieldCount = offsetof(ScriptObject, Slots) + offsetof(ScriptObject::StorageView, Count);
    static constexpr int OwnerVm = offsetof(ScriptObject, Owner);
    static constexpr int Age = offsetof(ScriptObject, Age);
    static constexpr int Indexed = offsetof(ScriptObject, Indexed);
    static constexpr int InstanceType = offsetof(ScriptObject, InstanceType);
    static constexpr int ElementMask = offsetof(ScriptObject, ElementMask);
    static constexpr int StoreMask = offsetof(ScriptObject, StoreMask);
    using Storage = ScriptObject::ArrayStorage;
    static constexpr int Data = offsetof(ScriptObject, Elements) + offsetof(Storage, Data);
    static constexpr int Count = offsetof(ScriptObject, Elements) + offsetof(Storage, Size);
    static constexpr int Capacity = offsetof(ScriptObject, Elements) + offsetof(Storage, Capacity);
    static constexpr int Kind = offsetof(ScriptObject, Elements) + offsetof(Storage, Kind);
    static constexpr int RememberedNext = offsetof(ScriptObject, RememberedNext);
    static constexpr int RememberedHead = offsetof(Vm, RememberedHead);
};
}
