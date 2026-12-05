#include "../Backend.h"
#include "../../Codegen/RuntimeAbi.h"
#include "CallingConvention.h"
#include "../../Codegen/Analysis.h"
#include "../../Bytecode/Instruction.h"
#include "../../Codegen/BoxedType.hpp"
#include <asmjit/core/jit_runtime.h>
#include <bit>

#include "../../Codegen/ObjectLayout.h"

namespace Feather::Jit {
namespace {
using namespace asmjit;
using namespace asmjit::x86;
using X64::Registers;
using Layout = NativeObjectLayout;

class EmitErrors final : public ErrorHandler {
public:
    bool Failed = false;
    void handle_error(Error, const char*, BaseEmitter*) override { Failed = true; }
};

class Emitter {
public:
    Emitter(CodeHolder& Code, const FunctionRuntime& Function, const Codegen::Analysis& Info, const bool* CollectionPending)
        : A(&Code), Function(Function), Info(Info), CollectionPending(CollectionPending) {
        for (size_t I = 0; I < Info.Sites.size(); ++I) {
            Entries.push_back(A.new_label());
            Exits.push_back(A.new_label());
            CallExits.emplace_back();
        }
    }

    void Emit(const Codegen::ReplayPlan* Private = nullptr) {
        Replay = Private != nullptr;
        Guards = Replay && Private->Kind == Codegen::ReplayKind::GuardedMutator ? Private : nullptr;
        if (Replay) {
            Entry = A.new_label();
            Miss = A.new_label();
            A.bind(Entry);
            SavesFlag = !Guards && (Info.HasCalls || std::ranges::any_of(Info.Sites, &Codegen::InstructionInfo::LoopHeader));
            if (SavesFlag) {
                A.push(rbx);
                A.mov(rbx, X64::ThirdArgument);
            }
            Restart = A.new_label();
            A.bind(Restart);
            if (Guards) A.sub(rsp, GuardBytes());
            A.test(X64::State.r32(), X64::State.r32());
            A.jz(Miss);
            if (Guards) GuardMutator();
            if (!Function.Initialized) {
                A.mov(rax, VmValue::NullTag);
                for (unsigned N = Function.Body->ParameterCount; N < Function.RegisterCount; ++N)
                    A.mov(Slot(N), rax);
            }
        }
        std::map<unsigned, Label> Preheaders, Standard;
        for (const auto& Loop : Info.Loops) {
            if (Replay && !Loop.Calls.empty()) continue;
#ifdef FEATHER_TYPE_CONTRACTS
            if (!Loop.Header && Codegen::NeedsParameterCheck(*Function.Body)) continue;
#endif
            if (!std::ranges::all_of(Loop.Calls, [&](unsigned At) {
                Pc = At;
                const auto& I = Function.Code[At];
                if (auto Known = KnownReplayTarget(I))
                    return Known->Replay || Codegen::ClassifyReplay(*Known->Body, *Known->Function->GetOwner()).Kind != Codegen::ReplayKind::None;
                if (I.Code != Op::CallMethod || I.BC.C >= Codegen::LeafRegisterLimit) return false;
                const auto& Module = *Function.Function->GetOwner();
                const auto& Name = Info.CallName(Module, At);
                return std::ranges::any_of(Module.Classes, [&](const auto& C) { return C.Methods.contains(Name); });
            })) continue;
            Preheaders[Loop.Header] = A.new_label();
            Standard[Loop.Header] = Loop.BottomTest ? Entries[Loop.Header] : A.new_label();
            if (Loop.BottomTest) BranchEntries[Loop.Header - 1] = Preheaders.at(Loop.Header);
            BranchEntries[Loop.Latch] = Standard.at(Loop.Header);
        }
        auto Region = Info.NumericRegions.begin();
        for (Pc = 0; Pc < Entries.size(); ++Pc) {
            A.bind(Entries[Pc]);
            if (Info.Sites[Pc].Leader) CachedLayout = UINT32_MAX;
#ifdef FEATHER_TYPE_CONTRACTS
            // The VM validates parameters on every visit to PC zero.
            if (Pc == 0 && Codegen::NeedsParameterCheck(*Function.Body)) {
                A.xor_(eax, eax);
                A.ret();
            }
#endif
            if (Preheaders.contains(Pc) && Standard.at(Pc) != Entries[Pc]) {
                A.jmp(Preheaders.at(Pc));
                A.bind(Standard.at(Pc));
            }
            if (!Guards && Region != Info.NumericRegions.end() && Region->Begin == Pc) {
                EmitNumericRegion(*Region++);
                continue;
            }
            if (!Guards && Info.Sites[Pc].LoopHeader) Poll();
            EmitInstruction(Function.Code[Pc]);
        }
        // Interior resumes enter a checked suffix. These entries share tails
        // and join the main stream as soon as no prefix proof is needed.
        auto Resume = Entries;
        if (!Replay) {
            ScalarResume = true;
            Transfer = A.new_label();
            for (Pc = 0; Pc < Entries.size(); ++Pc)
                if (Info.Sites[Pc].NeedsPrefix) Resume[Pc] = A.new_label();
            for (Pc = 0; Pc < Entries.size(); ++Pc) {
                if (!Info.Sites[Pc].NeedsPrefix) continue;
                A.bind(Resume[Pc]);
                EmitInstruction(Function.Code[Pc]);
                if (Pc + 1 < Entries.size() && !Info.Sites[Pc + 1].NeedsPrefix) A.jmp(Entries[Pc + 1]);
            }
        }
        for (const auto& Loop : Info.Loops) {
            if (!Preheaders.contains(Loop.Header)) continue;
            Resume[Loop.Header] = Standard.at(Loop.Header);
            A.bind(Preheaders.at(Loop.Header));
            EmitLoop(Loop, Resume);
        }
        if (BarrierStub.is_valid()) EmitBarrierStub();
        if (Replay) {
            A.bind(Miss);
            A.mov(rax, Codegen::ReplayMiss);
            Return();
            return;
        }
        for (Pc = 0; Pc < Exits.size(); ++Pc) {
            const auto& Calls = CallExits[Pc];
            if (Calls.Script.is_valid()) {
                A.bind(Calls.Script);
                A.cmp(dword_ptr(X64::State, offsetof(FeatherNativeActivation, DepthBudget)), 0);
                A.je(Exits[Pc]);
                InvokeSite(FeatherCall, Resume);
            }
            if (Calls.ArrayAdd.is_valid()) {
                A.bind(Calls.ArrayAdd);
                InvokeSite(FeatherArrayAdd, Resume);
            }
            A.bind(Exits[Pc]);
            const auto& I = Function.Code[Pc];
            if (Pc + 1 < Entries.size()) {
                if (I.Code == Op::NewInstance) InvokeSite(FeatherNewInstance, Resume);
                auto Operation = Codegen::StringOperation(I.Code);
                if (Operation != FeatherStringCount) {
                    auto NonString = A.new_label();
                    A.mov(rax, Slot(I.BC.C));
                    A.shr(rax, 48);
                    A.cmp(eax, VmValue::StringTag >> 48);
                    A.jne(NonString);
                    if (Info.Sites[Pc].TryStringLeaf) TryString(I, Operation, Resume[Pc + 1]);
                    InvokeSite(FeatherStringSlow, Resume);
                    A.bind(NonString);
                }
            }
            A.mov(eax, Pc);
            A.ret();
        }
        A.bind(Transfer);
        A.mov(eax, FEATHER_NATIVE_TRANSFER);
        A.ret();
        Entries = std::move(Resume);
    }
    Label Entry;
    std::vector<Label> Entries;

private:
    bool Replay = false;
    const Codegen::ReplayPlan* Guards = nullptr;
    int GuardBytes() const { return static_cast<int>(Guards->Fields.size() * sizeof(void*)); }
    bool SavesFlag = false;
    int CallAlignment() const {
        // Entry RSP is 8 mod 16. The fast-loop frame preserves that parity.
        if (Guards) return (8 + GuardBytes()) % 16;
        return SavesFlag ? 0 : 8;
    }
    Label Miss, Restart;
    void Return() {
        if (Guards) A.add(rsp, GuardBytes());
        if (SavesFlag) A.pop(rbx);
        A.ret();
    }
    // FeatherCall can relocate the VM window. Each helper returns the current base or requests transfer.
    void InvokeSite(FeatherSiteOperation Operation, const std::vector<Label>& Resume) {
        A.push(X64::State);
        A.mov(Registers, X64::State);
        A.mov(X64::State.r32(), Pc);
        if (X64::ShadowSpace) A.sub(rsp, X64::ShadowSpace);
        A.call(imm(reinterpret_cast<uintptr_t>(FeatherGetRuntimeAbi()->Sites[Operation])));
        if (X64::ShadowSpace) A.add(rsp, X64::ShadowSpace);
        A.pop(X64::State);
        A.test(rax, rax);
        A.jz(Transfer);
        A.mov(Registers, rax);
        A.jmp(Resume[Pc + 1]);
    }
    void TryString(const Instruction& I, FeatherStringOperation Operation, Label Next) {
        A.push(Registers);
        A.push(X64::State);
        A.mov(rax, Slot(I.BC.B));
        A.mov(X64::ThirdArgument, Slot(I.BC.C));
        if (Operation == FeatherStringIndexSet) A.mov(X64::FourthArgument, Slot(I.A));
        A.mov(Registers, qword_ptr(rsp)); // activation
        A.mov(X64::State, rax);
        A.sub(rsp, X64::ShadowSpace + 8);
        A.call(imm(reinterpret_cast<uintptr_t>(FeatherGetRuntimeAbi()->Strings[Operation])));
        A.add(rsp, X64::ShadowSpace + 8);
        A.pop(X64::State);
        A.pop(Registers);
        auto Miss = A.new_label();
        A.cmp(rax, -1);
        A.je(Miss);
        if (Operation != FeatherStringIndexSet) A.mov(Slot(I.A), rax);
        A.jmp(Next);
        A.bind(Miss);
    }
    void LoadCollectFlag(Gp Into) {
        if (Replay) A.mov(Into, rbx);
        else A.mov(Into, reinterpret_cast<uintptr_t>(CollectionPending));
    }
    Assembler A;
    const FunctionRuntime& Function;
    const Codegen::Analysis& Info;
    const bool* CollectionPending;
    struct CallTargets { Label Script, ArrayAdd; };
    std::vector<CallTargets> CallExits;
    std::vector<Label> Exits;
    Label Transfer;
    uint32_t Pc = 0;

