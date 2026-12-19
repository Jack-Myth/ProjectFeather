#include "../src/Aot/Format.h"
#include <Feather/Export.h>

extern "C" FEATHER_NATIVE_EXPORT const FeatherAotHeader* FeatherAotQueryModule()
{
    static_assert(FeatherRuntimeAbiVersion == 39 && Feather::Aot::FormatVersion == 18);
    static constexpr FeatherAotModule Placeholder{};
    static constexpr FeatherAotHeader WrongAbi{Feather::Aot::Magic,
                                               Feather::Aot::FormatVersion,
                                               Feather::Aot::CurrentTarget(),
                                               FeatherRuntimeAbiVersion - 1,
                                               sizeof(FeatherRuntimeAbi),
                                               1,
                                               1,
                                               &Placeholder,
                                               0};
    return &WrongAbi;
}
