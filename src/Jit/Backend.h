#pragma once
#include "../Vm/Internal.h"
namespace Feather::Jit {
struct NativeFunction {
    virtual ~NativeFunction() = default;
    std::vector<NativeEntry> Entries;
    ReplayEntry Replay = nullptr;
    bool Pure = false;
    size_t Bytes = 0;
};
class Backend {
public:
    virtual ~Backend() = default;
    virtual std::unique_ptr<NativeFunction> Compile(const FunctionRuntime&, const bool* CollectionPending, size_t ByteBudget) = 0;
};
FEATHER_API std::unique_ptr<Backend> CreateX64Backend();
}