    const Codegen::NumericRegion* Active = nullptr;
    bool ScalarResume = false;
    uint32_t CachedLayout = UINT32_MAX; // R8 = slot base, XMM5 = shape or floating-point count.
    Label RegionTarget;
    std::vector<std::pair<uint32_t, Label>> Bailouts;
    const Codegen::NaturalLoop* Fast = nullptr;
    Label LoopMiss, LoopTarget;
    std::map<unsigned, unsigned> Fields, Arrays, Values, ReplayTargets;
    Label Cold() {
        if (Fast) return LoopMiss;
        if (Replay) return Miss;
        if (!Active) return CallExits[Pc].Script.is_valid() ? CallExits[Pc].Script : Exits[Pc];
        if (Bailouts.empty() || Bailouts.back().first != Pc)
            Bailouts.emplace_back(Pc, A.new_label());
        return Bailouts.back().second;
    }
    std::map<unsigned, Label> BranchEntries;
    Label CheckedTarget(unsigned At) const {
        return BranchEntries.contains(At) ? BranchEntries.at(At) : Entries[Info.Sites[At].Target];
    }
    Label Target() const { return Fast ? LoopTarget : Active ? RegionTarget : CheckedTarget(Pc); }
    static Mem Slot(unsigned N) { return qword_ptr(Registers, static_cast<int>(N * sizeof(VmValue))); }
    void Poll(Label Failure = {}) {
        LoadCollectFlag(r11);
        A.cmp(byte_ptr(r11), 0);
        if (Failure.is_valid()) A.jne(Failure);
        else if (Replay || Active || (Function.Code[Pc].Code != Op::NewInstance &&
                                      Codegen::StringOperation(Function.Code[Pc].Code) == FeatherStringCount)) A.jne(Cold());
        else {
            auto Continue = A.new_label();
            A.je(Continue);
            A.mov(eax, Pc);
            A.ret();
            A.bind(Continue);
        }
    }
    Vec Resident(unsigned N) const {
        if (Active) for (unsigned K = 0; K < Active->Residents.size(); ++K)
            if (Active->Residents[K].Slot == N) return xmm(3 + K);
        return {};
    }
    void Canonicalize(Vec X) {
        auto Done = A.new_label();
        A.ucomisd(X, X);
        A.jnp(Done);
        A.mov(rax, VmValue::FromNumber(std::numeric_limits<double>::quiet_NaN()).Bits);
        A.movq(X, rax);
        A.bind(Done);
    }
    void WriteDouble(unsigned N, Vec X) {
        auto Dest = Resident(N);
        // A guarded live-in can hold raw IEEE NaNs until its next spill.
        // A write-only temporary might still contain an unrelated boxed value
        // on an early exit, so keep that location boxed at every write.
        if (Active && (!Dest.is_valid() || !Active->Residents[Dest.id() - 3].LiveIn)) Canonicalize(X);
        if (Dest.is_valid()) A.movapd(Dest, X);
        else A.movq(Slot(N), X);
    }
    void Spill() {
        for (const auto& R : Active->Residents) {
            if (!R.Written) continue;
            auto X = Resident(R.Slot);
            if (R.LiveIn) Canonicalize(X);
            A.movq(Slot(R.Slot), X);
        }
    }
    void EmitNumericRegion(const Codegen::NumericRegion& Region) {
        // All live-ins pass the NaN-box tag guard before any write. Every
        // definition through the back-edge is numeric, so the guard dominates
        // every iteration. A PC entry in the middle uses its scalar cold step.
        A.mov(r10, VmValue::NullTag);
        for (auto N : Region.Inputs) {
            A.cmp(Slot(N), r10);
            A.jae(Cold());
        }
        // Numeric instructions preserve the base in R8. If the third
        // numeric resident borrows XMM5, park its layout key in R9.
        bool SaveKey = CachedLayout != UINT32_MAX && Region.Residents.size() == 3;
        if (SaveKey) A.movq(r9, xmm5);
        Active = &Region;
        for (auto& R : Region.Residents) A.movq(Resident(R.Slot), Slot(R.Slot));
        const auto Body = A.new_label(), Taken = A.new_label();
        auto TargetPc = Info.Sites[Region.End - 1].Target;
        RegionTarget = TargetPc == Region.Begin ? Body : Taken;
        A.bind(Body);
        Bailouts.clear();
        for (Pc = Region.Begin; Pc < Region.End; ++Pc) {
            if (Pc != Region.Begin) Entries[Pc] = Exits[Pc];
            if (Info.Sites[Pc].LoopHeader) Poll();
            EmitInstruction(Function.Code[Pc]);
        }
        Spill();
        if (SaveKey) A.movq(xmm5, r9);
        A.jmp(Entries[Region.End]);
        if (TargetPc != UINT32_MAX && TargetPc != Region.Begin) {
            A.bind(Taken);
            Spill();
            A.jmp(CheckedTarget(Region.End - 1));
        }
        for (auto [FaultPc, Exit] : Bailouts) {
            A.bind(Exit);
            Spill();
            A.jmp(Exits[FaultPc]);
        }
        Active = nullptr;
        Pc = Region.End - 1;
    }
    // The first two preheader values stay in nonvolatile registers across replay. Further values
    // live in the loop frame, which is released on every edge out of the specialized version.
    void LoadInvariant(Gp To, unsigned Index) {
        if (Index < 2) A.mov(To, Index ? r13 : r12);
        else A.mov(To, qword_ptr(rsp, 8 * (Index - 2)));
    }
    void SaveInvariant(unsigned Index, Gp From) {
        if (Index < 2) A.mov(Index ? r13 : r12, From);
        else A.mov(qword_ptr(rsp, 8 * (Index - 2)), From);
    }
    void ExactInt32(unsigned SlotIndex, Gp Result) {
        A.movq(xmm0, Slot(SlotIndex));
        A.cvttsd2si(Result.r32(), xmm0);
        A.cvtsi2sd(xmm1, Result.r32());
        A.movq(rax, xmm1);
        A.cmp(rax, Slot(SlotIndex)); // Bit equality excludes negative zero and boxed tags.
        A.jne(LoopMiss);
        A.movsxd(Result, Result.r32());
    }
    void SpillCounter() {
        if (Fast->Counter) {
            A.cvtsi2sd(xmm0, r14);
            A.movq(Slot(Fast->Counter->Slot), xmm0);
        }
    }
    void GuardLoopTarget(const Instruction& I, const FunctionRuntime* Known) {
        if (Known) {
            A.mov(r10, Known->Sites.Self.Bits);
            A.cmp(rax, r10);
            A.jne(Cold());
        } else {
            A.mov(r9d, I.BC.C + unsigned(I.Code == Op::CallMethod));
            GuardReplayTarget(Cold());
        }
    }
    void LoopCall(const Instruction& I) {
        CachedLayout = UINT32_MAX;
        auto Known = KnownReplayTarget(I);
        unsigned Base = I.Code == Op::CallGlobal ? I.A : I.BC.B;
        if (ReplayTargets.contains(Pc)) LoadInvariant(r11, ReplayTargets.at(Pc));
        else if (!Fast->CallSources.contains(Pc)) {
            A.mov(rax, Slot(Base));
            GuardLoopTarget(I, Known);
        }
        InvokeReplay(I, Base, Known, false, ReplayTargets.contains(Pc));
    }
    unsigned PlanLoopFrame(const Codegen::NaturalLoop& Loop, unsigned& Step) {
        unsigned Slots = 0;
        for (auto At : Loop.Fields) Fields[At] = Slots++;
        for (auto At : Loop.Arrays) {
            auto N = Function.Code[At].BC.B;
            if (Arrays.try_emplace(N, Slots).second) Slots += 2;
        }
        for (auto At : Loop.Globals) Values[At] = Slots++;
        for (auto At : Loop.Methods) Values[At] = Slots++;
        for (auto [At, Source] : Loop.CallSources) {
            Pc = At;
            auto Known = KnownReplayTarget(Function.Code[At]);
            if (!Known || !Known->Replay) ReplayTargets[At] = Slots++;
        }
        Step = Slots;
        if (Loop.Counter && Loop.Counter->StepSlot != UINT32_MAX) ++Slots;
        return Slots;
    }
    void GuardLoopInputs(const Codegen::NaturalLoop& Loop, unsigned Step) {
        // Hoist field, array and call-target probes into the preheader. A miss resumes the checked loop.
        for (auto [At, SlotIndex] : Fields) {
            Pc = At;
            const auto& I = Function.Code[At];
            Receiver(I.BC.B);
            A.mov(r9, qword_ptr(r8, Layout::Shape));
            A.test(r9, r9);
            A.jz(LoopMiss);
            A.mov(r11, reinterpret_cast<uintptr_t>(FieldCache(At)));
            A.cmp(r9, qword_ptr(r11, offsetof(Codegen::ShapeSite, Shape)));
            A.jne(LoopMiss);
            A.mov(eax, dword_ptr(r11, offsetof(Codegen::ShapeSite, Index)));
            A.cmp(rax, qword_ptr(r8, Layout::FieldCount));
            A.jae(LoopMiss);
            if (I.Code == Op::SetField && (Info.Sites[At].NumericOperands & 1)) {
                A.test(byte_ptr(r11, offsetof(Codegen::ShapeSite, AcceptedTypes)), TypeBit(ValueType::Number));
                A.jz(LoopMiss);
            }
            A.mov(r8, qword_ptr(r8, Layout::Fields));
            A.lea(rax, ptr(r8, rax, 3));
            SaveInvariant(SlotIndex, rax);
        }
        for (auto [N, Base] : Arrays) {
            Receiver(N);
            A.cmp(byte_ptr(r8, Layout::Indexed), 0);
            A.je(LoopMiss);
            A.mov(rax, qword_ptr(r8, Layout::Data));
            SaveInvariant(Base, rax);
            A.mov(rax, qword_ptr(r8, Layout::Count));
            SaveInvariant(Base + 1, rax);
        }
        for (auto [At, Index] : Values) {
            Pc = At;
            if (Function.Code[Pc].Code == Op::ResolveMethod) MethodTarget(Function.Code[Pc]);
            else {
                GlobalCell(LoopMiss);
                A.mov(rax, qword_ptr(r9));
                Checked(rax);
            }
            SaveInvariant(Index, rax);
        }
        for (auto [At, Source] : Loop.CallSources) {
            Pc = At;
            LoadInvariant(rax, Values.at(Source));
            auto Known = KnownReplayTarget(Function.Code[Pc]);
            GuardLoopTarget(Function.Code[Pc], Known);
            if (ReplayTargets.contains(Pc)) {
                if (Known) LoadKnownEntry(*Known);
                SaveInvariant(ReplayTargets.at(Pc), r11);
            }
        }
        if (Loop.Counter) {
            ExactInt32(Loop.Counter->Slot, r14);
            if (Loop.Counter->StepSlot != UINT32_MAX) {
                ExactInt32(Loop.Counter->StepSlot, r9);
                if (Loop.Counter->Subtract) A.neg(r9);
                SaveInvariant(Step, r9);
            }
        }
    }
    void AdvanceCounter(const Instruction& I, unsigned Step) {
        // Compute the next unboxed counter in a scratch register so an overflow exit can recover the old value.
        const auto& IV = *Fast->Counter;
        if (IV.StepSlot == UINT32_MAX) A.lea(r9, ptr(r14, IV.Step));
        else { LoadInvariant(r9, Step); A.add(r9, r14); }
        if (!IV.Bounded) {
            A.movsxd(rax, r9d);
            A.cmp(rax, r9);
            A.jne(Cold());
        }
        A.mov(r14, r9);
        if (I.Code == Op::IncrementBranchLessConst) {
            auto Limit = Function.Constants[I.BC.B].NumericValue();
            if (IV.Bounded) { A.cmp(r14, static_cast<int32_t>(Limit)); A.jl(Target()); }
            else {
                Double(Limit, xmm1);
                A.cvtsi2sd(xmm0, r14);
                A.ucomisd(xmm1, xmm0);
                A.ja(Target());
            }
        }
    }
    void EmitLoop(const Codegen::NaturalLoop& Loop, const std::vector<Label>& Resume) {
        // A short remaining run seldom repays saving nonvolatile registers and probing every binding.
        if (Loop.Counter && Loop.Counter->Bounded) {
            const auto Limit = Function.Constants[Function.Code[Loop.Latch].BC.B].NumericValue();
            Double(Limit - 8, xmm1);
            A.movq(xmm0, Slot(Loop.Counter->Slot));
            A.ucomisd(xmm0, xmm1);
            A.ja(Resume.at(Loop.Header));
        }
        Fast = &Loop;
        auto Failed = A.new_label();
        LoopMiss = Failed;
        unsigned Step;
        auto Slots = PlanLoopFrame(Loop, Step);
        // Preserve the caller's stack alignment for private leaf calls.
        const int SpillBytes = int(std::max(Slots, 2u) - 2) * 8;
        const int Bytes = (SpillBytes / 16) * 16 + 8;
        A.push(r14);
        A.push(r12);
        A.push(r13);
        A.sub(rsp, Bytes);
        GuardLoopInputs(Loop, Step);
        std::vector<Label> Body;
        for (auto At = Loop.Header; At <= Loop.Latch; ++At) Body.push_back(A.new_label());
        std::map<unsigned, Label> Edges;
        auto Leave = [&](unsigned At) {
            auto [It, New] = Edges.try_emplace(At);
            if (New) It->second = A.new_label();
            return It->second;
        };
        auto Suspend = A.new_label();
        if (Loop.BottomTest) A.jmp(Body.back());
        for (Pc = Loop.Header; Pc <= Loop.Latch; ++Pc) {
            if (Info.Sites[Pc].Leader) CachedLayout = UINT32_MAX;
            A.bind(Body[Pc - Loop.Header]);
            LoopMiss = Replay ? Suspend : Leave(Pc);
            const auto& I = Function.Code[Pc];
            auto Next = Info.Sites[Pc].Target;
            if (Next != UINT32_MAX)
                LoopTarget = Next >= Loop.Header && Next <= Loop.Latch ? Body[Next - Loop.Header] : Leave(Next);
            if (Pc == Loop.Header) Poll(Suspend);
            if (Loop.Counter && Pc == Loop.Counter->Update) {
                AdvanceCounter(I, Step);
                continue;
            }
            // Numeric consumers read R14 directly. Materialize only operands that really need boxed bits.
            if (Loop.Counter && !Info.Sites[Pc].Numeric && !Info.Sites[Pc].NumericMove) {
                const auto N = Loop.Counter->Slot;
                const auto& D = Bytecode::Describe(I.Code);
                bool Index = I.Code == Op::GetIndex || I.Code == Op::GetIndexOffset || I.Code == Op::SetIndex;
                if ((I.A == N && (D.A == Bytecode::Role::Register || I.Code == Op::SetIndex || I.Code == Op::SetField)) ||
                    (I.BC.B == N && D.B == Bytecode::Role::Register) || (I.BC.C == N && D.C == Bytecode::Role::Register && !Index))
                    SpillCounter();
            }
            if (I.Code == Op::Call || I.Code == Op::CallMethod || I.Code == Op::CallGlobal) LoopCall(I);
            else EmitInstruction(I);
        }
        if (Loop.Latch + 1 < Entries.size()) A.jmp(Leave(Loop.Latch + 1));
        auto Restore = [&] { A.add(rsp, Bytes); A.pop(r13); A.pop(r12); A.pop(r14); };
        for (auto [At, Edge] : Edges) {
            A.bind(Edge);
            SpillCounter();
            Restore();
            A.jmp(Resume.at(At));
        }
        A.bind(Suspend);
        if (!Replay) SpillCounter();
        Restore();
        if (Replay) A.jmp(Miss);
        else { A.mov(eax, Loop.Header); A.ret(); }
        A.bind(Failed);
        Restore();
        A.jmp(Resume.at(Loop.FirstPc()));
        Fast = nullptr;
        ReplayTargets.clear();
        Fields.clear();
        Arrays.clear();
        Values.clear();
    }
    void Number(unsigned N, Vec X) {
        if (Fast && Fast->Counter && Fast->Counter->Slot == N) {
            A.cvtsi2sd(X, r14);
            return;
        }
        if (Active) {
            auto Source = Resident(N);
            if (Source.is_valid()) A.movapd(X, Source);
            else A.movq(X, Slot(N));
            return;
        }
        A.mov(rax, Slot(N));
        if (!Guards && ((ScalarResume && !Fast) || !Info.Sites[Pc].KnownNumber(Function.Code[Pc], N))) {
            A.mov(r10, VmValue::NullTag);
            A.cmp(rax, r10);
            A.jae(Cold());
        }
        A.movq(X, rax);
    }
    void Double(double N, Vec X) {
        A.mov(rax, std::bit_cast<uint64_t>(N));
        A.movq(X, rax);
    }
    void Checked(Gp Value) {
        if (Guards) return;
        A.mov(r10, VmValue::RaisedTag);
        A.cmp(Value, r10);
        A.jae(Cold());
    }
    void StoreNumber(unsigned N) {
        if (!Active && Replay) Canonicalize(xmm0);
        else if (!Active) {
            // Replay with the original operands for NaN canonicalization.
            A.ucomisd(xmm0, xmm0);
            A.jp(Cold());
        }
        WriteDouble(N, xmm0);
    }
    void Receiver(unsigned N) {
        CachedLayout = UINT32_MAX;
        A.mov(r8, Slot(N));
        A.mov(rax, r8);
        A.shr(rax, 48);
        A.cmp(eax, VmValue::ScriptTag >> 48);
        A.jne(Cold());
        A.mov(r10, VmValue::Payload);
        A.and_(r8, r10);
    }
    Label BarrierStub;
    void EmitBarrierStub() {
        // Native layouts live in R8/XMM5 across stores. Preserve them and the region arguments on the cold call.
        A.bind(BarrierStub);
        A.push(rbp);
        A.mov(rbp, rsp);
        A.and_(rsp, -16);
        A.push(Registers);
        A.push(X64::State);
        A.push(r8);
        A.push(r9);
        A.push(rax);
        A.sub(rsp, X64::ShadowSpace + 8);
        A.movq(qword_ptr(rsp, X64::ShadowSpace), xmm5);
        A.mov(Registers, qword_ptr(r11, Layout::OwnerVm));
        A.mov(X64::State, r11);
        A.call(imm(reinterpret_cast<uintptr_t>(FeatherGetRuntimeAbi()->WriteBarrier)));
        A.movq(xmm5, qword_ptr(rsp, X64::ShadowSpace));
        A.add(rsp, X64::ShadowSpace + 8);
        A.pop(rax);
        A.pop(r9);
        A.pop(r8);
        A.pop(X64::State);
        A.pop(Registers);
        A.mov(rsp, rbp);
        A.pop(rbp);
        A.ret();
    }
    void AccessSlot(Mem Address, unsigned N, bool Set) {
        A.mov(rax, Set ? Slot(N) : Address);
        const bool Numeric = Set && (Guards || ((!ScalarResume || Fast) && (Info.Sites[Pc].NumericOperands & 1)) ||
                                     (Fast && Fast->Counter && Fast->Counter->Slot == N));
        if (!Set || Numeric) {
            if (!Set) Checked(rax);
            A.mov(Set ? Address : Slot(N), rax);
            return;
        }
        // Primitive stores skip both the raised-value check and the barrier with one tag comparison.
        auto Done = A.new_label();
        A.mov(r10, VmValue::ScriptTag);
        A.cmp(rax, r10);
        A.jb(Done);
        Checked(rax);
        A.mov(r10, VmValue::StringTag);
        A.cmp(rax, r10);
        A.jae(Done);
        A.mov(r11, VmValue::Payload);
        A.and_(r11, Slot(Function.Code[Pc].BC.B));
        A.cmp(byte_ptr(r11, Layout::Age), static_cast<uint8_t>(ScriptAge::Old));
        A.jne(Done);
        if (!BarrierStub.is_valid()) BarrierStub = A.new_label();
        A.call(BarrierStub);
        A.bind(Done);
        A.mov(Address, rax);
    }

