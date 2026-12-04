#pragma once

#include <Feather/Runtime.h>

namespace Feather::Foreign {
// Create the ffi namespace once per VM and return it from the host's import callback.
FEATHER_API Value Utilities(Vm& Machine);
}
