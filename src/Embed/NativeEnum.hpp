#pragma once

#include <Feather/Runtime.h>

namespace Feather {
// The VM registry provides the same enum definition to native contracts,
// imported bytecode and reflection, including imports through distinct aliases.
class NativeEnumType final : public NativeObjectType {
public:
    NativeEnumType(Vm& Machine, NativeModuleGuid Id, const std::string& Name, std::shared_ptr<const Module> Owner)
        : NativeObjectType(Machine, Id, Name), Owner(std::move(Owner)) {}
    const std::shared_ptr<const Module> Owner;
};
}