    // R8 holds the storage base until a different receiver, equality probe
    // or call needs it. An evicted layout can be reconstructed from the
    // register without repeating tag checks on the proven path.
    void ReceiverStorage(const Instruction& I, bool Array, bool NeedShape = true) {
        const auto& Fact = Info.Sites[Pc];
        bool Proven = (!ScalarResume || Fast) && Fact.LayoutSource != UINT32_MAX;
        if (Proven && CachedLayout == Fact.LayoutSource) {
            if (!Array && NeedShape) A.movq(r9, xmm5);
            return;
        }
        CachedLayout = UINT32_MAX;
        if (Proven) {
            A.mov(r8, Slot(I.BC.B));
            A.mov(r10, VmValue::Payload);
            A.and_(r8, r10);
        } else Receiver(I.BC.B);
        if (Array) {
            if (!Proven) {
                A.cmp(byte_ptr(r8, Layout::Indexed), 0);
                A.je(Cold());
            }
            A.cvtsi2sd(xmm5, qword_ptr(r8, Layout::Count));
            A.mov(r8, qword_ptr(r8, Layout::Data));
        } else {
            A.mov(r9, qword_ptr(r8, Layout::Shape));
            if (!Proven) {
                A.test(r9, r9);
                A.jz(Cold());
            }
            A.mov(r8, qword_ptr(r8, Layout::Fields));
        }
        if (Proven || ((!ScalarResume || Fast) && Fact.KeepLayout)) {
            if (!Array) A.movq(xmm5, r9);
            CachedLayout = Proven ? Fact.LayoutSource : Pc;
        }
    }
    // For class fields, test nullability or match the stored object's shape against the VM's accepted shape.
    void GuardFieldValue(unsigned N) {
        auto Mask = byte_ptr(r11, offsetof(Codegen::ShapeSite, AcceptedTypes));
        if ((!ScalarResume || Fast) && (Info.Sites[Pc].NumericOperands & 1)) {
            A.test(Mask, TypeBit(ValueType::Number));
            A.jz(Cold());
            return;
        }
        auto Accepted = A.new_label(), NumberCase = A.new_label(), ObjectCase = A.new_label();
        A.cmp(Mask, UINT8_MAX);
        A.je(Accepted);
        A.mov(rax, Slot(N));
        A.mov(r10, VmValue::NullTag);
        A.cmp(rax, r10);
        A.jb(NumberCase);
        A.jne(ObjectCase);
        A.test(Mask, TypeBit(ValueType::Null));
        A.jz(Cold());
        A.jmp(Accepted);
        A.bind(ObjectCase);
        A.mov(r9, rax);
        A.shr(r9, 48);
        A.cmp(r9d, VmValue::ScriptTag >> 48);
        A.jne(Cold());
        A.mov(r10, VmValue::Payload);
        A.and_(rax, r10);
        A.mov(r9, qword_ptr(r11, offsetof(Codegen::ShapeSite, AcceptedShape)));
        A.test(r9, r9);
        A.jz(Cold());
        A.cmp(r9, qword_ptr(rax, Layout::Shape));
        A.jne(Cold());
        A.jmp(Accepted);
        A.bind(NumberCase);
        A.test(Mask, TypeBit(ValueType::Number));
        A.jz(Cold());
        A.bind(Accepted);
    }
    void GuardMutator() {
        // The leaf owns these slot addresses until return. Reads through them observe writes by aliased receivers.
        A.mov(r10, VmValue::NullTag);
        for (auto N : Guards->NumericParameters) {
            A.cmp(Slot(N), r10);
            A.jae(Miss);
        }
        unsigned ReceiverSlot = UINT32_MAX;
        for (unsigned N = 0; N < Guards->Fields.size(); ++N) {
            const auto& F = Guards->Fields[N];
            if (ReceiverSlot != F.Receiver) {
                Receiver(F.Receiver);
                A.mov(r9, qword_ptr(r8, Layout::Shape));
                A.test(r9, r9);
                A.jz(Miss);
                A.mov(X64::State, qword_ptr(r8, Layout::FieldCount));
                A.mov(r8, qword_ptr(r8, Layout::Fields));
                A.mov(r10, VmValue::NullTag);
                ReceiverSlot = F.Receiver;
            }
            auto Probe = [&](unsigned At) {
                A.mov(r11, reinterpret_cast<uintptr_t>(&Function.Sites.Shapes[At]));
                A.cmp(r9, qword_ptr(r11, offsetof(Codegen::ShapeSite, Shape)));
                A.jne(Miss);
            };
            if (F.WriteSite != UINT32_MAX) {
                Probe(F.WriteSite);
                A.test(byte_ptr(r11, offsetof(Codegen::ShapeSite, AcceptedTypes)), TypeBit(ValueType::Number));
                A.jz(Miss);
                A.mov(eax, dword_ptr(r11, offsetof(Codegen::ShapeSite, Index)));
            }
            if (F.ReadSite != UINT32_MAX) {
                Probe(F.ReadSite);
                if (F.WriteSite == UINT32_MAX) A.mov(eax, dword_ptr(r11, offsetof(Codegen::ShapeSite, Index)));
                else {
                    A.cmp(eax, dword_ptr(r11, offsetof(Codegen::ShapeSite, Index)));
                    A.jne(Miss);
                }
            }
            A.cmp(rax, X64::State);
            A.jae(Miss);
            A.lea(rax, ptr(r8, rax, 3));
            if (F.ReadSite != UINT32_MAX) {
                A.cmp(qword_ptr(rax), r10);
                A.jae(Miss);
            }
            A.mov(qword_ptr(rsp, N * 8), rax);
        }
    }
    const Codegen::ShapeSite* FieldCache(unsigned At) const {
        auto Binding = Info.Sites[At].FieldSource;
        return &Function.Sites.Shapes[Function.FieldBinding(Binding == UINT32_MAX ? At : Binding)];
    }
    void Field(const Instruction& I) {
        if (Fast && Fields.contains(Pc)) {
            CachedLayout = UINT32_MAX;
            LoadInvariant(r8, Fields.at(Pc));
            if (I.Code == Op::SetField && !(Info.Sites[Pc].NumericOperands & 1)) {
                A.mov(r11, reinterpret_cast<uintptr_t>(FieldCache(Pc)));
                GuardFieldValue(I.A);
            }
            AccessSlot(qword_ptr(r8), I.A, I.Code == Op::SetField);
            return;
        }
        if (Guards) {
            A.mov(r8, qword_ptr(rsp, Guards->FieldAt[Pc] * 8));
            AccessSlot(qword_ptr(r8), I.A, I.Code == Op::SetField);
            return;
        }
        auto Binding = (ScalarResume && !Fast) || !Function.FieldBindings.empty() ? UINT32_MAX : Info.Sites[Pc].FieldSource;
        ReceiverStorage(I, false, Binding == UINT32_MAX);
        A.mov(r11, reinterpret_cast<uintptr_t>(&Function.Sites.Shapes[Function.FieldBinding(Binding == UINT32_MAX ? Pc : Binding)]));
        if (Binding == UINT32_MAX) {
            A.cmp(r9, qword_ptr(r11, offsetof(Codegen::ShapeSite, Shape)));
            A.jne(Cold());
        }
        if (I.Code == Op::SetField) GuardFieldValue(I.A);
        A.mov(r9d, dword_ptr(r11, offsetof(Codegen::ShapeSite, Index)));
        AccessSlot(qword_ptr(r8, r9, 3), I.A, I.Code == Op::SetField);
    }

