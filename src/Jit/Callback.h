#pragma once
#include "../ForeignAbi.hpp"
#include "../Codegen/RuntimeAbi.h"
#include <Feather/Detail/VmValue.hpp>
#include <span>

namespace Feather { enum class JitMode; }
namespace Feather::Jit {
struct CallbackDirect {
    const FeatherDirectContext* Context = nullptr;
    const void* const* Entry = nullptr;
    const uint32_t* Budget = nullptr;
    const JitMode* Mode = nullptr;
    uint32_t OwnerThreadId = 0;
    bool PendingError = false;
};
class CallbackArena {
public:
    using Entry = uint64_t (*)(void*, VmValue*) noexcept;
    virtual ~CallbackArena() = default;
    virtual std::shared_ptr<void> Compile(std::span<const Foreign::Parameter>, Foreign::Kind,
                                          void* Callback, CallbackDirect&, Entry Invoke) = 0;
};
std::shared_ptr<CallbackArena> CreateCallbackArena();
}
