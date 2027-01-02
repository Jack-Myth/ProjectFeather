// 实现 ProjectFeather 的分代标记-清扫垃圾回收器（Minor/Major GC）：
// 包含新生代/幸存代/老年代晋升策略、跨代记忆集（Remembered list）、精确栈帧活性扫描与堆统计。
#include "Internal.h"
#include "../Object/MemberTable.hpp"
#include <Feather/ByteBuffer.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <memory_resource>
#include <unordered_map>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2
#endif
#include <windows.h>
#include <psapi.h>
#endif

namespace Feather
{
namespace
{
constexpr std::size_t MinimumCollectionGrowth = 1024;
constexpr std::size_t MaximumNurseryAllowance = 64 * 1024;
constexpr std::size_t MinimumExternalSweepBytes = 16 * 1024 * 1024;
constexpr std::int64_t PeriodicMajorIntervalNs = 5'000'000'000LL;
constexpr std::int64_t IdleMajorIntervalNs = 2'000'000'000LL;

std::int64_t SteadyNowNs() noexcept
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::size_t NextSweepSize(std::size_t Live, std::size_t MinimumGrowth = MinimumCollectionGrowth)
{
    auto Growth = std::max(MinimumGrowth, Live);
    auto Maximum = std::numeric_limits<std::size_t>::max();
    return Live > Maximum - Growth ? Maximum : Live + Growth;
}
} // namespace

// 根据回收类型动态更新下次 Minor/Major GC 与包装器（字符串/宿主盒子）清理阈值。
void Vm::UpdateCollectionThresholds(Collection Kind)
{
    // 新生代分配上限同时受全局 ScriptObjectLimit 约束，触顶时会调度一次全堆回收。
    NextMinorCollectionCount =
        GetYoungObjectCount() + std::min(NurseryAllowance, ScriptObjectLimit - GetScriptObjectCount());
    if (Kind == Collection::Major)
    {
        NextMajorCollectionCount = NextSweepSize(GetOldObjectCount(), 2048);
        // 由包装器触发的回收也会扫描脚本堆；按存活脚本数给出一倍预算（封顶至新生代上限）。
        auto Growth = std::clamp(GetOldObjectCount(), MinimumCollectionGrowth, MaximumNurseryAllowance);
        NextWrapperSweep = NextSweepSize(OldStringHeap.size() + NativeHeap.size(), Growth);
        NextNativeRegistrySweep = NextSweepSize(NativeRegistry.size());
        NextExternalMemorySweep =
            ExternalMemoryBytes > std::numeric_limits<std::size_t>::max() / 2
                ? std::numeric_limits<std::size_t>::max()
                : std::max(MinimumExternalSweepBytes, ExternalMemoryBytes * 2);
        IdleMajorCollectionDue = false;
        LastMajorOldCount = GetOldObjectCount();
        LastMajorNativeCount = NativeHeap.size();
        LastMajorCollectionNs = SteadyNowNs();
        if (MajorCollectionCount == 0 && MinorCollectionCount == 0)
            NextYoungStringSweep = MinimumCollectionGrowth;
        else
            NextYoungStringSweep = std::max(NextYoungStringSweep, NurseryAllowance);
    }
    else
    {
        NextYoungStringSweep = std::max(NextYoungStringSweep, YoungStringHeap.size() + NurseryAllowance);
        const auto NowNs = SteadyNowNs();
        if (LastMajorCollectionNs == 0)
            LastMajorCollectionNs = NowNs;
        else if (NowNs - LastMajorCollectionNs >= PeriodicMajorIntervalNs &&
                 (GetOldObjectCount() != LastMajorOldCount || NativeHeap.size() != LastMajorNativeCount ||
                  ExternalMemoryBytes >= MinimumExternalSweepBytes / 4))
            IdleMajorCollectionDue = true;
    }
    // 只有当前幸存对象会在下次 Minor 中晋升；若其足以填满老年代预算，则在下次满槽时直接升级为 Major。
    MajorOnNurseryFull = GetScriptObjectCount() >= NextMajorCollectionCount;
    RefreshCollectionPending();
}

void Vm::AdjustExternalMemory(std::int64_t Delta) noexcept
{
    if (Delta > 0)
    {
        const auto Add = static_cast<std::size_t>(Delta);
        const auto Max = std::numeric_limits<std::size_t>::max();
        ExternalMemoryBytes = ExternalMemoryBytes > Max - Add ? Max : ExternalMemoryBytes + Add;
        if (!GcSuppressionDepth && ExternalMemoryBytes >= NextExternalMemorySweep)
            RefreshCollectionPending();
    }
    else if (Delta < 0)
    {
        const auto Sub = static_cast<std::size_t>(-(Delta + 1)) + 1;
        ExternalMemoryBytes = Sub >= ExternalMemoryBytes ? 0 : ExternalMemoryBytes - Sub;
    }
}

void Vm::MaybeIdleCollect(double RemainingSeconds)
{
    if (RemainingSeconds < 0.002 || GcSuppressionDepth)
        return;
    const auto NowNs = SteadyNowNs();
    if (LastMajorCollectionNs == 0)
    {
        LastMajorCollectionNs = NowNs;
        return;
    }
    const bool HasWork = GetOldObjectCount() != LastMajorOldCount || NativeHeap.size() != LastMajorNativeCount ||
                         ExternalMemoryBytes > 0 || GetYoungObjectCount() > 0;
    if (!HasWork || NowNs - LastMajorCollectionNs < IdleMajorIntervalNs)
        return;
    if (ActiveNativeCalls == 0 && (!ActiveRuns || CanCollectDuringRun()))
    {
        CollectGarbageImpl(Collection::Major);
    }
    else
    {
        IdleMajorCollectionDue = true;
        RefreshCollectionPending();
    }
}

bool Vm::MajorCollectionDue() const
{
    return GetScriptObjectCount() >= ScriptObjectLimit ||
           (!GcSuppressionDepth &&
            (IdleMajorCollectionDue || ExternalMemoryBytes >= NextExternalMemorySweep ||
             OldStringHeap.size() + NativeHeap.size() >= NextWrapperSweep ||
             (MajorOnNurseryFull && GetYoungObjectCount() >= NextMinorCollectionCount)));
}

void Vm::RefreshCollectionPending()
{
    CollectionPending =
        MajorCollectionDue() ||
        (!GcSuppressionDepth &&
         (GetYoungObjectCount() >= NextMinorCollectionCount || YoungStringHeap.size() >= NextYoungStringSweep));
    SyncYoungFastLimit();
}

// 写屏障慢路径：将写入了新生代引用的老年代对象头插至单向记忆集链表。
void Vm::Remember(ScriptObject* Object) noexcept
{
    Object->Age = ScriptAge::Remembered;
    Object->RememberedNext = RememberedHead;
    RememberedHead = Object;
}

void Vm::RegisterNativeObject(const std::shared_ptr<NativeObject>& Input)
{
    if (!Input)
        throw std::invalid_argument("null NativeObject");
    if (Input->Type && &Input->Type->GetVm() != this)
        throw std::invalid_argument("NativeObject type belongs to another VM");
    if (NativeRegistry.size() >= NextNativeRegistrySweep)
    {
        std::erase_if(NativeInstanceTypes, [](const auto& E) { return E.second.first.expired(); });
        std::erase_if(NativeRegistry, [](const auto& Entry) { return Entry.expired(); });
        std::erase_if(GeneralNativeObjects, [](const auto& Entry) { return Entry.expired(); });
        NextNativeRegistrySweep = NextSweepSize(NativeRegistry.size());
    }
    if (!FunctionObject::FromObject(Input.get()) && !ClosureObject::FromObject(Input.get()) &&
        !NativeHeap.contains(Input.get()))
        GeneralNativeObjects.push_back(Input);
    NativeRegistry.push_back(Input);
}

// 判断运行中安全点是否允许触发 GC（要求单层运行、无活跃原生调用且未处于调试回调抑制中）。
bool Vm::CanCollectDuringRun() const
{
    if (ActiveRuns != 1 || ActiveNativeCalls != 0 || !ActiveExecution)
        return false;
#if FEATHER_ENABLE_DEBUGGER
    if (DebugCallbackSuppression != 0)
        return false;
#endif
    return true;
}

void Vm::CollectGarbageIfSafe()
{
    if (!CanCollectDuringRun())
        return;
    (void)CollectGarbageImpl(MajorCollectionDue() ? Collection::Major : Collection::Minor);
}

std::size_t Vm::CollectGarbage()
{
    if (ActiveRuns != 0 || ActiveNativeCalls != 0)
        throw std::logic_error("GC requires an idle VM");
    return CollectGarbageImpl(Collection::Major);
}

std::size_t Vm::CollectGarbageAtHostSafepoint()
{
    if (!CollectionPending || GcSuppressionDepth != 0)
        return 0;
    if (ActiveRuns != 1 || ActiveNativeCalls != 1 || !ActiveExecution)
        return 0;
#if FEATHER_ENABLE_DEBUGGER
    if (DebugCallbackSuppression != 0)
        return 0;
#endif
    return CollectGarbageImpl(MajorCollectionDue() ? Collection::Major : Collection::Minor);
}

// GC 主入口：收集根集（内置对象、模块全局/常量、宿主根、活跃执行栈与 JIT 根）、执行工作表标记，最后进入 Sweep。
std::size_t Vm::CollectGarbageImpl(Collection Kind)
{
    const bool Major = Kind == Collection::Major;
    if (Nursery.Current)
    {
        if (Nursery.Current->Generation == 2)
            Nursery.Current->CommitActiveHole(Nursery.Cursor);
        else
            Nursery.Current->Cursor = Nursery.Cursor;
    }
    Nursery.FastLimit = nullptr;

    struct MarkReset
    {
        Vm& Machine;
        bool Major;
        int Exceptions = std::uncaught_exceptions();

        ~MarkReset()
        {
            if (Exceptions == std::uncaught_exceptions())
                return;
            auto ClearBlocks = [](std::vector<NurseryBlock*>& List)
            {
                for (auto* Block : List)
                {
                    Block->LiveCount = 0;
                    Block->ForEachObject(nullptr,
                                         [](ScriptObject* Obj)
                                         {
                                             if (!(Obj->State & ScriptDead))
                                                 Obj->ClearMark();
                                         });
                }
            };
            ClearBlocks(Machine.YoungBlocks);
            ClearBlocks(Machine.SurvivalBlocks);
            for (auto& Entry : Machine.YoungScriptHeap)
                Entry->ClearMark();
            for (auto* Entry : Machine.YoungStringHeap)
                Entry->Marked = false;
            if (!Major)
                ClearBlocks(Machine.ActiveRecycledBlocks);
            else
            {
                ClearBlocks(Machine.OldBlocks);
                for (auto& Entry : Machine.OldScriptHeap)
                    Entry->ClearMark();
                for (auto* Entry : Machine.OldStringHeap)
                    Entry->Marked = false;
                for (auto& [_, Entry] : Machine.NativeHeap)
                    Entry.Marked = false;
            }
            Machine.Nursery.Current = nullptr;
            Machine.Nursery.Cursor = nullptr;
            Machine.Nursery.ActiveEnd = nullptr;
            Machine.Nursery.FastLimit = nullptr;
        }
    } Reset{*this, Major};

    // 工作队列与已访问集合共享栈上 monotonic_buffer_resource，小规模回收无需频繁堆分配节点。
    std::byte Buffer[4096];
    std::pmr::monotonic_buffer_resource Scratch(Buffer, sizeof Buffer);
    std::pmr::vector<ScriptObject*> ScriptWork(&Scratch);
    std::pmr::vector<std::shared_ptr<NativeObject>> NativeWork(&Scratch);
    std::pmr::unordered_set<NativeObject*> SeenNative(&Scratch);
    SeenNative.reserve(std::min<std::size_t>(64, ConstantValues.size() + Globals.size()));
    std::size_t Promotions = 0;
    auto MarkScript = [&](ScriptObject* Input)
    {
        if (Input->Owner != this)
            throw std::invalid_argument("foreign ScriptObject in GC graph");
        if ((Input->State & ScriptMarked) || (!Major && Input->Age >= ScriptAge::Old))
            return;
        Input->State |= ScriptMarked;
        if (Input->State & ScriptInBlock)
            ++NurseryBlock::FromObject(Input)->LiveCount;
        Promotions += Major ? Input->Age < ScriptAge::Old : Input->Age == ScriptAge::Survival;
        ScriptWork.push_back(Input);
    };
    auto MarkPublic = [&](const Value& Input)
    {
        if (Input.GetType() != ValueType::Object)
            return;
        if (Input.IsScriptObject())
        {
            auto* Script = Input.AsScriptObject();
            if (!OwnsScript(Input))
                throw std::invalid_argument("foreign or stale ScriptObject in GC graph");
            MarkScript(Script);
        }
        else
        {
            const auto& Native = Input.AsNativeObject();
            if (SeenNative.insert(Native.get()).second)
                NativeWork.push_back(Native);
        }
    };
    auto MarkValue = [&](VmValue Input)
    {
        if (Input.IsScriptObject())
            MarkScript(Input.AsScriptObject());
        else if (Input.IsString())
        {
            auto* Box = Input.StringBox();
            if (Major || Box->Age < 2)
                Box->Marked = true;
        }
        else if (!Major)
            return; // Minor GC 期间所有原生盒子均视为存活，并在下文统一作为跨代根扫描。
        else if (Input.IsNativeObject())
        {
            auto* Box = Input.NativeBox();
            if (Box->Marked)
                return;
            Box->Marked = true;
            if (SeenNative.insert(Box->Object.get()).second)
                NativeWork.push_back(Box->Object);
        }
    };
    if (Major)
    {
        for (auto Builtin : {BuiltinImport, BuiltinTypeModule, BuiltinArray, BuiltinByteBuffer, BuiltinVmModule})
            MarkValue(Builtin);
        for (const auto& Entry : ConstantValues)
            MarkValue(Entry);
        for (auto Entry : Program->FunctionImports)
            MarkValue(Entry);
        for (const auto& [_, Layout] : ClassLayouts)
        {
            if (!Layout.Shape)
                continue;
            for (auto Offset : Layout.Shape->Layout->TracedOffsets)
                MarkValue(Layout.Defaults[Offset / sizeof(VmValue)]);
        }
        for (const auto& [_, Entry] : Globals)
            MarkValue(Entry);
        for (const auto& [_, Instance] : LoadedModules)
        {
            for (const auto& Entry : Instance->ConstantValues)
                MarkValue(Entry);
            for (auto Entry : Instance->Program->FunctionImports)
                MarkValue(Entry);
            for (const auto& [__, Entry] : Instance->Globals)
                MarkValue(Entry);
            MarkValue(Instance->InitializationError);
            MarkValue(Instance->Namespace);
        }
    }
    else
    {
        auto KeepStr = YoungConstantStrings.begin();
        for (auto* S : YoungConstantStrings)
        {
            if (S->Age < 2)
            {
                S->Marked = true;
                if (S->Age == 0)
                    *KeepStr++ = S;
            }
        }
        YoungConstantStrings.erase(KeepStr, YoungConstantStrings.end());
        for (const auto& [_, Entry] : Globals)
            MarkValue(Entry);
        for (const auto& [_, Instance] : LoadedModules)
        {
            for (const auto& [__, Entry] : Instance->Globals)
                MarkValue(Entry);
            MarkValue(Instance->InitializationError);
            MarkValue(Instance->Namespace);
        }
    }
    for (const auto& [_, Entry] : HostRoots)
        MarkPublic(Entry);
    for (auto* State = ActiveExecution; State; State = State->GcParent)
    {
#if FEATHER_ENABLE_CODEGEN
        for (auto R = State->NativeRoots; R; R = R->Parent)
            for (auto Bits : std::span(R->Values, R->Count))
                MarkValue(VmValue{Bits});
#endif
        const auto& Frames = State->Frames;
        for (const auto& Entry : State->CallArguments)
            MarkValue(Entry);
        // 调用会消费调用方尾部的临时参数区；仅调用窗口之前的前缀在返回前保持存活（含嵌套 GC）。
        for (std::size_t I = 0; I < Frames.size(); ++I)
        {
            auto& Current = State->Frames[I];
            const auto End = I + 1 < Frames.size() ? Frames[I + 1].ReturnBase() : Current.Extent();
            const auto& Verified = Current.Runtime->Verified;
            const auto Pc = Current.SitePc();
            const auto DebugLocals = HasDebugger() ? Current.Runtime->Body->LocalCount : 0;
            for (auto Slot = Current.LocalsBase; Slot < End; ++Slot)
            {
                auto& Value = State->Values[Slot];
                auto R = static_cast<unsigned>(Slot - Current.LocalsBase);
                if (R < DebugLocals || Verified.Live(Pc, R))
                    MarkValue(Value);
                else
                    Value = VmValue::Null();
            }
            if (I + 1 < Frames.size())
            {
                FrameStack::Clear(State->Values, End, Frames[I + 1].LocalsBase);
            }
            if (Current.Flags & Frame::HasLifetime)
                for (auto& Borrow : Current.Cold->Borrows)
                    MarkValue(Borrow.Reference);
            if (Current.Flags & Frame::HasSetterInput)
            {
                MarkValue(Current.Cold->SetterInput);
            }
            if (Major && !Current.Runtime->Rooted)
            {
                if (!(Current.Flags & Frame::HasOwnedFunction))
                {
                    Current.EnsureExtras().OwnedFunction = NativeHeap.at(Current.Runtime->Function).Object;
                    Current.Flags |= Frame::HasOwnedFunction;
                }
                MarkPublic(Value::FromObject(Current.Cold->OwnedFunction));
            }
            if (Current.Flags & Frame::HasArguments)
            {
                for (const auto& Entry : Current.Cold->Arguments)
                {
                    MarkValue(Entry);
                }
            }
        }
        // Values 保持高水位容量；清零死尾部以便后续栈帧安全复用。
        FrameStack::Clear(State->Values, Frames.empty() ? 0 : Frames.back().Extent(), State->Values.size());
    }
    if (Major)
    {
        for (const auto& Entry : NativeRegistry)
        {
            auto Native = Entry.lock();
            if (!Native)
                continue;
            // 扣除 NativeHeap 盒子自身持有的强引用后，若引用计数仍大于阈值，说明宿主外部仍持有该原生对象根。
            if (Native.use_count() > (NativeHeap.contains(Native.get()) ? 2 : 1) && SeenNative.insert(Native.get()).second)
                NativeWork.push_back(std::move(Native));
        }
    }
    std::pmr::vector<ScriptObject*> NextRemembered(&Scratch);
    auto TraceChildren = [&](ScriptObject* Object)
    {
        if (Major || Object->Age == ScriptAge::New)
        {
            Object->VisitReferences(MarkValue);
            return;
        }
        // 本轮 Minor 后，仅本次处于 New
        // 年龄的子对象仍留在新生代；若存在此类边，则保留其老年代/晋升中父对象到下轮记忆集。
        bool HasNew = false;
        Object->VisitReferences(
            [&](VmValue V)
            {
                MarkValue(V);
                if ((V.IsScriptObject() && V.AsScriptObject()->Age == ScriptAge::New) ||
                    (V.IsString() && V.StringBox()->Age == 0))
                    HasNew = true;
            });
        if (HasNew)
            NextRemembered.push_back(Object);
    };
    if (!Major)
    {
        auto KeepClosure = YoungClosures.begin();
        for (auto* Closure : YoungClosures)
        {
            bool HasNew = false;
            for (auto Capture : Closure->Captures())
            {
                MarkValue(Capture);
                if ((Capture.IsScriptObject() && Capture.AsScriptObject()->Age == ScriptAge::New) ||
                    (Capture.IsString() && Capture.StringBox()->Age == 0))
                    HasNew = true;
            }
            if (HasNew)
                *KeepClosure++ = Closure;
        }
        YoungClosures.erase(KeepClosure, YoungClosures.end());
        for (const auto& Entry : GeneralNativeObjects)
        {
            auto Native = Entry.lock();
            if (Native && Native->GcVisibleMembers && SeenNative.insert(Native.get()).second)
                NativeWork.push_back(std::move(Native));
        }
        for (auto* Object = RememberedHead; Object; Object = Object->RememberedNext)
            TraceChildren(Object);
    }
    while (!ScriptWork.empty() || !NativeWork.empty())
    {
        while (!ScriptWork.empty())
        {
            auto Script = ScriptWork.back();
            ScriptWork.pop_back();
            TraceChildren(Script);
        }
        while (!NativeWork.empty())
        {
            auto Native = std::move(NativeWork.back());
            NativeWork.pop_back();
            if (auto* F = FunctionObject::FromObject(Native.get()))
            {
                if (F->GetOwner() != Program && !ModuleByProgram.contains(F->GetOwner().get()))
                    throw std::invalid_argument("foreign function in GC graph");
                for (auto D : F->Runtime.StringDefaults)
                    MarkValue(D);
                for (auto& Entry : F->Runtime.ClosurePrototypes)
                    MarkValue(Entry.second);
                for (const auto& Site : F->Runtime.ExportSites)
                {
                    MarkValue(Site.Namespace);
                    MarkValue(Site.Callable);
                }
                for (const auto& Site : F->Runtime.MethodCache)
                    for (const auto& Entry : Site.Entries)
                        if (Entry.Receiver)
                            MarkValue(Entry.Target);
            }
            if (auto* Closure = ClosureObject::FromObject(Native.get()))
                for (auto Capture : Closure->Captures())
                    MarkValue(Capture);
            if (Native->GcVisibleMembers)
                for (const auto& [_, Entry] : *Native->GcVisibleMembers)
                    MarkPublic(Entry);
        }
    }
    return Sweep(Kind, Promotions, NextRemembered);
}

// 清扫阶段：回收未标记对象、清理 Major 模式下的字符串/原生盒子缓存、执行新生代压缩与晋升，并自适应调整
// NurseryAllowance。
std::size_t Vm::Sweep(Collection Kind, std::size_t Promotions, std::span<ScriptObject* const> NextRemembered)
{
    const bool Major = Kind == Collection::Major;
    const bool WrapperPressure = OldStringHeap.size() + NativeHeap.size() >= NextWrapperSweep;
    // 清扫前预先为老年代晋升扩容，确保内存不足抛出异常时堆与记忆集仍保持一致状态。
    const auto Required = OldScriptHeap.size() + Promotions;
    if (Required > OldScriptHeap.capacity())
    {
        const auto Capacity = std::max(Required, NextSweepSize(OldScriptHeap.size()));
        OldScriptHeap.reserve(Capacity);
    }
    const auto Before = GetScriptObjectCount();
    const auto YoungBefore = GetYoungObjectCount();
    auto DeadString = [&](const VmString* S) noexcept { return S && (Major || S->Age < 2) && !S->Marked; };
    if (Major)
    {
        std::erase_if(OldScriptHeap,
                      [](auto& Object)
                      {
                          if (!Object->ClearMark())
                              return true;
                          Object->Age = ScriptAge::Old;
                          return false;
                      });
        ShortConcats.fill({});
        std::erase_if(OldStringHeap,
                      [&](VmString* Entry)
                      {
                          if (std::exchange(Entry->Marked, false))
                              return false;
                          if (Entry->Interned)
                              ShortStrings.Erase(Entry);
                          Pool.Release(Entry, Entry->AllocationBytes());
                          return true;
                      });
        std::erase_if(NativeHeap, [](auto& Entry) { return !std::exchange(Entry.second.Marked, false); });
        std::erase_if(NativeRegistry, [](const auto& Entry) { return Entry.expired(); });
        std::erase_if(GeneralNativeObjects, [](const auto& Entry) { return Entry.expired(); });
        YoungClosures.clear();
        YoungConstantStrings.clear();
    }
    else
    {
        for (auto& Entry : ShortConcats)
            if (DeadString(Entry.Left) || DeadString(Entry.Right) || DeadString(Entry.Result))
                Entry = {};
        for (auto* Object = RememberedHead; Object; Object = Object->RememberedNext)
            Object->Age = ScriptAge::Old;
    }
    for (auto& Box : ByteStrings)
        if (DeadString(Box))
            Box = nullptr;
    const auto YoungStringsBefore = YoungStringHeap.size();
    std::size_t SurvivingStrings = 0;
    if (!YoungStringHeap.empty())
    {
        std::size_t PromotedStrings = 0;
        for (auto* Entry : YoungStringHeap)
        {
            if (Entry->Marked)
            {
                ++SurvivingStrings;
                if (Major || Entry->Age == 1)
                    ++PromotedStrings;
            }
        }
        if (OldStringHeap.size() + PromotedStrings > OldStringHeap.capacity())
            OldStringHeap.reserve(
                std::max(OldStringHeap.size() + PromotedStrings, NextSweepSize(OldStringHeap.size())));
        auto KeepString = YoungStringHeap.begin();
        for (auto* Entry : YoungStringHeap)
        {
            if (!std::exchange(Entry->Marked, false))
            {
                if (Entry->Interned)
                    ShortStrings.Erase(Entry);
                Pool.Release(Entry, Entry->AllocationBytes());
                continue;
            }
            if (Major || Entry->Age == 1)
            {
                Entry->Age = 2;
                OldStringHeap.push_back(Entry);
            }
            else
            {
                Entry->Age = 1;
                *KeepString++ = Entry;
            }
        }
        YoungStringHeap.erase(KeepString, YoungStringHeap.end());
    }
    RememberedHead = nullptr;
    auto SweepBlockCoalescing = [&](NurseryBlock* Block, bool MinorRecycled, std::size_t& RemainingYoung)
    {
        std::vector<NurseryBlock::Hole> NewHoles;
        std::uint32_t NewFreeBytes = 0;
        std::byte* NewCursor = Block->Cursor;
        std::byte* DeadStart = nullptr;
        std::byte* DeadEnd = nullptr;
        bool DeadContainsHole = false;
        auto FlushDeadRun = [&](bool AtEnd)
        {
            if (!DeadStart)
                return;
            const std::size_t RunBytes = static_cast<std::size_t>(DeadEnd - DeadStart);
            if (AtEnd && DeadEnd == Block->Cursor)
            {
                const std::size_t TailBytes = static_cast<std::size_t>(Block->End - DeadStart);
                if (TailBytes >= NurseryBlock::MinHoleBytes)
                {
                    NewHoles.push_back({DeadStart, Block->End});
                    NewFreeBytes += static_cast<std::uint32_t>(TailBytes);
                    NewCursor = Block->End;
                }
                else
                {
                    NewCursor = DeadStart;
                }
            }
            else if (DeadContainsHole || RunBytes >= NurseryBlock::MinHoleBytes)
            {
                NewHoles.push_back({DeadStart, DeadEnd});
                if (RunBytes >= NurseryBlock::MinHoleBytes)
                    NewFreeBytes += static_cast<std::uint32_t>(RunBytes);
            }
            DeadStart = nullptr;
            DeadEnd = nullptr;
            DeadContainsHole = false;
        };
        std::size_t HoleIdx = 0;
        const std::size_t HoleCount = Block->Holes.size();
        for (std::byte* P = Block->Start(); P < Block->Cursor;)
        {
            if (HoleIdx < HoleCount && P >= Block->Holes[HoleIdx].Start)
            {
                const auto& H = Block->Holes[HoleIdx++];
                if (H.End > H.Start)
                {
                    if (!DeadStart)
                        DeadStart = H.Start;
                    DeadEnd = H.End;
                    DeadContainsHole = true;
                }
                P = H.End;
                continue;
            }
            auto* Obj = reinterpret_cast<ScriptObject*>(P);
            const auto Step = (Obj->AllocationSize() + 7u) & ~std::size_t(7);
            bool Alive = false;
            if (!(Obj->State & ScriptDead))
            {
                if (MinorRecycled && Obj->Age >= ScriptAge::Old)
                {
                    Alive = true;
                }
                else if (Obj->ClearMark())
                {
                    Alive = true;
                    if (MinorRecycled)
                    {
                        if (Obj->Age == ScriptAge::Survival)
                        {
                            Obj->Age = ScriptAge::Old;
                            ++OldBlockObjectCount;
                        }
                        else
                        {
                            Obj->Age = ScriptAge::Survival;
                            ++SurvivalBlockObjectCount;
                            ++RemainingYoung;
                        }
                    }
                    else
                    {
                        Obj->Age = ScriptAge::Old;
                        ++OldBlockObjectCount;
                    }
                }
                else if (Obj->State & ScriptHasExternal)
                {
                    ReleaseBlockObjectExternal(Obj);
                }
                else
                {
                    Obj->State = ScriptInBlock | ScriptDead | (Obj->State & ScriptIndexed);
                }
            }
            if (Alive)
            {
                FlushDeadRun(false);
            }
            else
            {
                if (!DeadStart)
                    DeadStart = P;
                DeadEnd = P + Step;
            }
            P += Step;
        }
        FlushDeadRun(true);
        if (Block->End - NewCursor >= static_cast<std::ptrdiff_t>(NurseryBlock::MinHoleBytes))
        {
            const std::size_t TailBytes = static_cast<std::size_t>(Block->End - NewCursor);
            NewHoles.push_back({NewCursor, Block->End});
            NewFreeBytes += static_cast<std::uint32_t>(TailBytes);
            NewCursor = Block->End;
        }
        if (!Block->Externals.empty())
            std::erase_if(Block->Externals, [](ScriptObject* E) { return (E->State & ScriptDead) != 0; });
        Block->Cursor = NewCursor;
        Block->Holes = std::move(NewHoles);
        Block->FreeBytes = NewFreeBytes;
        Block->ActiveHoleIndex = Block->Holes.size();
        Block->LiveCount = 0;
        Block->Generation = 2;
        if (!Block->InRecyclableList && Block->FreeBytes >= NurseryBlock::MinRecyclableBytes)
        {
            Block->InRecyclableList = true;
            RecyclableBlocks.push_back(Block);
        }
    };
    auto SweepBlocks = [&](std::vector<NurseryBlock*>& List, std::vector<NurseryBlock*>& Dest, ScriptAge TargetAge,
                           std::size_t& DestCount)
    {
        for (std::size_t I = List.size(); I > 0; --I)
        {
            auto* Block = List[I - 1];
            if (Block->LiveCount == 0)
            {
                for (auto* Ext : Block->Externals)
                    ReleaseBlockObjectExternal(Ext);
                BlockRegistry.erase(Block);
                if (FreeBlocks.size() < 1024)
                {
                    Block->Reset();
                    FreeBlocks.push_back(Block);
                }
                else
                    DestroyNurseryBlock(Block);
                continue;
            }
            if (TargetAge == ScriptAge::Old)
            {
                std::size_t IgnoredYoung = 0;
                Block->HasYoung = false;
                Block->InRecyclableList = false;
                SweepBlockCoalescing(Block, false, IgnoredYoung);
                Dest.push_back(Block);
                continue;
            }
            Block->ForEachObject(nullptr,
                                 [&](ScriptObject* Obj)
                                 {
                                     if (!(Obj->State & ScriptDead))
                                     {
                                         if (Obj->ClearMark())
                                         {
                                             Obj->Age = TargetAge;
                                             ++DestCount;
                                         }
                                         else if (Obj->State & ScriptHasExternal)
                                             ReleaseBlockObjectExternal(Obj);
                                         else
                                             Obj->State = ScriptInBlock | ScriptDead | (Obj->State & ScriptIndexed);
                                     }
                                 });
            if (!Block->Externals.empty())
                std::erase_if(Block->Externals, [](ScriptObject* E) { return (E->State & ScriptDead) != 0; });
            Block->LiveCount = 0;
            Block->Generation = 1;
            Dest.push_back(Block);
        }
    };
    const std::size_t UsedYoungBlocks = YoungBlocks.size() + SurvivalBlocks.size();
    if (Major)
    {
        RecyclableBlocks.clear();
        ActiveRecycledBlocks.clear();
        std::vector<NurseryBlock*> NextOld;
        NextOld.reserve(OldBlocks.size() + SurvivalBlocks.size() + YoungBlocks.size());
        OldBlockObjectCount = 0;
        SurvivalBlockObjectCount = 0;
        SweepBlocks(OldBlocks, NextOld, ScriptAge::Old, OldBlockObjectCount);
        SweepBlocks(SurvivalBlocks, NextOld, ScriptAge::Old, OldBlockObjectCount);
        SweepBlocks(YoungBlocks, NextOld, ScriptAge::Old, OldBlockObjectCount);
        OldBlocks = std::move(NextOld);
        SurvivalBlocks.clear();
        YoungBlocks.clear();
    }
    else
    {
        std::vector<NurseryBlock*> NextSurvival;
        SurvivalBlockObjectCount = 0;
        SweepBlocks(SurvivalBlocks, OldBlocks, ScriptAge::Old, OldBlockObjectCount);
        SweepBlocks(YoungBlocks, NextSurvival, ScriptAge::Survival, SurvivalBlockObjectCount);
        SurvivalBlocks = std::move(NextSurvival);
        YoungBlocks.clear();
        if (!ActiveRecycledBlocks.empty())
        {
            std::vector<NurseryBlock*> NextActiveRecycled;
            for (auto* Block : ActiveRecycledBlocks)
            {
                std::size_t RemainingYoung = 0;
                SweepBlockCoalescing(Block, true, RemainingYoung);
                if (RemainingYoung > 0)
                    NextActiveRecycled.push_back(Block);
                else
                    Block->HasYoung = false;
            }
            ActiveRecycledBlocks = std::move(NextActiveRecycled);
        }
    }
    const std::size_t TargetFree = std::clamp<std::size_t>(UsedYoungBlocks, 16, 1024);
    if (FreeBlocks.size() > TargetFree)
    {
        const std::size_t Trim = (FreeBlocks.size() - TargetFree + 1) / 2;
        for (std::size_t I = 0; I < Trim; ++I)
            DestroyNurseryBlock(FreeBlocks[I]);
        FreeBlocks.erase(FreeBlocks.begin(), FreeBlocks.begin() + static_cast<std::ptrdiff_t>(Trim));
    }
    Nursery.Current = nullptr;
    Nursery.Cursor = nullptr;
    Nursery.ActiveEnd = nullptr;
    Nursery.FastLimit = nullptr;
    Nursery.AllocatedObjects = 0;
    // 按分配顺序原地压缩大对象新生代以维护 OwnsScript 所需的有序性，并完成 New->Survival->Old 的代际晋升。
    auto Keep = YoungScriptHeap.begin();
    for (ScriptObject* Object : YoungScriptHeap)
    {
        if (!Object->ClearMark())
        {
            RecycleObject{}(Object);
            continue;
        }
        if (Major || Object->Age == ScriptAge::Survival)
        {
            Object->Age = ScriptAge::Old;
            OldScriptHeap.push_back(std::unique_ptr<ScriptObject, RecycleObject>(Object));
        }
        else
        {
            Object->Age = ScriptAge::Survival;
            *Keep++ = Object;
        }
    }
    YoungScriptHeap.truncate(Keep);
    for (auto* Object : NextRemembered)
        Remember(Object);
    const auto Collected = Before - GetScriptObjectCount();
    if (Major)
        ++MajorCollectionCount;
    else
        ++MinorCollectionCount;
    TotalCollectedScriptObjects += Collected;
    if (!Major)
    {
        // 根据存活率自适应缩放新生代配额，在高低阈值之间保持稳定以避免震荡。
        const auto Survivors = GetYoungObjectCount() + Promotions;
        if (Survivors > YoungBefore / 8)
            NurseryAllowance = std::min(MaximumNurseryAllowance, NurseryAllowance * 2);
        else if (Survivors <= YoungBefore / 64 && YoungBefore >= NurseryAllowance / 2)
            NurseryAllowance = std::max(MinimumCollectionGrowth, NurseryAllowance / 2);
        if (YoungStringsBefore >= NextYoungStringSweep)
            NextYoungStringSweep =
                YoungStringHeap.size() + std::min(MaximumNurseryAllowance,
                                                  std::max(MinimumCollectionGrowth, NextYoungStringSweep * 2));
    }
    else if (WrapperPressure && Promotions >= NextMinorCollectionCount)
    {
        // 延迟触发的原生批量分配填满了两代堆，为同类批次预留双倍空间。
        const auto Batch = std::min(Promotions, MaximumNurseryAllowance / 2);
        NurseryAllowance =
            std::max(NurseryAllowance, std::min(MaximumNurseryAllowance, 2 * Batch + MinimumCollectionGrowth));
    }
    UpdateCollectionThresholds(Kind);
    return Collected;
}

GcStatistics Vm::GetGcStatistics() const
{
    GcStatistics Result;
    Result.ScriptObjectCount = GetScriptObjectCount();
    Result.OldScriptObjectCount = GetOldObjectCount();
    for (auto* Object = RememberedHead; Object; Object = Object->RememberedNext)
        ++Result.RememberedObjectCount;
    auto CountObject = [&](const auto& Script)
    {
        Result.EstimatedScriptBytes += Script->AllocationSize();
        if (Script->IsArray())
        {
            Result.EstimatedScriptBytes += StoragePool::AllocationSize(Script->Elements().ExternalBytes());
        }
        else if (Script->Shape)
        {
            Result.ScriptMemberCount +=
                Script->Shape->Layout ? Script->Shape->Layout->Locations.size() : Script->Shape->FieldSlots.size();
            if (Script->ExternalCapacity)
                Result.EstimatedScriptBytes += StoragePool::AllocationSize(Script->ExternalCapacity * sizeof(VmValue));
        }
        else
        {
            Result.ScriptMemberCount += Script->Members()->Count;
            Result.EstimatedScriptBytes += sizeof(*Script->Members()) + Script->Members()->Buckets.capacity() *
                                                                            sizeof(ScriptObject::MemberTable::Bucket);
        }
    };
    auto CountBlocks = [&](const std::vector<NurseryBlock*>& List)
    {
        for (const auto* Block : List)
        {
            const std::byte* ActiveCursor = Block == Nursery.Current ? Nursery.Cursor : nullptr;
            Block->ForEachObject(ActiveCursor,
                                 [&](const ScriptObject* Obj)
                                 {
                                     if (!(Obj->State & ScriptDead))
                                         CountObject(Obj);
                                 });
        }
    };
    CountBlocks(YoungBlocks);
    CountBlocks(SurvivalBlocks);
    CountBlocks(OldBlocks);
    std::ranges::for_each(YoungScriptHeap, CountObject);
    std::ranges::for_each(OldScriptHeap, CountObject);
    Result.MinorCollectionCount = MinorCollectionCount;
    Result.MajorCollectionCount = MajorCollectionCount;
    Result.CollectionCount = MinorCollectionCount + MajorCollectionCount;
    Result.TotalAllocatedScriptObjects = TotalAllocatedScriptObjects;
    Result.TotalCollectedScriptObjects = TotalCollectedScriptObjects;
    Result.NextCollectionObjectCount = GetOldObjectCount() + NextMinorCollectionCount;
    Result.NativeRegistryEntries = NativeRegistry.size();
    return Result;
}

Value Vm::CollectMemoryStatsValue()
{
    const auto Stats = GetGcStatistics();
    std::size_t StringCount = YoungStringHeap.size() + OldStringHeap.size();
    std::size_t StringBytes = 0;
    for (const auto* S : YoungStringHeap)
        StringBytes += S->AllocationBytes();
    for (const auto* S : OldStringHeap)
        StringBytes += S->AllocationBytes();

    std::size_t ByteBufferCount = 0;
    std::size_t ByteBufferBytes = 0;
    for (const auto& [_, Box] : NativeHeap)
    {
        if (Box.Memory == VmNativeBox::MemoryKind::Buffer && Box.Buffer)
        {
            ++ByteBufferCount;
            ByteBufferBytes += Box.Buffer->Size;
        }
    }

    double WorkingSetBytes = 0;
    double PrivateBytes = 0;
    double PeakWorkingSetBytes = 0;
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX Pmc{};
    Pmc.cb = sizeof(Pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&Pmc), sizeof(Pmc)))
    {
        WorkingSetBytes = static_cast<double>(Pmc.WorkingSetSize);
        PrivateBytes = static_cast<double>(Pmc.PrivateUsage);
        PeakWorkingSetBytes = static_cast<double>(Pmc.PeakWorkingSetSize);
    }
