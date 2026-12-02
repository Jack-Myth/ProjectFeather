#pragma once
#include "../Vm/Internal.hpp"
namespace Feather::Jit {
inline constexpr uint32_t NativeReturn = uint32_t{1} << 31;
using NativeEntry = uint32_t (*)(VmValue* Registers, VmValue* Result);
struct NativeFunction {
    virtual ~NativeFunction() = default;
    std::vector<NativeEntry> Entries;
    size_t Bytes = 0;
};
class Backend {
public:
    virtual ~Backend() = default;
    virtual std::unique_ptr<NativeFunction> Compile(const FunctionRuntime&, const bool* CollectionPending, size_t ByteBudget) = 0;
};
std::unique_ptr<Backend> CreateX64Backend();
}
