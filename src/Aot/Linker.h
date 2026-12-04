#pragma once
#include <filesystem>
#include <memory>
#include <cstdint>
namespace llvm { class Module; class TargetMachine; }
namespace Feather::Aot {
struct ObjectTarget {
    std::unique_ptr<llvm::TargetMachine> Machine;
    uint32_t Id;
};
ObjectTarget ConfigureTarget(llvm::Module&);
void WriteObject(llvm::Module&, llvm::TargetMachine&, const std::filesystem::path&);
void Link(const std::filesystem::path& Object, const std::filesystem::path& Output);
}
