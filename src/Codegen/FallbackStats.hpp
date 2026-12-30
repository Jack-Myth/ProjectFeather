// 阶段 0 回退统计探针：由环境变量 FEATHER_AOT_FALLBACK_STATS 控制（默认关闭，零开销）。
// 设为 1 仅统计已绑定 AOT 入口的函数回退；设为 all 同时统计 JIT 帧回退；进程退出时输出到 stderr。
#pragma once
#include <Feather/Runtime.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string_view>
#include <utility>
#include <vector>

namespace Feather::Codegen
{
class FallbackStats
{
public:
    static constexpr std::size_t OpCount = static_cast<std::size_t>(Op::CallArrayMethod) + 1;

    static constexpr std::array<std::string_view, OpCount> OpNames = {
        "Move",
        "LoadConst",
        "LoadNull",
        "LoadBool",
        "GetGlobal",
        "SetGlobal",
        "Add",
        "Sub",
        "Mul",
        "Div",
        "Equal",
        "NotEqual",
        "Less",
        "AddConst",
        "SubConst",
        "MulConst",
        "Negate",
        "ToByte",
        "Jump",
        "JumpIfFalse",
        "JumpIfTrue",
        "BranchLess",
        "BranchLessConst",
        "BranchEqual",
        "BranchNotEqual",
        "NewObject",
        "NewInstance",
        "GetField",
        "SetField",
        "GetIndex",
        "SetIndex",
        "ResolveMethod",
        "Call",
        "CallMethod",
        "MethodRef",
        "ClassValue",
        "Return",
        "LocalRef",
        "ReadRef",
        "WriteRef",
        "CheckType",
        "MakeCallback",
        "ForeignFunction",
        "CallForeign",
        "Throw",
        "MakeError",
        "IncrementBranchLessConst",
        "GetIndexOffset",
        "MinAssign",
        "ReturnNull",
        "IsType",
        "EnumValue",
        "LessEqual",
        "CallGlobal",
        "Mod",
        "BitAnd",
        "BitOr",
        "BitXor",
        "ShiftLeft",
        "ShiftRight",
        "MakeClosure",
        "PublishDef",
        "NewTypedInstance",
        "BindFactory",
        "NewArray",
        "NumBin",
        "NumCmp",
        "NumNeg",
        "ByteToNum",
        "CheckNonNull",
        "LoadSlot",
        "StoreSlot",
        "CallDirect",
        "CallVirtual",
        "ArrayGet",
        "ArraySet",
        "ArrayLength",
        "ArrayAppend",
        "BindImport",
        "LoadImport",
        "StringLength",
        "ByteBufferLength",
        "CheckStringReceiver",
        "IsBuiltinBuffer",
        "ByteBufferGet",
        "ByteBufferSet",
        "CallStringMethod",
        "CallBufferMethod",
        "StringByteAt",
        "ConcatStrings",
        "Cast",
        "ResolveNative",
        "CallScalar",
        "CallArrayMethod",
    };

    enum class Mode : uint8_t
    {
        Off = 0,
        AotOnly = 1,
        All = 2
    };

    static Mode CurrentMode() noexcept
    {
        static const Mode Cached = []() noexcept
        {
#ifdef _WIN32
            char* Value = nullptr;
            std::size_t Length = 0;
            if (_dupenv_s(&Value, &Length, "FEATHER_AOT_FALLBACK_STATS") != 0 || !Value)
                return Mode::Off;
            Mode Result = Mode::Off;
            if (std::strcmp(Value, "all") == 0 || std::strcmp(Value, "ALL") == 0)
                Result = Mode::All;
            else if (Value[0] != '\0' && std::strcmp(Value, "0") != 0)
                Result = Mode::AotOnly;
            std::free(Value);
            return Result;
#else
            const char* Value = std::getenv("FEATHER_AOT_FALLBACK_STATS");
            if (!Value || Value[0] == '\0' || std::strcmp(Value, "0") == 0)
                return Mode::Off;
            if (std::strcmp(Value, "all") == 0 || std::strcmp(Value, "ALL") == 0)
                return Mode::All;
            return Mode::AotOnly;
#endif
        }();
        return Cached;
    }

