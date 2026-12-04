#pragma once

#include <Feather/Program.h>
#include <filesystem>

struct FeatherAotModule;
namespace Feather::Aot {
struct ImageLoader;

// The VM retains the native library for the lifetime of its bound functions.
struct NativeImage final {
    CompiledProgram Program;
    FEATHER_API static std::shared_ptr<const NativeImage> Load(const std::filesystem::path& Path);
    // Bind after constructing the root VM or calling Program.LoadInto(vm, id).
    FEATHER_API void Bind(Vm& Machine, const std::string& Id = {}) const;
private:
    friend struct ImageLoader;
    NativeImage(CompiledProgram Program, std::shared_ptr<const FeatherAotModule> Descriptor)
        : Program(std::move(Program)), Descriptor(std::move(Descriptor)) {}
    std::shared_ptr<const FeatherAotModule> Descriptor;
};
}