    void Index(const Instruction& I) {
        if (Fast && Arrays.contains(I.BC.B)) {
            CachedLayout = UINT32_MAX;
            auto Base = Arrays.at(I.BC.B);
            LoadInvariant(r8, Base);
            LoadInvariant(r11, Base + 1);
            if (Fast->Counter && Fast->Counter->Slot == I.BC.C) {
                int Offset = I.Code == Op::GetIndexOffset ? std::bit_cast<int8_t>(I.Flags) : 0;
                A.lea(r9, ptr(r14, Offset));
                A.cmp(r9, r11);
                A.jae(Cold());
                AccessSlot(qword_ptr(r8, r9, 3), I.A, I.Code == Op::SetIndex);
                return;
            }
            A.cvtsi2sd(xmm5, r11);
        } else ReceiverStorage(I, true);
        Number(I.BC.C, xmm0);
        if (I.Code == Op::GetIndexOffset && I.Flags) {
            Double(std::bit_cast<int8_t>(I.Flags), xmm1);
            A.addsd(xmm0, xmm1);
        }
        A.xorpd(xmm1, xmm1);
        A.ucomisd(xmm0, xmm1);
        A.jb(Cold()); // Negative or unordered.
        A.ucomisd(xmm5, xmm0);
        A.jbe(Cold());
        A.cvttsd2si(r9, xmm0);
        A.cvtsi2sd(xmm1, r9);
        A.ucomisd(xmm0, xmm1);
        A.jp(Cold());
        A.jne(Cold());
        AccessSlot(qword_ptr(r8, r9, 3), I.A, I.Code == Op::SetIndex);
    }

