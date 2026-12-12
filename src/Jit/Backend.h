#pragma once
#include "../Vm/Internal.h"
namespace Feather::Jit {
// Resolve a boxed call without entering script or collecting. A miss leaves the call unexecuted.
const NativeFunction* ResolveCall(FeatherNativeActivation*, const VmValue* Constants, const VmValue* Window,
                        unsigned Count) noexcept;

struct NativeFunction {
    virtual ~NativeFunction() = default;
    NativeEntry Entry = nullptr;
    const void* DirectEntry = nullptr;
    const VmValue* Constants = nullptr;
    uint32_t EntrySignature = UINT32_MAX;
    bool Replayable = false;
    bool MayCollect = true;
    size_t Bytes = 0;
};
class Backend {
public:
    virtual ~Backend() = default;
    virtual std::unique_ptr<NativeFunction> Compile(const FunctionRuntime&, const bool* CollectionPending, size_t ByteBudget) = 0;
};
FEATHER_API std::unique_ptr<Backend> CreateX64Backend();
}
