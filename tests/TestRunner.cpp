#include <Feather/Config.h>
#if FEATHER_ENABLE_INTERPRETER
#include "../src/Codegen/CodegenHooks.h"
#endif
#include <iostream>
#include <string_view>

#define FEATHER_TEST(Name) int Run##Name##Tests(int, char**);
#include "TestCases.inc"
#undef FEATHER_TEST

namespace
{
struct TestCase
{
    std::string_view Name;
    int (*Run)(int, char**);
};

constexpr TestCase Cases[] = {
#define FEATHER_TEST(Name) {#Name, Run##Name##Tests},
#include "TestCases.inc"
#undef FEATHER_TEST
};
} // namespace

int main(int argc, char** argv)
{
#if FEATHER_ENABLE_INTERPRETER
    Feather::Codegen::EnsureCodegenRegistered();
#endif
    if (argc < 2)
    {
        std::cerr << "Usage: feather-tests <case> [args...]\n";
        return 2;
    }
    for (const auto& Test : Cases)
    {
        if (Test.Name == argv[1])
            return Test.Run(argc - 1, argv + 1);
    }
    std::cerr << "Unknown test case: " << argv[1] << '\n';
    return 2;
}