    void MethodTarget(const Instruction& I) {
        Receiver(I.BC.B);
        A.mov(r9, qword_ptr(r8, Layout::Shape));
        auto HasShape = A.new_label();
        A.test(r9, r9);
        A.jnz(HasShape);
        A.cmp(byte_ptr(r8, Layout::Indexed), 0);
        A.je(Cold());
        A.mov(r9, reinterpret_cast<uintptr_t>(Function.Sites.ArrayReceiver));
        A.bind(HasShape);
        A.mov(r11, reinterpret_cast<uintptr_t>(&Function.Sites.Methods[Pc]));
        ProbePic(sizeof(Codegen::MethodEntry));
        A.mov(rax, qword_ptr(r11, offsetof(Codegen::MethodEntry, Target)));
    }
    void ResolveMethod(const Instruction& I) {
        if (Fast && Values.contains(Pc)) LoadInvariant(rax, Values.at(Pc));
        else MethodTarget(I);
        if (I.A + 1u != I.BC.B) {
            A.mov(r9, Slot(I.BC.B));
            A.mov(Slot(I.A + 1), r9);
        }
        A.mov(Slot(I.A), rax);
    }

    // Probe entry zero first. A hit leaves R11 at the selected entry, a full miss takes the cold exit.
    void ProbePic(int Stride) {
        auto Hit = A.new_label();
        for (unsigned N = 0; N < Codegen::PicEntries; ++N) {
            A.cmp(r9, qword_ptr(r11));
            if (N + 1 == Codegen::PicEntries) A.jne(Cold());
            else {
                A.je(Hit);
                A.add(r11, Stride);
            }
        }
        A.bind(Hit);
    }

    void CheckType(const Instruction& I) {
        auto Range = Codegen::PrimitiveRange(Function.Constants[I.Bx].AsString());
        if (Range.Limit) {
            A.mov(rax, Slot(I.A));
            if (Range.First) {
                A.mov(r10, Range.First);
                A.sub(rax, r10);
            }
            A.mov(r10, Range.Limit - Range.First);
            A.cmp(rax, r10);
            A.jae(Cold());
            return;
        }
        Receiver(I.A);
        A.mov(r9, qword_ptr(r8, Layout::Shape));
        A.test(r9, r9);
        A.jz(Cold());
        A.mov(r11, reinterpret_cast<uintptr_t>(&Function.Sites.Shapes[Pc].Index));
        A.mov(eax, dword_ptr(r11));
        A.cmp(eax, -1);
        A.je(Cold());
        A.imul(rax, rax, sizeof(Codegen::LocalCastCache));
        // The sparse cast table can grow between native entries.
        A.mov(r11, reinterpret_cast<uintptr_t>(&Function.Sites.Casts));
        A.mov(r11, qword_ptr(r11));
        A.add(r11, rax);
        ProbePic(sizeof(const ObjectShape*));
    }