    static bool Enabled() noexcept
    {
        return CurrentMode() != Mode::Off;
    }

    static bool Track(bool IsAot) noexcept
    {
        const auto M = CurrentMode();
        return M == Mode::All || (M == Mode::AotOnly && IsAot);
    }

    static FallbackStats& Instance() noexcept
    {
        static FallbackStats Global;
        return Global;
    }

    void RecordNativeEntry(bool IsAot) noexcept
    {
        (IsAot ? AotEntries : JitEntries).fetch_add(1, std::memory_order_relaxed);
    }

    void RecordInterpreted(Op Code) noexcept
    {
        Bump(Interpreted, Code);
    }

    void RecordDeoptExit(Op Code) noexcept
    {
        Bump(DeoptExit, Code);
    }

    void RecordResumeDirect(Op Code) noexcept
    {
        Bump(ResumeDirect, Code);
    }

    void RecordStepState(Op Code, bool PollOnly) noexcept
    {
        if (PollOnly)
            StepStatePoll.fetch_add(1, std::memory_order_relaxed);
        else
            Bump(StepStateOp, Code);
    }

    void RecordUnwindAt(Op Code) noexcept
    {
        Bump(UnwindAt, Code);
    }

    void RecordWorkerOp(Op Code, bool Hit) noexcept
    {
        Bump(Hit ? WorkerOpOk : WorkerOpMiss, Code);
    }

    void RecordTryGrowArrayMiss() noexcept
    {
        TryGrowArrayMiss.fetch_add(1, std::memory_order_relaxed);
    }

    void RecordTryNewInstanceMiss() noexcept
    {
        TryNewInstanceMiss.fetch_add(1, std::memory_order_relaxed);
    }

    void RecordTryNewTypedMiss() noexcept
    {
        TryNewTypedMiss.fetch_add(1, std::memory_order_relaxed);
    }

    void RecordArrayOpMiss() noexcept
    {
        ArrayOpMiss.fetch_add(1, std::memory_order_relaxed);
    }

    void RecordLookupVirtualMiss() noexcept
    {
        LookupVirtualMiss.fetch_add(1, std::memory_order_relaxed);
    }

    void RecordAcceptsParamMiss() noexcept
    {
        AcceptsParamMiss.fetch_add(1, std::memory_order_relaxed);
    }

    void RecordTryNativeMemberMiss() noexcept
    {
        TryNativeMemberMiss.fetch_add(1, std::memory_order_relaxed);
    }

    void RecordTryCallNativeMiss() noexcept
    {
        TryCallNativeMiss.fetch_add(1, std::memory_order_relaxed);
    }

    void RecordTryConcatMiss() noexcept
    {
        TryConcatMiss.fetch_add(1, std::memory_order_relaxed);
    }

private:
    static void Bump(std::array<std::atomic<uint64_t>, OpCount>& Table, Op Code) noexcept
    {
        const auto Index = static_cast<std::size_t>(Code);
        if (Index < OpCount)
            Table[Index].fetch_add(1, std::memory_order_relaxed);
    }

    static uint64_t Sum(const std::array<std::atomic<uint64_t>, OpCount>& Table) noexcept
    {
        uint64_t Total = 0;
        for (const auto& Cell : Table)
            Total += Cell.load(std::memory_order_relaxed);
        return Total;
    }

    static void DumpTable(std::string_view Title, const std::array<std::atomic<uint64_t>, OpCount>& Table)
    {
        std::vector<std::pair<uint64_t, std::size_t>> Entries;
        uint64_t Total = 0;
        for (std::size_t I = 0; I < OpCount; ++I)
        {
            const auto Count = Table[I].load(std::memory_order_relaxed);
            if (Count)
            {
                Entries.emplace_back(Count, I);
                Total += Count;
            }
        }
        if (Entries.empty())
            return;
        std::sort(Entries.begin(), Entries.end(), [](const auto& A, const auto& B) { return A.first > B.first; });
        std::cerr << "  [" << Title << "] total=" << Total << "\n";
        for (const auto& [Count, Index] : Entries)
            std::cerr << "    " << OpNames[Index] << ": " << Count << "\n";
    }

