#include "Internal.h"
#include "../Object/MemberTable.hpp"

#include <algorithm>
#include <limits>
#include <memory_resource>

namespace Feather {
namespace {
constexpr std::size_t MinimumCollectionGrowth = 1024;

std::size_t NextSweepSize(std::size_t Live, std::size_t MinimumGrowth = MinimumCollectionGrowth) {
    auto Growth = std::max(MinimumGrowth, Live);
    auto Maximum = std::numeric_limits<std::size_t>::max();
    return Live > Maximum - Growth ? Maximum : Live + Growth;
}
}

void Vm::UpdateCollectionThresholds(Collection Kind, std::size_t NurseryDemand) {
    // The young allocation limit also schedules a full collection at the combined heap limit.
    const auto Nursery = std::max(NurseryDemand, Kind == Collection::Minor ? NextMinorCollectionCount / 2
                                                : std::max(MinimumCollectionGrowth, NextMinorCollectionCount));
    NextMinorCollectionCount = std::min(Nursery, ScriptObjectLimit - OldScriptHeap.size());
    if (Kind == Collection::Major) {
        NextMajorCollectionCount = NextSweepSize(OldScriptHeap.size(), 2048);
        // A wrapper-triggered major traces every old object as well as the wrappers.
        NextWrapperSweep = NextSweepSize(StringHeap.size() + NativeHeap.size(),
                                         std::max(MinimumCollectionGrowth, OldScriptHeap.size() / 2));
        NextNativeRegistrySweep = NextSweepSize(NativeRegistry.size());
    }
    RefreshCollectionPending();
}

void Vm::RefreshCollectionPending() {
    CollectionPending = GcSuppressionDepth ? GetScriptObjectCount() >= ScriptObjectLimit :
        YoungScriptHeap.size() >= NextMinorCollectionCount || OldScriptHeap.size() >= NextMajorCollectionCount ||
        StringHeap.size() + NativeHeap.size() >= NextWrapperSweep;
}

void Vm::Remember(ScriptObject* Object) noexcept {
    Object->Age = ScriptAge::Remembered;
    Object->RememberedNext = RememberedHead;
    RememberedHead = Object;
}

void Vm::RegisterNativeObject(const std::shared_ptr<NativeObject>& Input) {
    if (!Input) throw std::invalid_argument("null NativeObject");
    if (Input->Type && &Input->Type->GetVm() != this)
        throw std::invalid_argument("NativeObject type belongs to another VM");
    if (NativeRegistry.size() >= NextNativeRegistrySweep) {
        std::erase_if(NativeInstanceTypes, [](const auto& E) { return E.second.first.expired(); });
        std::erase_if(NativeRegistry, [](const auto& Entry) { return Entry.expired(); });
        NextNativeRegistrySweep = NextSweepSize(NativeRegistry.size());
    }
    NativeRegistry.push_back(Input);
}

bool Vm::CanCollectDuringRun() const {
    if (ActiveRuns != 1 || ActiveNativeCalls != 0 || !ActiveExecution) return false;
#if FEATHER_ENABLE_DEBUGGER
    if (DebugCallbackSuppression != 0) return false;
#endif
    return true;
}

void Vm::CollectGarbageIfSafe() {
    if (!CanCollectDuringRun()) return;
    const bool Major = OldScriptHeap.size() >= NextMajorCollectionCount || GetScriptObjectCount() >= ScriptObjectLimit ||
        StringHeap.size() + NativeHeap.size() >= NextWrapperSweep;
    (void)CollectGarbageImpl(Major ? Collection::Major : Collection::Minor);
}

std::size_t Vm::CollectGarbage() {
    if (ActiveRuns != 0 || ActiveNativeCalls != 0)
        throw std::logic_error("GC requires an idle VM");
    return CollectGarbageImpl(Collection::Major);
}

std::size_t Vm::CollectGarbageImpl(Collection Kind) {
    const bool Major = Kind == Collection::Major;
    struct MarkReset {
        Vm& Machine;
        bool Major;
        int Exceptions = std::uncaught_exceptions();
        ~MarkReset() {
            if (Exceptions == std::uncaught_exceptions()) return;
            for (auto& Entry : Machine.YoungScriptHeap) Entry->Marked = false;
            if (!Major) return;
            for (auto& Entry : Machine.OldScriptHeap) Entry->Marked = false;
            for (auto& Entry : Machine.StringHeap) Entry->Marked = false;
            for (auto& [_, Entry] : Machine.NativeHeap) Entry.Marked = false;
        }
    } Reset{*this, Major};
    // Mark queues and visited nodes share one lifetime. Small collections can
    // trace the entire graph without allocating individual hash nodes.
    std::byte Buffer[4096];
    std::pmr::monotonic_buffer_resource Scratch(Buffer, sizeof Buffer);
    std::pmr::vector<ScriptObject*> ScriptWork(&Scratch);
    std::pmr::vector<std::shared_ptr<NativeObject>> NativeWork(&Scratch);
    std::pmr::unordered_set<NativeObject*> SeenNative(&Scratch);
    SeenNative.reserve(std::min<std::size_t>(64, ConstantValues.size() + Globals.size()));
    std::size_t Promotions = 0;
    auto MarkScript = [&](ScriptObject* Input) {
        if (Input->Owner != this) throw std::invalid_argument("foreign ScriptObject in GC graph");
        if (Input->Marked || (!Major && Input->Age >= ScriptAge::Old)) return;
        Input->Marked = true;
        Promotions += Major ? Input->Age < ScriptAge::Old : Input->Age == ScriptAge::Survival;
        ScriptWork.push_back(Input);
    };
    auto MarkPublic = [&](const Value& Input) {
        if (Input.GetType() != ValueType::Object) return;
        if (Input.IsScriptObject()) {
            auto* Script = Input.AsScriptObject();
            if (!OwnsScript(Input)) throw std::invalid_argument("foreign or stale ScriptObject in GC graph");
            MarkScript(Script);
        } else {
            const auto& Native = Input.AsNativeObject();
            if (SeenNative.insert(Native.get()).second) NativeWork.push_back(Native);
        }
    };
    auto MarkValue = [&](VmValue Input) {
        if (Input.IsScriptObject()) MarkScript(Input.AsScriptObject());
        else if (!Major) return; // All native boxes remain live and are visited below.
        else if (Input.IsString()) Input.StringBox()->Marked = true;
        else if (Input.IsNativeObject()) {
            auto* Box = Input.NativeBox();
            Box->Marked = true;
            if (SeenNative.insert(Box->Object.get()).second) NativeWork.push_back(Box->Object);
        }
    };
    for (auto Builtin : {BuiltinImport, BuiltinTypeModule, BuiltinArray, BuiltinByteBuffer, BuiltinVmModule})
        MarkValue(Builtin);
    for (const auto& Entry : ConstantValues) MarkValue(Entry);
    for (const auto& [_, Layout] : ClassLayouts) {
        if (!Layout.Shape) continue;
        for (auto Offset : Layout.Shape->Layout->TracedOffsets) MarkValue(Layout.Defaults[Offset / sizeof(VmValue)]);
    }
    for (const auto& [_, Entry] : Globals) MarkValue(Entry);
    for (const auto& [_, Instance] : LoadedModules) {
        for (const auto& Entry : Instance->ConstantValues) MarkValue(Entry);
        for (const auto& [__, Entry] : Instance->Globals) MarkValue(Entry);
        MarkValue(Instance->InitializationError);
        MarkValue(Instance->Namespace);
    }
    for (const auto& [_, Entry] : HostRoots) MarkPublic(Entry);
    for (auto* State = ActiveExecution; State; State = State->GcParent) {
#if FEATHER_ENABLE_CODEGEN
        for (auto R = State->NativeRoots; R; R = R->Parent)
            for (auto Bits : std::span(R->Values, R->Count)) MarkValue(VmValue{Bits});
#endif
        const auto& Frames = State->Frames;
        for (const auto& Entry : State->CallArguments) MarkValue(Entry);
        // A call consumes its caller's temporary suffix. Only the prefix below
        // the call window remains live until return, including across nested GC.
        for (std::size_t I = 0; I < Frames.size(); ++I) {
            auto& Current = State->Frames[I];
            const auto End = I + 1 < Frames.size() ? Frames[I + 1].ReturnBase() : Current.Extent();
            const auto& Initialized = Current.Runtime->Initialized;
            if (Initialized) {
                // A clear bit may still contain an old pointer. Erase it before sweeping its target.
                auto Mask = Initialized[Current.SitePc()];
                for (auto Slot = Current.LocalsBase; Slot < End; ++Slot, Mask >>= 1) {
                    auto& Value = State->Values[Slot];
                    if (Mask & 1) {
                        MarkValue(Value);
                    } else {
                        Value = VmValue::Null();
                    }
                }
            } else {
                for (auto Slot = Current.LocalsBase; Slot < End; ++Slot) {
                    MarkValue(State->Values[Slot]);
                }
            }
            if (I + 1 < Frames.size()) {
                FrameStack::Clear(State->Values, End, Frames[I + 1].LocalsBase);
            }
            if (Current.Flags & Frame::HasSetterInput) {
                MarkValue(Current.Cold->SetterInput);
            }
            if (Major && !Current.Runtime->Rooted) {
                if (!(Current.Flags & Frame::HasOwnedFunction)) {
                    Current.EnsureExtras().OwnedFunction = NativeHeap.at(Current.Runtime->Function).Object;
                    Current.Flags |= Frame::HasOwnedFunction;
                }
                MarkPublic(Value::FromObject(Current.Cold->OwnedFunction));
            }
            if (Current.Flags & Frame::HasArguments) {
                for (const auto& Entry : Current.Cold->Arguments) {
                    MarkValue(Entry);
                }
            }
        }
        // Values retains its high-water size. Future frames can reuse this tail after the sweep.
        FrameStack::Clear(State->Values, Frames.empty() ? 0 : Frames.back().Extent(), State->Values.size());
    }
    for (const auto& Entry : NativeRegistry) {
        auto Native = Entry.lock();
        if (!Native) continue;
        // Ignore the box's strong reference when deciding if the host owns a root.
        if (Native.use_count() > (NativeHeap.contains(Native.get()) ? 2 : 1) &&
            SeenNative.insert(Native.get()).second) NativeWork.push_back(std::move(Native));
    }
    auto VisitChildren = [](const ScriptObject& Object, auto Visit) {
        Object.VisitBoxedFields(Visit);
        if (Object.Members) Object.Members->ForEach([&](VmValue Key, VmValue Entry) { Visit(Key); Visit(Entry); });
        if (Object.IsArray()) for (auto Entry : Object.Elements.BoxedValues()) Visit(Entry);
    };
    std::pmr::vector<ScriptObject*> NextRemembered(&Scratch);
    auto TraceChildren = [&](ScriptObject* Object) {
        if (Major || Object->Age == ScriptAge::New) {
            VisitChildren(*Object, MarkValue);
            return;
        }
        // After this minor, only today's New children will still be young. Record their old or promoting owners.
        bool HasNew = false;
        VisitChildren(*Object, [&](VmValue V) {
            MarkValue(V);
            if (V.IsScriptObject() && V.AsScriptObject()->Age == ScriptAge::New) HasNew = true;
        });
        if (HasNew) NextRemembered.push_back(Object);
    };
    if (!Major) {
        // An old script can be the sole owner of a native box. Its mutable public members still root young scripts.
        for (const auto& [_, Box] : NativeHeap)
            if ((Box.Object->HasFlag(Object::Flag::Closure) || !Box.Object->GcVisibleMembers.empty() || (Box.Script && (!Box.Script->MethodCache.empty() || !Box.Script->NativeExports.empty()))) &&
                SeenNative.insert(Box.Object.get()).second)
                NativeWork.push_back(Box.Object);
        for (auto* Object = RememberedHead; Object; Object = Object->RememberedNext) TraceChildren(Object);
    }
    while (!ScriptWork.empty() || !NativeWork.empty()) {
        while (!ScriptWork.empty()) {
            auto Script = ScriptWork.back(); ScriptWork.pop_back();
            TraceChildren(Script);
        }
        while (!NativeWork.empty()) {
            auto Native = std::move(NativeWork.back()); NativeWork.pop_back();
            if (auto* F = FunctionObject::FromObject(Native.get())) {
                if (F->GetOwner() != Program && !ModuleByProgram.contains(F->GetOwner().get()))
                    throw std::invalid_argument("foreign function in GC graph");
                for (const auto& Site : F->Runtime.NativeExports) {
                    MarkValue(Site.Namespace);
                    MarkValue(Site.Callable);
                }
                for (const auto& Site : F->Runtime.MethodCache)
                    for (const auto& Entry : Site.Entries)
                        if (Entry.Receiver) MarkValue(Entry.Target);
            }
            if (auto* Closure = ClosureObject::FromObject(Native.get()))
                for (auto Capture : Closure->Captures) MarkValue(Capture);
            for (const auto& [_, Entry] : Native->GcVisibleMembers) MarkPublic(Entry);
        }
    }
    return Sweep(Kind, Promotions, NextRemembered);
}

std::size_t Vm::Sweep(Collection Kind, std::size_t Promotions, std::span<ScriptObject* const> NextRemembered) {
    const bool Major = Kind == Collection::Major;
    const bool WrapperPressure = StringHeap.size() + NativeHeap.size() >= NextWrapperSweep;
    // Reserve before sweeping so allocation failure leaves the heap and its remembered edges intact.
    const auto Required = OldScriptHeap.size() + Promotions;
    if (Required > OldScriptHeap.capacity()) {
        const auto Capacity = std::max(Required, NextSweepSize(OldScriptHeap.size()));
        OldScriptHeap.reserve(Capacity);
    }
    const auto Before = GetScriptObjectCount();
    if (Major) {
        std::erase_if(OldScriptHeap, [](auto& Object) {
            if (!Object->Marked) return true;
            Object->Marked = false;
            Object->Age = ScriptAge::Old;
            return false;
        });
        ShortConcats.fill({});
        std::erase_if(ShortStrings, [](const auto& Entry) { return !Entry.second->Marked; });
        std::erase_if(StringHeap, [](auto& Entry) { return !std::exchange(Entry->Marked, false); });
        std::erase_if(NativeHeap, [](const auto& Entry) { return !Entry.second.Marked; });
        for (auto& [_, Box] : NativeHeap) Box.Marked = false;
        std::erase_if(NativeRegistry, [](const auto& Entry) { return Entry.expired(); });
    } else {
        for (auto* Object = RememberedHead; Object; Object = Object->RememberedNext) Object->Age = ScriptAge::Old;
    }
    RememberedHead = nullptr;
    for (auto& Object : YoungScriptHeap) {
        if (!std::exchange(Object->Marked, false)) {
            Object.reset();
        } else if (Major || Object->Age == ScriptAge::Survival) {
            Object->Age = ScriptAge::Old;
            OldScriptHeap.push_back(std::move(Object));
        } else {
            Object->Age = ScriptAge::Survival;
        }
    }
    std::erase(YoungScriptHeap, nullptr);
    for (auto* Object : NextRemembered) Remember(Object);
    const auto Collected = Before - GetScriptObjectCount();
    if (Major) ++MajorCollectionCount;
    else ++MinorCollectionCount;
    TotalCollectedScriptObjects += Collected;
    // A native call can fill both heaps before its first safepoint. A major
    // then does the nursery's work too. Budget for similar surviving batches
    // alongside ordinary allocations, just as a minor accounts for survivors.
    size_t NurseryDemand = 0;
    if (!Major) NurseryDemand = NextSweepSize(YoungScriptHeap.size() + Promotions);
    else if (WrapperPressure && Promotions >= NextMinorCollectionCount)
        NurseryDemand = NextSweepSize(Promotions, Promotions + MinimumCollectionGrowth);
    UpdateCollectionThresholds(Kind, NurseryDemand);
    return Collected;
}

GcStatistics Vm::GetGcStatistics() const {
    GcStatistics Result;
    Result.ScriptObjectCount = GetScriptObjectCount();
    Result.OldScriptObjectCount = OldScriptHeap.size();
    for (auto* Object = RememberedHead; Object; Object = Object->RememberedNext) ++Result.RememberedObjectCount;
    Result.EstimatedScriptBytes = Result.ScriptObjectCount * sizeof(ScriptObject);
    auto CountObject = [&](const auto& Script) {
        if (Script->IsArray()) Result.EstimatedScriptBytes += Script->Elements.Capacity * Script->Elements.Stride();
        if (Script->Shape) {
            Result.ScriptMemberCount += Script->Shape->Layout ? Script->Shape->Layout->Locations.size() : Script->Slots.Count;
            if (Script->ExtraSlots) Result.EstimatedScriptBytes += Script->SlotCapacity * sizeof(VmValue);
        } else if (Script->Members) {
            Result.ScriptMemberCount += Script->Members->Count;
            Result.EstimatedScriptBytes += sizeof(*Script->Members) +
                Script->Members->Buckets.capacity() * sizeof(ScriptObject::MemberTable::Bucket);
        }
    };
    std::ranges::for_each(YoungScriptHeap, CountObject);
    std::ranges::for_each(OldScriptHeap, CountObject);
    Result.MinorCollectionCount = MinorCollectionCount;
    Result.MajorCollectionCount = MajorCollectionCount;
    Result.CollectionCount = MinorCollectionCount + MajorCollectionCount;
    Result.TotalAllocatedScriptObjects = TotalAllocatedScriptObjects;
    Result.TotalCollectedScriptObjects = TotalCollectedScriptObjects;
    Result.NextCollectionObjectCount = OldScriptHeap.size() + NextMinorCollectionCount;
    Result.NativeRegistryEntries = NativeRegistry.size();
    return Result;
}

} // namespace Feather
