#pragma once
#include "../Vm/Internal.hpp"
namespace Feather::Jit {
inline constexpr uint32_t NativeReturn = uint32_t{1} << 31;
// Shared by a region and its speculative leaf. The latter cannot call again.
struct Activation {
    VmValue Result;
    size_t FrameDepth;
};
struct NativeFunction {
    virtual ~NativeFunction() = default;
    std::vector<NativeEntry> Entries;
    NativeEntry Leaf = nullptr;
    size_t Bytes = 0;
};
class Backend {
public:
    virtual ~Backend() = default;
    virtual std::unique_ptr<NativeFunction> Compile(const FunctionRuntime&, const bool* CollectionPending, size_t ByteBudget) = 0;
};
std::unique_ptr<Backend> CreateX64Backend();
}