    ~FallbackStats()
    {
        if (!Enabled())
            return;
        const auto EntriesAot = AotEntries.load(std::memory_order_relaxed);
        const auto EntriesJit = JitEntries.load(std::memory_order_relaxed);
        const auto InterpTotal = Sum(Interpreted);
        const auto DeoptTotal = Sum(DeoptExit);
        const auto StepTotal = Sum(StepStateOp);
        const auto PollTotal = StepStatePoll.load(std::memory_order_relaxed);
        const auto UnwindTotal = Sum(UnwindAt);
        const auto DirectTotal = Sum(ResumeDirect);
        const auto WorkerOkTotal = Sum(WorkerOpOk);
        const auto WorkerMissTotal = Sum(WorkerOpMiss);
        if (!EntriesAot && !EntriesJit && !InterpTotal && !DeoptTotal && !StepTotal && !UnwindTotal && !DirectTotal &&
            !WorkerOkTotal && !WorkerMissTotal)
            return;
        std::cerr << "=== Feather Fallback Stats (mode=" << (CurrentMode() == Mode::All ? "all" : "aot") << ") ===\n";
        std::cerr << "  NativeEntries: aot=" << EntriesAot << " jit=" << EntriesJit << "\n";
        std::cerr << "  StepStatePoll: " << PollTotal << "\n";
        std::cerr << "  FastPathMisses: TryGrowArray=" << TryGrowArrayMiss.load(std::memory_order_relaxed)
                  << " TryNewInstance=" << TryNewInstanceMiss.load(std::memory_order_relaxed)
                  << " TryNewTyped=" << TryNewTypedMiss.load(std::memory_order_relaxed)
                  << " ArrayOp=" << ArrayOpMiss.load(std::memory_order_relaxed)
                  << " LookupVirtual=" << LookupVirtualMiss.load(std::memory_order_relaxed)
                  << " AcceptsParam=" << AcceptsParamMiss.load(std::memory_order_relaxed)
                  << " TryNativeMember=" << TryNativeMemberMiss.load(std::memory_order_relaxed)
                  << " TryCallNative=" << TryCallNativeMiss.load(std::memory_order_relaxed)
                  << " TryConcat=" << TryConcatMiss.load(std::memory_order_relaxed) << "\n";
        DumpTable("InterpretedOps", Interpreted);
        DumpTable("DeoptExit", DeoptExit);
        DumpTable("ResumeDirect", ResumeDirect);
        DumpTable("StepStateOp", StepStateOp);
        DumpTable("UnwindAt", UnwindAt);
        DumpTable("WorkerOpMiss", WorkerOpMiss);
        DumpTable("WorkerOpOk", WorkerOpOk);
        std::cerr << "=== End Feather Fallback Stats ===\n";
    }

    std::atomic<uint64_t> AotEntries{0};
    std::atomic<uint64_t> JitEntries{0};
    std::atomic<uint64_t> StepStatePoll{0};
    std::atomic<uint64_t> TryGrowArrayMiss{0};
    std::atomic<uint64_t> TryNewInstanceMiss{0};
    std::atomic<uint64_t> TryNewTypedMiss{0};
    std::atomic<uint64_t> ArrayOpMiss{0};
    std::atomic<uint64_t> LookupVirtualMiss{0};
    std::atomic<uint64_t> AcceptsParamMiss{0};
    std::atomic<uint64_t> TryNativeMemberMiss{0};
    std::atomic<uint64_t> TryCallNativeMiss{0};
    std::atomic<uint64_t> TryConcatMiss{0};
    std::array<std::atomic<uint64_t>, OpCount> Interpreted{};
    std::array<std::atomic<uint64_t>, OpCount> DeoptExit{};
    std::array<std::atomic<uint64_t>, OpCount> ResumeDirect{};
    std::array<std::atomic<uint64_t>, OpCount> StepStateOp{};
    std::array<std::atomic<uint64_t>, OpCount> UnwindAt{};
    std::array<std::atomic<uint64_t>, OpCount> WorkerOpOk{};
    std::array<std::atomic<uint64_t>, OpCount> WorkerOpMiss{};
};
} // namespace Feather::Codegen
