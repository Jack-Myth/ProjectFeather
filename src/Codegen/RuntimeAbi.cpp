// 实现 FeatherGetRuntimeAbi() 单例跳转表以及数组元素校验、数组扩容、帧缓冲区管理等基础桥接函数，
// 连接 JIT / AOT 本地代码与 VM 运行时。
#include "../Vm/NumericBinary.hpp"
#include "RuntimeBridge.h"
#include "../Value/StringMembers.h"
#ifdef FEATHER_ENABLE_FFI
#include "../ForeignRuntime.h"
#endif
#include <Feather/ByteBuffer.h>
#include <cstring>
#include "../Vm/Internal.h"

static_assert(offsetof(FeatherRuntimeAbi, Version) == 0 && offsetof(FeatherRuntimeAbi, StructSize) == 4);
static_assert(sizeof(FeatherStepResult) == 16);

uint32_t Feather::RuntimeBridge::AcceptsArrayElement(ScriptObject* Owner, uint64_t Bits) noexcept
{
    try
    {
        return Owner->AcceptsElement(VmValue{Bits});
    }
    catch (...)
    {
        return false;
    } // 返回失败后回退执行原始 VM 指令以按标准语义报错。
}

extern "C"
{
    // 为大型栈帧发布预留或释放堆上临时缓冲区（Count == 0 时释放）。
    static uint64_t* FeatherStateBuffer(FeatherNativeActivation* A, uint64_t* Buffer, uint32_t Count)
    {
        if (!Count)
        {
            delete[] Buffer;
            return nullptr;
        }
        try
        {
            return new uint64_t[Count];
        }
        catch (...)
        {
            A->Context->Execution.NativeException = std::current_exception();
            return nullptr;
        }
    }

    // 返回进程内全局只读的 FeatherRuntimeAbi 跳转表指针。
    const FeatherRuntimeAbi* FeatherGetRuntimeAbi(void)
    {
        static constexpr FeatherRuntimeAbi Abi{
            FeatherRuntimeAbiVersion,
            sizeof(FeatherRuntimeAbi),
            Feather::StringMembers::QueryBits,
            [](uint64_t Left, uint64_t Right) -> uint32_t
            {
                auto* L = Feather::VmValue{Left}.StringBox();
                auto* R = Feather::VmValue{Right}.StringBox();
                if (L->Hash && R->Hash && L->Hash != R->Hash)
                    return 0;
                return std::memcmp(L->Data, R->Data, L->Length) == 0;
            },
            Feather::RuntimeBridge::TryConcat,
            Feather::RuntimeBridge::LookupStringSlot,
            Feather::RuntimeBridge::ConcatStrings,
            Feather::RuntimeBridge::Substring,
            Feather::RuntimeBridge::AcceptsArrayElement,
            [](uint64_t V) { return Feather::IntegerBits(std::bit_cast<double>(V)); },
            [](uint64_t V) -> uint32_t { return !Feather::VmValue{V}.NativeBox()->Buffer->Owner->PointerFields; },
            [](uint64_t L, uint64_t R)
            { return Feather::IntegerOrModulo(std::bit_cast<double>(L), std::bit_cast<double>(R), Feather::Op::Mod); },
            Feather::RuntimeBridge::RestoreInline,
            Feather::RuntimeBridge::ReleaseInline,
            Feather::RuntimeBridge::ResumeAt,
            Feather::RuntimeBridge::UnwindAt,
            Feather::RuntimeBridge::StepState,
            FeatherStateBuffer,
            Feather::RuntimeBridge::TryNewInstance,
            Feather::RuntimeBridge::TryNewTyped,
            Feather::RuntimeBridge::AcceptsParameter,
            Feather::RuntimeBridge::BeginDirectExit,
#ifdef FEATHER_ENABLE_FFI
            Feather::Foreign::BoxResult,
#else
            nullptr,
#endif
            Feather::RuntimeBridge::ResumeDirect,
            Feather::RuntimeBridge::TryNativeMember,
            Feather::RuntimeBridge::TryCallNative,
            Feather::RuntimeBridge::ArrayOp,
            Feather::RuntimeBridge::TryGrowArray,
            [](void* Site, uint64_t Bits, const void* Hidden, uint64_t Self) -> uint32_t
            {
                auto& G = *static_cast<Feather::Codegen::TypeGuard*>(Site);
                auto* Env = static_cast<const Feather::TypeDescriptor*>(Hidden);
                Feather::VmValue Receiver{Self};
                if (!Env && G.Open && Receiver.IsScriptObject())
                    Env = Receiver.AsScriptObject()->GetTypeDescriptor();
                try
                {
                    return Feather::MatchesGuard(G, Feather::VmValue{Bits}, Env);
                }
                catch (...)
                {
                    return 0;
                }
            },
            [](void* Site, uint64_t Bits, const void* Hidden, uint64_t Self) -> uint32_t
            {
                auto& G = *static_cast<Feather::Codegen::TypeGuard*>(Site);
                auto* Env = static_cast<const Feather::TypeDescriptor*>(Hidden);
                Feather::VmValue Receiver{Self};
                if (!Env && G.Open && Receiver.IsScriptObject())
                    Env = Receiver.AsScriptObject()->GetTypeDescriptor();
                try
                {
                    return Feather::MatchesIsType(G, Feather::VmValue{Bits}, Env);
                }
                catch (...)
                {
                    return UINT32_MAX;
                }
            },
            Feather::RuntimeBridge::WorkerOp,
            Feather::RuntimeBridge::Poll,
            Feather::RuntimeBridge::MaterializeClosure,
            Feather::RuntimeBridge::ClosurePrototype,
            Feather::RuntimeBridge::LookupVirtual,
            Feather::RuntimeBridge::LoadGlobalSlow,
            Feather::RuntimeBridge::ResolveMethodSlow,
            Feather::RuntimeBridge::GetMemberSlow,
            Feather::RuntimeBridge::CallAny,
            Feather::RuntimeBridge::PrepareThrow,
            [](uint64_t Left, uint64_t Right) -> uint32_t
            {
                Feather::VmValue L{Left}, R{Right};
                if (L.IsRaised() || R.IsRaised())
                    return UINT32_MAX;
                return L.Equals(R) ? 1u : 0u;
            },
            Feather::RuntimeBridge::WarmShapeCache,
            Feather::RuntimeBridge::ResolveExportSlow,
            Feather::RuntimeBridge::CastSlow,
            Feather::RuntimeBridge::RaiseRuntimeError,
            Feather::RuntimeBridge::CheckFieldStoreSlow,
            [](uint64_t Receiver, uint64_t Index, uint64_t Byte) -> void
            {
                auto* Owner = Feather::VmValue{Receiver}.NativeBox()->Buffer->Owner;
                Owner->WriteRange(static_cast<size_t>(Index), 1).front() = static_cast<char>(Byte);
            },
            Feather::RuntimeBridge::CallVirtualSlow,
            Feather::RuntimeBridge::CallForeignSlow,
            Feather::RuntimeBridge::RaiseParamError,
            Feather::RuntimeBridge::PrepareTailCall};
        return &Abi;
    }
}
