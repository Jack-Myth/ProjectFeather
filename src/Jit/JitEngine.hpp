#pragma once
#include "Backend.hpp"
#include "JitConfig.hpp"

namespace Feather::Jit {
// VM execution is owner-thread confined. Worker VMs have independent ICs
// and executable allocators.
class Engine {
public:
    const NativeFunction* Warm(const FunctionRuntime&, const bool* CollectionPending);
    JitMode Mode = JitMode::Auto;
    size_t Count() const { return Functions.size(); }
private:
    std::unique_ptr<Backend> Emitter;
    std::vector<std::unique_ptr<NativeFunction>> Functions;
    size_t CodeBytes = 0;
};
}
