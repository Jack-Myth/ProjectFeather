#pragma once
// 定义 libfeather 与 feather_codegen 之间的运行时 Hook 桥接表，
// 用于解耦字节码验证器、SSA IR 与 AsmJit JIT 引擎。
#include <Feather/Export.h>

#include <cstddef>
#include <memory>
#include <vector>

namespace Feather
{
class Module;
struct FunctionPrototype;
struct FunctionRuntime;
enum class JitMode;

namespace Bytecode
{
struct Fact;
struct VerifiedFunction;
}

namespace Jit
{
struct NativeFunction;
class CallbackArena;
} // namespace Jit

namespace Codegen
{
struct CodegenHooks
{
    void (*VerifyModule)(const Module& Program, Module* Snapshot,
                         std::vector<std::shared_ptr<Bytecode::VerifiedFunction>>& Functions) = nullptr;
    Bytecode::Fact (*RegisterAt)(const Module& Owner, const FunctionPrototype& Body, unsigned Pc,
                                 unsigned Reg) = nullptr;
    void* (*CreateJitEngine)() = nullptr;
    void (*DestroyJitEngine)(void* Engine) = nullptr;
    JitMode* (*JitModePtr)(void* Engine) = nullptr;
    std::size_t (*JitCompiledCount)(const void* Engine) = nullptr;
    const Jit::NativeFunction* (*JitWarm)(void* Engine, const FunctionRuntime& Runtime,
                                          const bool* CollectionPending) = nullptr;
    std::shared_ptr<Jit::CallbackArena> (*CreateCallbackArena)() = nullptr;
};

FEATHER_API void RegisterCodegenHooks(const CodegenHooks& Hooks) noexcept;
FEATHER_API const CodegenHooks& GetCodegenHooks() noexcept;
FEATHER_CODEGEN_API void EnsureCodegenRegistered() noexcept;
} // namespace Codegen
} // namespace Feather
