#pragma once
#include "Format.hpp"
#include <Feather/Compiler.hpp>
#include <filesystem>

namespace Feather::Aot {
struct NativeImage {
    CompiledProgram Program;
    const FeatherAotModule* Descriptor;
    std::shared_ptr<void> Library;
    void Bind(Vm& Machine, const std::string& Id = {}) const;
};
class Bundle {
public:
    static std::shared_ptr<Bundle> Load(const std::filesystem::path&);
    static std::shared_ptr<Bundle> Open(const FeatherAotBundle*, std::shared_ptr<void> Library = {});
    const NativeImage& Entry() const { return Images.at(EntryPath); }
    std::string EntryPath;
    std::unordered_map<std::string, std::string> NamedModules;
    std::unordered_map<std::string, NativeImage> Images;
};
}
