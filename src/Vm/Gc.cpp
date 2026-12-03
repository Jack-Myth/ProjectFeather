#include "Internal.hpp"

#include <algorithm>
#include <limits>
#include <memory_resource>

namespace Feather {
namespace {
constexpr std::size_t MinimumCollectionGrowth = 1024;

std::size_t NextSweepSize(std::size_t Live) {
    auto Growth = std::max(MinimumCollectionGrowth, Live);
    auto Maximum = std::numeric_limits<std::size_t>::max();
    return Live > Maximum - Growth ? Maximum : Live + Growth;
}
}

void Vm::UpdateCollectionThresholds() {
    NextCollectionObjectCount = std::min(NextSweepSize(ScriptHeap.size()), ScriptObjectLimit);
    CollectionPending = ScriptHeap.size() >= NextCollectionObjectCount;
    NextWrapperSweep = NextSweepSize(StringHeap.size() + NativeHeap.size());
    NextNativeRegistrySweep = NextSweepSize(NativeRegistry.size());
}

void Vm::RegisterNativeObject(const std::shared_ptr<NativeObject>& Input) {
    if (!Input) throw std::invalid_argument("null NativeObject");
    if (Input->Type && &Input->Type->GetVm() != this)
        throw std::invalid_argument("NativeObject type belongs to another VM");
    if (NativeRegistry.size() >= NextNativeRegistrySweep) {
        std::erase_if(NativeRegistry, [](const auto& Entry) { return Entry.expired(); });
        NextNativeRegistrySweep = NextSweepSize(NativeRegistry.size());
    }
    NativeRegistry.push_back(Input);
}

void Vm::CollectGarbageIfSafe() {
    if (ActiveRuns != 1 || ActiveNativeCalls != 0 || DebugCallbackSuppression != 0 || !ActiveExecution)
        return;
    (void)CollectGarbageImpl();
}

std::size_t Vm::CollectGarbage() {
    if (ActiveRuns != 0 || ActiveNativeCalls != 0)
        throw std::logic_error("GC requires an idle VM");
    return CollectGarbageImpl();
}

std::size_t Vm::CollectGarbageImpl() {
    struct MarkReset {
        Vm& Machine;
        ~MarkReset() {
            for (auto& Entry : Machine.ScriptHeap) Entry->Marked = false;
            for (auto& Entry : Machine.StringHeap) Entry->Marked = false;
            for (auto& [_, Entry] : Machine.NativeHeap) Entry.Marked = false;
        }
    } Reset{*this};
    // Mark queues and visited nodes share one lifetime. Small collections can
    // trace the entire graph without allocating individual hash nodes.
    std::byte Buffer[4096];
    std::pmr::monotonic_buffer_resource Scratch(Buffer, sizeof Buffer);
    std::pmr::vector<ScriptObject*> ScriptWork(&Scratch);
    std::pmr::vector<std::shared_ptr<NativeObject>> NativeWork(&Scratch);
    std::pmr::unordered_set<NativeObject*> SeenNative(&Scratch);
    SeenNative.reserve(std::min<std::size_t>(64, ConstantValues.size() + Globals.size()));
    auto MarkScript = [&](ScriptObject* Input) {
        if (Input->Owner != this) throw std::invalid_argument("foreign ScriptObject in GC graph");
        if (!Input->Marked) { Input->Marked = true; ScriptWork.push_back(Input); }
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
    for (const auto& [_, Layout] : ClassLayouts)
        for (auto Default : Layout.Defaults) MarkValue(Default);
    for (const auto& [_, Entry] : Globals) MarkValue(Entry);
    for (const auto& [_, Instance] : LoadedModules) {
        for (const auto& Entry : Instance->ConstantValues) MarkValue(Entry);
        for (const auto& [__, Entry] : Instance->Globals) MarkValue(Entry);
        MarkValue(Instance->InitializationError);
        MarkValue(Instance->Namespace);
    }
    for (const auto& [_, Entry] : HostRoots) MarkPublic(Entry);
    if (ActiveExecution) {
        const auto& Frames = ActiveExecution->Frames;
        for (const auto& Entry : ActiveExecution->CallArguments) MarkValue(Entry);
        // A call consumes its caller's temporary suffix. Only the prefix below
        // the call window remains live until return, including across nested GC.
        for (std::size_t I = 0; I < Frames.size(); ++I) {
            auto& Current = ActiveExecution->Frames[I];
            const auto End = I + 1 < Frames.size() ? Frames[I + 1].ReturnBase() : Current.Extent();
            const auto& Initialized = Current.Runtime->Initialized;
            if (Initialized) {
                // A clear bit may still contain an old pointer. Erase it before sweeping its target.
                auto Mask = Initialized[Current.SitePc()];
                for (auto Slot = Current.LocalsBase; Slot < End; ++Slot, Mask >>= 1) {
                    auto& Value = ActiveExecution->Values[Slot];
                    if (Mask & 1) {
                        MarkValue(Value);
                    } else {
                        Value = VmValue::Null();
                    }
                }
            } else {
                for (auto Slot = Current.LocalsBase; Slot < End; ++Slot) {
                    MarkValue(ActiveExecution->Values[Slot]);
                }
            }
            if (I + 1 < Frames.size()) {
                FrameStack::Clear(ActiveExecution->Values, End, Frames[I + 1].LocalsBase);
            }
            if (Current.Flags & Frame::HasSetterInput) {
                MarkValue(Current.Cold->SetterInput);
            }
            if (!Current.Runtime->Rooted) {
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
        FrameStack::Clear(ActiveExecution->Values, Frames.empty() ? 0 : Frames.back().Extent(),
                          ActiveExecution->Values.size());
    }
    for (const auto& Entry : NativeRegistry) {
        auto Native = Entry.lock();
        if (!Native) continue;
        // Ignore the box's strong reference when deciding if the host owns a root.
        if (Native.use_count() > (NativeHeap.contains(Native.get()) ? 2 : 1) &&
            SeenNative.insert(Native.get()).second) NativeWork.push_back(std::move(Native));
    }
    while (!ScriptWork.empty() || !NativeWork.empty()) {
        while (!ScriptWork.empty()) {
            auto Script = ScriptWork.back(); ScriptWork.pop_back();
            for (const auto& Entry : Script->Slots.Values()) MarkValue(Entry);
            if (Script->Members) for (const auto& [_, Entry] : *Script->Members) MarkValue(Entry);
            if (Script->Elements) for (auto Entry : *Script->Elements) MarkValue(Entry);
        }
        while (!NativeWork.empty()) {
            auto Native = std::move(NativeWork.back()); NativeWork.pop_back();
            if (auto* F = FunctionObject::FromObject(Native.get())) {
                if (F->GetOwner() != Program && !ModuleByProgram.contains(F->GetOwner().get()))
                    throw std::invalid_argument("foreign function in GC graph");
                for (const auto& Site : F->Runtime.MethodCache)
                    for (const auto& Entry : Site.Entries)
                        if (Entry.Receiver) MarkValue(Entry.Target);
            }
            for (const auto& [_, Entry] : Native->GcVisibleMembers) MarkPublic(Entry);
        }
    }
    std::erase_if(ShortStrings, [](const auto& Entry) { return !Entry.second->Marked; });
    std::erase_if(StringHeap, [](const auto& Entry) { return !Entry->Marked; });
    std::erase_if(NativeHeap, [](const auto& Entry) { return !Entry.second.Marked; });
    std::erase_if(NativeRegistry, [](const auto& Entry) { return Entry.expired(); });
    auto Before = ScriptHeap.size();
    std::erase_if(ScriptHeap, [](const auto& Entry) { return !Entry->Marked; });
    auto Collected = Before - ScriptHeap.size();
    ++CollectionCount;
    TotalCollectedScriptObjects += Collected;
    UpdateCollectionThresholds();
    return Collected;
}
GcStatistics Vm::GetGcStatistics() const {
    GcStatistics Result;
    Result.ScriptObjectCount = ScriptHeap.size();
    Result.EstimatedScriptBytes = ScriptHeap.size() * sizeof(ScriptObject);
    for (const auto& Script : ScriptHeap) {
        if (Script->Elements)
            Result.EstimatedScriptBytes += sizeof(*Script->Elements) + Script->Elements->capacity() * sizeof(VmValue);
        if (Script->Shape) {
            Result.ScriptMemberCount += Script->Slots.Count;
            if (Script->ExtraSlots) Result.EstimatedScriptBytes += Script->SlotCapacity * sizeof(VmValue);
        } else if (Script->Members) {
            Result.ScriptMemberCount += Script->Members->size();
            Result.EstimatedScriptBytes += sizeof(*Script->Members) + Script->Members->bucket_count() * sizeof(void*);
            for (const auto& [Key, _] : *Script->Members)
                Result.EstimatedScriptBytes += sizeof(Key) + sizeof(VmValue) + 2 * sizeof(void*) + Key.Text.capacity();
        }
    }
    Result.CollectionCount = CollectionCount;
    Result.TotalAllocatedScriptObjects = TotalAllocatedScriptObjects;
    Result.TotalCollectedScriptObjects = TotalCollectedScriptObjects;
    Result.NextCollectionObjectCount = NextCollectionObjectCount;
    Result.NativeRegistryEntries = NativeRegistry.size();
    return Result;
}

} // namespace Feather
