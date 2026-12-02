#include "../src/Aot/Format.hpp"
extern "C" __declspec(dllexport) const FeatherAotBundle* FeatherAotQueryModule() {
    static constexpr FeatherAotModule Placeholder{};
    static constexpr FeatherAotBundle WrongAbi{Feather::Aot::Magic, Feather::Aot::FormatVersion,
        Feather::Aot::WindowsX64, 99, sizeof(FeatherRuntimeAbi), 1, &Placeholder};
    return &WrongAbi;
}
