#include "../src/Aot/Format.hpp"
#include <Feather/Export.hpp>
extern "C" FEATHER_NATIVE_EXPORT const FeatherAotBundle* FeatherAotQueryModule() {
    static constexpr FeatherAotModule Placeholder{};
    static constexpr FeatherAotBundle WrongAbi{Feather::Aot::Magic, Feather::Aot::FormatVersion,
        Feather::Aot::CurrentTarget(), 99, sizeof(FeatherRuntimeAbi), 1, &Placeholder};
    return &WrongAbi;
}
