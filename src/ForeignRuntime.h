#pragma once
#include <Feather/Ffi.h>

namespace Feather::Foreign {
Value Bind(Vm& Machine, const std::string& Signature);
bool MatchesCallback(const Value& Input, std::string_view Signature);
Value CallbackAddress(Vm& Machine, const Value& Input, std::string_view Signature);
}
