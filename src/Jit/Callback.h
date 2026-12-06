#pragma once
#include "../ForeignAbi.hpp"
#include <Feather/Detail/VmValue.hpp>
#include <span>

namespace Feather::Jit {
class CallbackArena {
public:
    using Entry = uint64_t (*)(void*, VmValue*) noexcept;
    virtual ~CallbackArena() = default;
    virtual std::shared_ptr<void> Compile(std::span<const Foreign::Parameter>, Foreign::Kind,
                                          void* Callback, Entry Invoke) = 0;
};
std::shared_ptr<CallbackArena> CreateCallbackArena();
}