    void GlobalCell(Label Failure) {
        // The VM retains the address of a resolved cell. Rebinding updates
        // its contents, which the generated code still loads on every read.
        if (const auto* Cell = Function.Sites.Globals[Pc]) {
            A.mov(r9, reinterpret_cast<uintptr_t>(Cell));
            return;
        }
        A.mov(r11, reinterpret_cast<uintptr_t>(&Function.Sites.Globals[Pc]));
        A.mov(r9, qword_ptr(r11));
        A.test(r9, r9);
        A.jz(Failure);
    }
    void Global(const Instruction& I) {
        if (Fast) {
            LoadInvariant(rax, Values.at(Pc));
            A.mov(Slot(I.A), rax);
            return;
        }
        GlobalCell(Cold());
        if (I.Code == Op::SetGlobal) {
            // Native namespaces may have to (re)bind imported classes/enums.
            A.mov(r10, VmValue::NativeTag);
            A.cmp(Slot(I.A), r10);
            A.jae(Cold());
        }
        AccessSlot(qword_ptr(r9), I.A, I.Code == Op::SetGlobal);
    }

    // RAX is the boxed callable, R9 is the effective arity.
    void GuardReplayTarget(Label Invalid = {}) {
        auto Failure = Invalid.is_valid() ? Invalid : Replay ? Miss : Exits[Pc];
        // Reading through the current callable guards identity even after rebinding.
        A.mov(r10, rax);
        A.shr(r10, 48);
        A.cmp(r10d, VmValue::NativeTag >> 48);
        A.jne(Failure);
        A.mov(r10, VmValue::Payload);
        A.and_(rax, r10);
        A.mov(rax, qword_ptr(rax, offsetof(VmNativeBox, Script)));
        A.test(rax, rax);
        if (!Invalid.is_valid() && !Replay && Function.Code[Pc].Code == Op::CallMethod && Function.Code[Pc].BC.C == 1) {
            auto& Add = CallExits[Pc].ArrayAdd;
            if (!Add.is_valid()) Add = A.new_label();
            A.jz(Add);
        } else A.jz(Failure);
        A.cmp(r9d, dword_ptr(rax, offsetof(FunctionRuntime, Sites) + offsetof(Codegen::SiteView, Arity)));
        A.jne(Failure);
        A.mov(r11, qword_ptr(rax, Replay ? offsetof(FunctionRuntime, Pure) : offsetof(FunctionRuntime, Replay)));
        A.test(r11, r11);
        A.jz(Cold());
    }

    void ClearCallWindow(unsigned Base) {
        if (Function.Initialized) return;
        A.mov(r10, VmValue::NullTag);
        if (Function.RegisterCount - Base <= 64) {
            for (unsigned N = Base; N < Function.RegisterCount; ++N) A.mov(Slot(N), r10);
        } else {
            auto Loop = A.new_label();
            A.mov(r8d, Base);
            A.bind(Loop);
            A.mov(qword_ptr(Registers, r8, 3), r10);
            A.inc(r8d);
            A.cmp(r8d, Function.RegisterCount);
            A.jb(Loop);
        }
    }

    const FunctionRuntime* KnownReplayTarget(const Instruction& I) const {
        const bool Method = I.Code == Op::CallMethod;
        VmValue Hint;
        if (Method) {
            if (!Pc || Function.Code[Pc - 1].Code != Op::ResolveMethod ||
                Function.Code[Pc - 1].A != I.BC.B) return nullptr;
            for (const auto& E : Function.Sites.Methods[Pc - 1].Entries) {
                if (!E.Receiver) break;
                if (!Hint.IsNull() && E.Target.Bits != Hint.Bits) return nullptr;
                Hint = E.Target;
            }
        } else {
            const auto& Name = Info.CallName(*Function.Function->GetOwner(), Pc);
            if (Name.empty()) return nullptr;
            if (Replay && Name == Function.Body->DebugName && Function.Body->ParameterCount == I.BC.C &&
                !Function.Sites.Self.IsNull()) return &Function;
            if (!Function.Globals) return nullptr;
            auto It = Function.Globals->find(Name);
            if (It != Function.Globals->end()) Hint = It->second;
        }
        if (!Hint.IsNativeObject() || Hint.IsRaised()) return nullptr;
        auto* Callee = Hint.NativeBox()->Script;
        if (!Callee || !Callee->Rooted || Callee->Body->ParameterCount != I.BC.C + unsigned(Method) ||
            Callee->RegisterCount > Codegen::LeafRegisterLimit) return nullptr;
        return Callee;
    }

    // A rooted target may warm after its caller. Its live entry slot also
    // guards eligibility (in particular, purity for a nested call).
    void LoadKnownEntry(const FunctionRuntime& Callee) {
        const auto& Slot = Replay ? Callee.Pure : Callee.Replay;
        A.mov(r11, reinterpret_cast<uintptr_t>(&Slot));
        A.mov(r11, qword_ptr(r11));
        A.test(r11, r11);
        A.jz(Cold());
    }

    // RAX holds the live callable. A hint can select a direct entry only
    // after its boxed identity matches. Misses always precede visible effects.
    void ReplayCall(const Instruction& I, bool Resolved = false) {
        CachedLayout = UINT32_MAX;
        if (!Replay && Pc + 1 < Entries.size() && !CallExits[Pc].Script.is_valid()) CallExits[Pc].Script = A.new_label();
        const bool Method = I.Code == Op::CallMethod, Global = I.Code == Op::CallGlobal;
        const unsigned Base = Global ? I.A : I.BC.B;
        if (I.BC.C > Codegen::LeafRegisterLimit) {
            if (Resolved) A.bind(Entries[Pc]);
            A.jmp(Cold());
            return;
        }
        if (Replay && (I.Flags & Instruction::Tail)) Poll();
        auto Known = KnownReplayTarget(I);
        auto GuardTarget = A.new_label(), Done = A.new_label();
        if (Resolved) {
            if (Known) {
                // A monomorphic PIC hit has already selected a method and self.
                // A new receiver or independent resume uses the generic probe.
                A.mov(r10, Known->Sites.Self.Bits);
                A.cmp(rax, r10);
                A.jne(Entries[Pc]);
                InvokeReplay(I, Base, Known, false);
                A.jmp(Done);
            } else {
                A.xor_(r8d, r8d);
                A.mov(r9d, I.BC.C + 1);
                A.jmp(GuardTarget);
            }
            A.bind(Entries[Pc]);
        }
        if (Global) {
            GlobalCell(Cold());
            A.mov(rax, qword_ptr(r9));
        } else A.mov(rax, Slot(Base));
        A.mov(r9d, I.BC.C + unsigned(Method));
        if (Method) {
            A.mov(r10, VmValue::NullTag);
            A.cmp(rax, r10);
            A.cmove(rax, Slot(Base + 1));
            A.sete(r8b);
            A.movzx(r8d, r8b);
            A.sub(r9d, r8d);
            Known = nullptr;
        }
        A.bind(GuardTarget);
        if (Known) {
            A.mov(r10, Known->Sites.Self.Bits);
            A.cmp(rax, r10);
            A.jne(Cold());
        } else GuardReplayTarget();
        InvokeReplay(I, Base, Known, Method);
        A.bind(Done);
    }

