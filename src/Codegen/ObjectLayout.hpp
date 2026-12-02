#pragma once
#include "../Vm/Internal.hpp"
namespace Feather {
// Offsets are local to this runtime build. No STL layout is exposed to code.
struct NativeObjectLayout {
    static constexpr int Shape = offsetof(ScriptObject, Shape);
    static constexpr int Capacity = offsetof(ScriptObject, SlotCapacity);
    static constexpr int Inline = offsetof(ScriptObject, InlineSlots);
    static constexpr int InlineCount = std::extent_v<decltype(ScriptObject::InlineSlots)>;
    static constexpr int Indexed = offsetof(ScriptObject, Indexed);
    static constexpr int Data = offsetof(ScriptObject, ArrayView) + offsetof(ScriptObject::ArrayStorageView, Data);
    static constexpr int Count = offsetof(ScriptObject, ArrayView) + offsetof(ScriptObject::ArrayStorageView, Count);
};
}
