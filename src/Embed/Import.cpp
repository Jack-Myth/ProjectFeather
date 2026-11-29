#include <Feather/Import.hpp>

#include <stdexcept>
#include <utility>

namespace Feather {

void RegisterModuleImport(Vm& Machine, ModuleImportCallback Callback) {
    if (!Callback) throw std::invalid_argument("module import callback is empty");
    Machine.ImportCallback = std::make_shared<ModuleImportCallback>(std::move(Callback));
}

} // namespace Feather
