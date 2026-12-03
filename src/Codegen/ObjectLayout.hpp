#pragma once
#include "../Vm/Internal.hpp"
namespace Feather {
// Offsets are local to this runtime build. No STL layout is exposed to code.
struct NativeObjectLayout {
    static constexpr int Shape = offsetof(ScriptObject, Shape);
    static constexpr int Fields = offsetof(ScriptObject, Slots) + offsetof(ScriptObject::StorageView, Data);
    static constexpr int FieldCount = offsetof(ScriptObject, Slots) + offsetof(ScriptObject::StorageView, Count);
    static constexpr int OwnerVm = offsetof(ScriptObject, Owner);
    static constexpr int Age = offsetof(ScriptObject, Age);
    static constexpr int Indexed = offsetof(ScriptObject, Indexed);
    static constexpr int Data = offsetof(ScriptObject, ArrayView) + offsetof(ScriptObject::StorageView, Data);
    static constexpr int Count = offsetof(ScriptObject, ArrayView) + offsetof(ScriptObject::StorageView, Count);
};
}
