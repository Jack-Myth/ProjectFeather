#pragma once
#include <Feather/Runtime.h>

namespace Feather::Foreign {
Value Bind(Vm& Machine, const std::string& Signature);
bool MatchesCallback(const Value& Input, std::string_view Signature);
Value CallbackAddress(Vm& Machine, const Value& Input, std::string_view Signature);
bool IsPointer(const Value& Input);
}