    void InvokeReplay(const Instruction& I, unsigned Base, const FunctionRuntime* Known, bool MaybeField, bool EntryLoaded = false) {
        const bool Self = Replay && Known == &Function;
        const auto Direct = Known ? (Replay ? Known->Pure : Known->Replay) : nullptr;
        if (Known && !Self && !Direct && !EntryLoaded) LoadKnownEntry(*Known);
        constexpr int Window = X64::ShadowSpace;
        const unsigned First = Base + unsigned(I.Code != Op::CallGlobal);
        if (Self && (I.Flags & Instruction::Tail)) {
            // Arguments slide down in the same private window. Re-enter the
            // budget guard even when the interpreter cannot reuse its frame.
            for (unsigned N = 0; N < I.BC.C; ++N) {
                A.mov(rax, Slot(First + N));
                A.mov(Slot(N), rax);
            }
            A.dec(X64::State.r32());
            A.jmp(Restart);
            return;
        }

        const int Slots = Known ? Known->RegisterCount : Codegen::LeafRegisterLimit + 1;
        const int Bytes = Window + Slots * sizeof(VmValue);
        const int Alignment = CallAlignment();
        const int FrameSize = ((Bytes + 15 - Alignment) & ~15) + Alignment;
        A.push(Registers);
        A.push(X64::State);
        A.sub(rsp, FrameSize);
        const unsigned Count = I.BC.C + unsigned(I.Code == Op::CallMethod);
        for (unsigned N = 0; N < Count; ++N) {
            A.mov(rax, Slot(First + N));
            A.mov(qword_ptr(rsp, Window + 8 * N), rax);
        }
        if (MaybeField) A.lea(Registers, ptr(rsp, r8, 3, Window));
        else A.lea(Registers, ptr(rsp, Window));
        // Count nested replay calls against the same budget as the self-tail loop.
        if (Replay) A.dec(X64::State.r32());
        else A.mov(X64::State.r32(), dword_ptr(X64::State, offsetof(FeatherNativeActivation, DepthBudget)));
        LoadCollectFlag(X64::ThirdArgument);
        if (Self) A.call(Entry);
        else if (Direct) A.call(imm(reinterpret_cast<uintptr_t>(Direct)));
        else A.call(r11);
        A.add(rsp, FrameSize);
        A.pop(X64::State);
        A.pop(Registers);
        A.cmp(rax, imm(Codegen::ReplayMiss));
        A.je(Cold());
        ClearCallWindow(Base);
        if (!(I.Flags & Instruction::Discard)) A.mov(Slot(I.A), rax);
    }

    // Numeric pairs use IEEE equality. With a null or boolean operand, boxed
    // identity is sufficient even if the other operand is a heap reference.
    void Equality(unsigned Left, unsigned Right, unsigned Release) {
        CachedLayout = UINT32_MAX;
        A.mov(r8, Slot(Left));
        A.mov(r9, Slot(Right));
        auto CompareNumbers = [&] {
            A.movq(xmm0, r8);
            A.movq(xmm1, r9);
            A.ucomisd(xmm0, xmm1);
            A.sete(al);
            A.setnp(r10b);
            A.and_(al, r10b);
        };
        if (Guards) {
            if (Guards->NumericEquality[Pc]) CompareNumbers();
            else { A.cmp(r8, r9); A.sete(al); }
            return;
        }
        auto Tagged = A.new_label(), Immediate = A.new_label(), Done = A.new_label();
        A.mov(r10, VmValue::NullTag);
        A.cmp(r8, r10);
        A.jae(Tagged);
        A.cmp(r9, r10);
        A.jae(Tagged);
        CompareNumbers();
        A.jmp(Done);

        A.bind(Tagged);
        Checked(r8);
        Checked(r9);
        A.mov(r10, VmValue::NullTag);
        A.mov(r11, VmValue::ByteTag - VmValue::NullTag);
        A.mov(rax, r8);
        A.sub(rax, r10);
        A.cmp(rax, r11);
        A.jb(Immediate);
        A.mov(rax, r9);
        A.sub(rax, r10);
        A.cmp(rax, r11);
        A.jae(Cold());
        A.bind(Immediate);
        A.cmp(r8, r9);
        A.sete(al);
        // Release flagged references before either branch edge can observe the slots.
        if (Release & Instruction::ReleaseA) ReleaseReference(Left, r8);
        if (Release & Instruction::ReleaseB) ReleaseReference(Right, r9);
        A.bind(Done);
    }
    void ReleaseReference(unsigned SlotIndex, Gp Bits) {
        auto Keep = A.new_label();
        A.mov(r11, VmValue::ScriptTag);
        A.cmp(Bits, r11);
        A.jb(Keep);
        A.mov(r11, VmValue::NullTag);
        A.mov(Slot(SlotIndex), r11);
        A.bind(Keep);
    }

    void Compare(const Instruction& I, bool Branch) {
        unsigned Left = Branch ? I.A : I.BC.B, Right = Branch ? I.BC.B : I.BC.C;
        if (I.Code == Op::Equal || I.Code == Op::NotEqual ||
            I.Code == Op::BranchEqual || I.Code == Op::BranchNotEqual) {
            Equality(Left, Right, Branch ? I.Flags : 0);
            if (I.Code == Op::NotEqual || I.Code == Op::BranchNotEqual) A.xor_(al, 1);
        } else {
            Number(Left, xmm0);
            if (I.Code == Op::BranchLessConst) Double(Function.Constants[I.BC.B].NumericValue(), xmm1);
            else Number(Right, xmm1);
            A.ucomisd(xmm1, xmm0);
            if (I.Code == Op::LessEqual) A.setae(al);
            else A.seta(al);
        }
        if (Branch) {
            A.test(al, al);
            if (I.Flags & Instruction::Invert) A.jz(Target());
            else A.jnz(Target());
        } else {
            A.movzx(eax, al);
            A.mov(r10, VmValue::BoolTag);
            A.or_(rax, r10);
            A.mov(Slot(I.A), rax);
        }
    }

    void Arithmetic(const Instruction& I) {
        Number(I.BC.B, xmm0);
        if (Info.Sites[Pc].ConstantOperand) Double(Function.Constants[I.BC.C].NumericValue(), xmm1);
        else Number(I.BC.C, xmm1);
        switch (I.Code) {
        case Op::Add: case Op::AddConst: A.addsd(xmm0, xmm1); break;
        case Op::Sub: case Op::SubConst: A.subsd(xmm0, xmm1); break;
        case Op::Mul: case Op::MulConst: A.mulsd(xmm0, xmm1); break;
        default:
            A.xorpd(xmm2, xmm2);
            A.ucomisd(xmm1, xmm2);
            A.je(Cold());
            A.divsd(xmm0, xmm1);
        }
        StoreNumber(I.A);
    }
    void IncrementBranch(const Instruction& I) {
        Number(I.A, xmm0);
        if (!Active && !Guards) {
            A.ucomisd(xmm0, xmm0);
            A.jp(Cold());
        }
        Double(1, xmm1);
        Double(Function.Constants[I.BC.B].NumericValue(), xmm2);
        // A self-backedge has no intervening observer or bytecode operation.
        // Keep the induction variable in XMM0 until fallthrough or a GC poll.
        if (Info.Sites[Pc].Target == Pc) {
            auto Loop = A.new_label(), Done = A.new_label();
            LoadCollectFlag(r11);
            A.bind(Loop);
            A.addsd(xmm0, xmm1);
            A.ucomisd(xmm2, xmm0);
            A.jbe(Done);
            A.cmp(byte_ptr(r11), 0);
            A.je(Loop);
            WriteDouble(I.A, xmm0);
            A.jmp(Cold());
            A.bind(Done);
            WriteDouble(I.A, xmm0);
        } else {
            A.addsd(xmm0, xmm1);
            WriteDouble(I.A, xmm0);
            A.ucomisd(xmm2, xmm0);
            A.ja(Target());
        }
    }