#endif

    auto* Out = CreateScriptObject();
    auto SetNum = [&](std::string_view Key, double Val) { Out->SetRaw(Value::String(std::string(Key)), Value::Number(Val)); };
    SetNum("ScriptObjects", static_cast<double>(Stats.ScriptObjectCount));
    SetNum("YoungScriptObjects", static_cast<double>(Stats.ScriptObjectCount - Stats.OldScriptObjectCount));
    SetNum("OldScriptObjects", static_cast<double>(Stats.OldScriptObjectCount));
    SetNum("ScriptBytes", static_cast<double>(Stats.EstimatedScriptBytes));
    SetNum("StringCount", static_cast<double>(StringCount));
    SetNum("StringBytes", static_cast<double>(StringBytes));
    SetNum("NativeObjects", static_cast<double>(NativeHeap.size()));
    SetNum("ByteBufferCount", static_cast<double>(ByteBufferCount));
    SetNum("ByteBufferBytes", static_cast<double>(ByteBufferBytes));
    SetNum("ExternalMemoryBytes", static_cast<double>(ExternalMemoryBytes));
    SetNum("MinorCollections", static_cast<double>(Stats.MinorCollectionCount));
    SetNum("MajorCollections", static_cast<double>(Stats.MajorCollectionCount));
    SetNum("TotalAllocatedObjects", static_cast<double>(Stats.TotalAllocatedScriptObjects));
    SetNum("TotalCollectedObjects", static_cast<double>(Stats.TotalCollectedScriptObjects));
    SetNum("ProcessWorkingSetBytes", WorkingSetBytes);
    SetNum("ProcessPrivateBytes", PrivateBytes);
    SetNum("ProcessPeakWorkingSetBytes", PeakWorkingSetBytes);
    return Value::FromScript(Out);
}

