#include "GenericFixture.hpp"

namespace
{
using namespace Feather;

constexpr NativeModuleGuid Guid{{0x39}};

Value Create(const NativeModuleContext&)
{
    throw std::logic_error("declaration export executed runtime initialization");
}
} // namespace

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypes(Feather::NativeRegistry& Registry)
{
    RegisterGenericFixture(Registry);
}

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModule()
{
    static const NativeModuleDescriptor Descriptor{Guid, "exportonly", &Create};
    return &Descriptor;
}
