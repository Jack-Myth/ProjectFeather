#pragma once
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <cstdint>
namespace llvm { class Module; class TargetMachine; }
namespace Feather::Aot {
struct ObjectTarget {
    std::unique_ptr<llvm::TargetMachine> Machine;
    uint32_t Id, IsaLevel;
    std::string TuneCpu;
};
ObjectTarget ConfigureTarget(llvm::Module&, std::string_view Cpu);
bool MatchesDump(std::string_view Symbol, std::string_view Function);
void DumpAssembly(llvm::Module&, llvm::TargetMachine&, std::string_view Function);
void WriteObject(llvm::Module&, llvm::TargetMachine&, const std::filesystem::path&);
void Link(const std::filesystem::path& Object, const std::filesystem::path& Output);
}
