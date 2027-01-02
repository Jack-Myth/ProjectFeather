// feather_codegen 初始化入口：将字节码验证器、AsmJit JIT 引擎与 FFI 回调编译桩注册到 libfeather 的 Hook 表中。
#include "CodegenHooks.h"
#include "../Bytecode/Verifier.h"
#if FEATHER_ENABLE_JIT && !defined(FEATHER_EXTERNAL_JIT)
#include "../Jit/JitEngine.h"
#ifdef FEATHER_ENABLE_FFI
#include "../Jit/Callback.h"
#endif
#endif

#include <mutex>

namespace Feather::Codegen
{
namespace
{
void VerifyModuleImpl(const Module& Program, Module* Snapshot,
                      std::vector<std::shared_ptr<Bytecode::VerifiedFunction>>& Functions)
{
    auto TypesForAnalysis = std::make_shared<const Bytecode::VerificationTypes>(Program);
    for (unsigned Id = 0; Id < Program.Constants.size(); ++Id)
    {
        const auto& Item = Program.Constants[Id];
        if (Item.Type != Constant::Kind::Function)
            continue;
        auto Verified = Bytecode::VerifyFunction(Program, *Item.Function, TypesForAnalysis, Snapshot != nullptr);
        if (Snapshot)
            Functions[Id] = std::make_shared<Bytecode::VerifiedFunction>(std::move(Verified));
    }
    if (Snapshot)
        Bytecode::SummarizeWrites(*Snapshot, Functions);
}

#if FEATHER_ENABLE_JIT && !defined(FEATHER_EXTERNAL_JIT)
void* CreateJitEngineImpl()
{
    return new Jit::Engine();
}

void DestroyJitEngineImpl(void* Engine)
{
    delete static_cast<Jit::Engine*>(Engine);
}

JitMode* JitModePtrImpl(void* Engine)
{
    return &static_cast<Jit::Engine*>(Engine)->Mode;
}

std::size_t JitCompiledCountImpl(const void* Engine)
{
    return static_cast<const Jit::Engine*>(Engine)->Count();
}

const Jit::NativeFunction* JitWarmImpl(void* Engine, const FunctionRuntime& Runtime, const bool* CollectionPending)
{
    return static_cast<Jit::Engine*>(Engine)->Warm(Runtime, CollectionPending);
}
#endif

struct AutoRegistrar
{
    AutoRegistrar() noexcept
    {
        EnsureCodegenRegistered();
    }
} Registrar;
} // namespace

FEATHER_CODEGEN_API void EnsureCodegenRegistered() noexcept
{
    static std::once_flag Flag;
    std::call_once(Flag,
                   []
                   {
                       CodegenHooks Hooks{};
                       Hooks.VerifyModule = &VerifyModuleImpl;
                       Hooks.RegisterAt = &Bytecode::RegisterAt;
#if FEATHER_ENABLE_JIT && !defined(FEATHER_EXTERNAL_JIT)
                       Hooks.CreateJitEngine = &CreateJitEngineImpl;
                       Hooks.DestroyJitEngine = &DestroyJitEngineImpl;
                       Hooks.JitModePtr = &JitModePtrImpl;
                       Hooks.JitCompiledCount = &JitCompiledCountImpl;
                       Hooks.JitWarm = &JitWarmImpl;
#ifdef FEATHER_ENABLE_FFI
                       Hooks.CreateCallbackArena = &Jit::CreateCallbackArena;
#endif
#endif
                       RegisterCodegenHooks(Hooks);
                   });
}
} // namespace Feather::Codegen