Value Vm::CollectHeapSummaryValue(std::size_t Limit)
{
    struct Bucket
    {
        std::size_t Count = 0;
        std::size_t Bytes = 0;
    };
    std::unordered_map<std::string, Bucket> Buckets;

    auto AddScript = [&](const ScriptObject* Script)
    {
        std::size_t Bytes = Script->AllocationSize();
        std::string Name;
        if (Script->IsArray())
        {
            Bytes += StoragePool::AllocationSize(Script->Elements().ExternalBytes());
            const auto* Desc = Script->GetTypeDescriptor();
            if (Desc && !Desc->Children.empty() && Desc->Children[0])
                Name = "Array<" + Desc->Children[0]->Name + ">";
            else
                Name = "Array";
        }
        else if (Script->Shape)
        {
            if (Script->ExternalCapacity)
                Bytes += StoragePool::AllocationSize(Script->ExternalCapacity * sizeof(VmValue));
            if (Script->Shape->Class && Script->Shape->Class->Type)
                Name = Script->Shape->Class->Type->Name;
            else
                Name = "object";
        }
        else
        {
            Bytes += sizeof(*Script->Members()) +
                     Script->Members()->Buckets.capacity() * sizeof(ScriptObject::MemberTable::Bucket);
            Name = "object";
        }
        auto& B = Buckets[std::move(Name)];
        ++B.Count;
        B.Bytes += Bytes;
    };

    auto ScanBlocks = [&](const std::vector<NurseryBlock*>& List)
    {
        for (const auto* Block : List)
        {
            const std::byte* ActiveCursor = Block == Nursery.Current ? Nursery.Cursor : nullptr;
            Block->ForEachObject(ActiveCursor,
                                 [&](const ScriptObject* Obj)
                                 {
                                     if (!(Obj->State & ScriptDead))
                                         AddScript(Obj);
                                 });
        }
    };
    ScanBlocks(YoungBlocks);
    ScanBlocks(SurvivalBlocks);
    ScanBlocks(OldBlocks);
    for (const auto* S : YoungScriptHeap)
        AddScript(S);
    for (const auto& S : OldScriptHeap)
        AddScript(S.get());

    auto& StrBucket = Buckets["string"];
    for (const auto* S : YoungStringHeap)
    {
        ++StrBucket.Count;
        StrBucket.Bytes += S->AllocationBytes();
    }
    for (const auto* S : OldStringHeap)
    {
        ++StrBucket.Count;
        StrBucket.Bytes += S->AllocationBytes();
    }

    for (const auto& [Ptr, Box] : NativeHeap)
    {
        std::string Name = "native";
        if (Ptr && Ptr->GetNativeObjectType())
            Name = Ptr->GetNativeObjectType()->GetId().Name;
        auto& B = Buckets[std::move(Name)];
        ++B.Count;
        B.Bytes += sizeof(VmNativeBox) +
                   ((Box.Memory == VmNativeBox::MemoryKind::Buffer && Box.Buffer) ? Box.Buffer->Size : 0);
    }

    std::vector<std::pair<std::string, Bucket>> Ranked(Buckets.begin(), Buckets.end());
    std::sort(Ranked.begin(), Ranked.end(),
              [](const auto& A, const auto& B)
              {
                  if (A.second.Bytes != B.second.Bytes)
                      return A.second.Bytes > B.second.Bytes;
                  if (A.second.Count != B.second.Count)
                      return A.second.Count > B.second.Count;
                  return A.first < B.first;
              });
    if (Limit > 0 && Ranked.size() > Limit)
        Ranked.resize(Limit);

    struct SuppressGuard
    {
        Vm& Machine;
        explicit SuppressGuard(Vm& M) : Machine(M) { ++Machine.GcSuppressionDepth; Machine.RefreshCollectionPending(); }
        ~SuppressGuard() { --Machine.GcSuppressionDepth; Machine.RefreshCollectionPending(); }
    } Guard(*this);

    auto* Result = CreateArray();
    for (const auto& [TypeName, Info] : Ranked)
    {
        auto* Row = CreateScriptObject();
        Row->SetRaw(Value::String("Type"), Value::String(TypeName));
        Row->SetRaw(Value::String("Count"), Value::Number(static_cast<double>(Info.Count)));
        Row->SetRaw(Value::String("Bytes"), Value::Number(static_cast<double>(Info.Bytes)));
        Result->AppendArray(Value::FromScript(Row));
    }
    return Value::FromScript(Result);
}

} // namespace Feather
