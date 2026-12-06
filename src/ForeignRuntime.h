#pragma once
#include <Feather/Ffi.h>
#include "Codegen/Sites.h"

namespace Feather::Foreign {
VmValue Invoke(Vm& Machine, Codegen::ForeignSite& Site, const std::string& Signature,
               std::span<VmValue> Args, bool LocalCells, VmValue& ResultSlot);
const void* PointerSlot(VmValue Value) noexcept;
uint64_t BoxResult(void* Binding, uint32_t Position, uint64_t Bits, uint64_t Previous);
bool MatchesCallback(const Value& Input, std::string_view Signature);
Value CallbackAddress(Vm& Machine, const Value& Input, std::string_view Signature);
}