    void NumericBinary(const Instruction& I) {
        auto Slow = A.new_label(), Done = A.new_label();
        if (I.Code != Op::Mod) {
            auto Convert = [&](unsigned N, Gp Out) {
                A.movq(xmm0, Slot(N));
                A.cvttsd2si(Out, xmm0);
                // Boxed tags are NaNs. The indefinite result also covers infinity and overflow.
                A.cmp(Out, INT32_MIN);
                A.je(Slow);
                A.cvtsi2sd(xmm1, Out);
                A.ucomisd(xmm0, xmm1);
                A.jne(Slow);
            };
            Convert(I.BC.B, eax);
            Convert(I.BC.C, r10d);
            switch (I.Code) {
            case Op::BitAnd: A.and_(eax, r10d); break;
            case Op::BitOr: A.or_(eax, r10d); break;
            case Op::BitXor: A.xor_(eax, r10d); break;
            default:
                A.mov(r11, rcx); // RCX holds the VM window on Windows.
                A.mov(ecx, r10d);
                if (I.Code == Op::ShiftLeft) A.shl(eax, cl);
                else A.sar(eax, cl);
                A.mov(rcx, r11);
                break;
            }
            A.cvtsi2sd(xmm0, eax);
            A.movq(rax, xmm0);
            A.jmp(Done);
        }
        A.bind(Slow);
        // The two saved arguments and the optional layout pair preserve alignment.
        const bool SaveLayout = CachedLayout != UINT32_MAX;
        const int Bytes = X64::ShadowSpace + CallAlignment() + (SaveLayout ? 16 : 0);
        A.push(Registers);
        A.push(X64::State);
        if (Bytes) A.sub(rsp, Bytes);
        if (SaveLayout) {
            A.mov(qword_ptr(rsp, X64::ShadowSpace), r8);
            A.movq(qword_ptr(rsp, X64::ShadowSpace + 8), xmm5);
        }
        A.mov(X64::State, Slot(I.BC.C));
        A.mov(Registers, Slot(I.BC.B));
        A.mov(X64::ThirdArgument.r32(), static_cast<unsigned>(I.Code));
        A.call(imm(reinterpret_cast<uintptr_t>(FeatherGetRuntimeAbi()->NumericBinary)));
        if (SaveLayout) {
            A.mov(r8, qword_ptr(rsp, X64::ShadowSpace));
            A.movq(xmm5, qword_ptr(rsp, X64::ShadowSpace + 8));
        }
        if (Bytes) A.add(rsp, Bytes);
        A.pop(X64::State);
        A.pop(Registers);
        A.cmp(rax, -1);
        A.je(Cold());
        A.bind(Done);
        A.mov(Slot(I.A), rax);
    }
    void EmitInstruction(const Instruction& I) {
        switch (I.Code) {
        case Op::Move:
            if (Active || (Fast && Info.Sites[Pc].NumericMove)) {
                Number(I.BC.B, xmm0);
                WriteDouble(I.A, xmm0);
                break;
            }
            A.mov(rax, Slot(I.BC.B));
            Checked(rax);
            A.mov(Slot(I.A), rax);
            break;
        case Op::LoadNull: case Op::LoadConst: case Op::LoadBool: {
            auto Value = I.Code == Op::LoadConst ? Function.Constants[I.Bx] :
                I.Code == Op::LoadBool ? VmValue::FromBool(I.BC.B != 0) : VmValue::Null();
            A.mov(rax, Value.Bits);
            A.mov(Slot(I.A), rax);
            break;
        }
        case Op::Clear:
            if (I.BC.B - I.A >= Codegen::LeafRegisterLimit) { A.jmp(Cold()); break; }
            A.mov(rax, VmValue::NullTag);
            for (unsigned N = I.A; N <= I.BC.B; ++N) A.mov(Slot(N), rax);
            break;
        case Op::Add: case Op::Sub: case Op::Mul: case Op::Div:
        case Op::AddConst: case Op::SubConst: case Op::MulConst:
            Arithmetic(I);
            break;
        case Op::Mod: case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::ShiftLeft: case Op::ShiftRight:
            NumericBinary(I);
            break;
        case Op::Negate:
            Number(I.BC.B, xmm0);
            A.movq(rax, xmm0);
            if (Guards) {
                A.btc(rax, 63);
                A.movq(xmm0, rax);
                StoreNumber(I.A);
                break;
            }
            A.ucomisd(xmm0, xmm0);
            A.jp(Cold());
            A.btc(rax, 63);
            A.mov(Slot(I.A), rax);
            break;
        case Op::Equal: case Op::NotEqual: case Op::Less: case Op::LessEqual:
            Compare(I, false);
            break;
        case Op::BranchLess: case Op::BranchLessConst: case Op::BranchEqual: case Op::BranchNotEqual:
            Compare(I, true);
            break;
        case Op::IncrementBranchLessConst: IncrementBranch(I); break;
        case Op::Jump: A.jmp(Target()); break;
        case Op::JumpIfTrue: case Op::JumpIfFalse:
            A.mov(rax, Slot(I.A));
            if (Guards) {
                // The proven scalar domain has exactly four false encodings: null, false and the two signed zeros.
                A.mov(r10, VmValue::NullTag);
                A.cmp(rax, r10);
                A.setne(r9b);
                A.mov(r10, VmValue::BoolTag);
                A.cmp(rax, r10);
                A.setne(r10b);
                A.and_(r9b, r10b);
                A.add(rax, rax);
                A.setne(al);
                A.test(al, r9b);
                if (I.Code == Op::JumpIfTrue) A.jnz(Target());
                else A.jz(Target());
                break;
            }
            A.mov(r10, VmValue::BoolTag);
            A.xor_(rax, r10);
            A.cmp(rax, 1);
            A.ja(Cold());
            if (I.Code == Op::JumpIfTrue) A.je(Target());
            else A.jne(Target());
            break;
        case Op::MinAssign: {
            Number(I.A, xmm0);
            Number(I.BC.B, xmm1);
            auto Skip = A.new_label();
            A.ucomisd(xmm0, xmm1);
            A.jbe(Skip);
            A.movq(Slot(I.A), xmm1);
            A.bind(Skip);
            break;
        }
        case Op::Return: case Op::ReturnNull:
            if (!Replay) A.mov(eax, Pc);
            else if (I.Code == Op::Return) {
                A.mov(rax, Slot(I.A));
                Checked(rax);
            } else A.mov(rax, VmValue::NullTag);
            Return();
            break;
        case Op::ResolveMethod:
            ResolveMethod(I);
            if (!Fast && Pc + 1 < Entries.size() && !Info.Sites[Pc + 1].Leader &&
                Function.Code[Pc + 1].Code == Op::CallMethod && Function.Code[Pc + 1].BC.B == I.A) {
                // The method IC hit left a non-null callable in RAX. Its pair
                // is already materialized, so a miss resumes at the call PC.
                ++Pc;
                ReplayCall(Function.Code[Pc], true);
            }
            break;
        case Op::Call: case Op::CallGlobal: case Op::CallMethod: ReplayCall(I); break;
        case Op::CheckType: if (!Guards) CheckType(I); break;
        case Op::GetField: case Op::SetField: Field(I); break;
        case Op::GetGlobal: case Op::SetGlobal: Global(I); break;
        case Op::GetIndex: case Op::GetIndexOffset: case Op::SetIndex: Index(I); break;
        case Op::MakeClosure: // Allocate and register the GC object at the VM safepoint.
        default: A.jmp(Cold()); break;
        }
    }
};

struct X64Function final : NativeFunction {
    explicit X64Function(JitRuntime& Runtime) : Runtime(Runtime) {}
    ~X64Function() override { if (Base) Runtime.release(Base); }
    JitRuntime& Runtime;
    uint8_t* Base = nullptr;
};

class X64Backend final : public Backend {
public:
    std::unique_ptr<NativeFunction> Compile(const FunctionRuntime& Function, const bool* CollectionPending, size_t Budget) override {
        const auto Plan = Function.BindNativeSites();
        CodeHolder Code;
        if (Code.init(Runtime.environment()) != Error::kOk) return {};
        EmitErrors Errors;
        Code.set_error_handler(&Errors);
        Codegen::Analysis Info(*Function.Body, *Function.Function->GetOwner());
        Emitter Generate(Code, Function, Info, CollectionPending);
        Generate.Emit();
        Label Replay;
        if (Plan.Kind != Codegen::ReplayKind::None) {
            Emitter Private(Code, Function, Info, CollectionPending);
            Private.Emit(&Plan);
            Replay = Private.Entry;
        }
        if (Errors.Failed || Code.code_size() > Budget) return {};
        auto Result = std::make_unique<X64Function>(Runtime);
        Result->Entries.reserve(Generate.Entries.size());
        if (Runtime.add(&Result->Base, &Code) != Error::kOk) return {};
        if (Replay.is_valid())
            Result->Replay = reinterpret_cast<ReplayEntry>(Result->Base + Code.label_offset_from_base(Replay));
        Result->Pure = Plan.Kind == Codegen::ReplayKind::Pure;
        Result->Bytes = Code.code_size();
        for (auto Entry : Generate.Entries)
            Result->Entries.push_back(reinterpret_cast<NativeEntry>(Result->Base + Code.label_offset_from_base(Entry)));
        return Result;
    }
private:
    static constexpr JitAllocator::CreateParams Allocation{JitAllocatorOptions::kUseDualMapping};
    JitRuntime Runtime{&Allocation};
};
}

std::unique_ptr<Backend> CreateX64Backend() { return std::make_unique<X64Backend>(); }
}
