#pragma once

#include <Feather/Runtime.hpp>

namespace Feather {

// Install one resolver for the VM. Every module passes its own caller ID.
FEATHER_API void RegisterModuleImport(Vm& Machine, ModuleImportCallback Callback);

} // namespace Feather
