#include "../Backend.hpp"
#include "../../Codegen/RuntimeAbi.hpp"
#include "CallingConvention.hpp"
#include "../../Codegen/Analysis.hpp"
#include "../../Codegen/BoxedType.hpp"
#include <asmjit/core/jit_runtime.h>
#include <bit>

#include "../../Codegen/ObjectLayout.hpp"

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

    void Emit(bool Private = false) {
        Replay = Private;
        if (Replay) {
            Entry = A.new_label();
            Miss = A.new_label();
            A.bind(Entry);
            SavesFlag = Info.HasCalls || std::ranges::any_of(Info.Sites, &Codegen::InstructionInfo::LoopHeader);
            if (SavesFlag) {
                A.push(rbx);
                A.mov(rbx, X64::ThirdArgument);
            }
            Restart = A.new_label();
            A.bind(Restart);
            A.test(X64::State.r32(), X64::State.r32());
            A.jz(Miss);
            if (!Function.Initialized) {
                A.mov(rax, VmValue::NullTag);
                for (unsigned N = Function.Body->ParameterCount; N < Function.RegisterCount; ++N)
                    A.mov(Slot(N), rax);
            }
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
            if (Region != Info.NumericRegions.end() && Region->Begin == Pc) {
                EmitNumericRegion(*Region++);
                continue;
            }
            if (Info.Sites[Pc].LoopHeader) Poll();
            EmitInstruction(Function.Code[Pc]);
        }
        if (Replay) {
            A.bind(Miss);
            A.mov(rax, Codegen::ReplayMiss);
            Return();
            return;
        }
        // Interior resumes enter a checked suffix. These entries share tails
        // and join the main stream as soon as no prefix proof is needed.
        ScalarResume = true;
        Transfer = A.new_label();
        auto Resume = Entries;
        for (Pc = 0; Pc < Entries.size(); ++Pc)
            if (Info.Sites[Pc].NeedsPrefix) Resume[Pc] = A.new_label();
        for (Pc = 0; Pc < Entries.size(); ++Pc) {
            if (!Info.Sites[Pc].NeedsPrefix) continue;
            A.bind(Resume[Pc]);
            EmitInstruction(Function.Code[Pc]);
            if (Pc + 1 < Entries.size() && !Info.Sites[Pc + 1].NeedsPrefix) A.jmp(Entries[Pc + 1]);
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
            const auto Operation = Codegen::SiteOperation(I.Code);
            auto Miss = A.new_label();
            if (Operation != FeatherSiteCount && Pc + 1 < Entries.size()) {
                auto String = [&](unsigned N) {
                    A.mov(rax, Slot(N));
                    A.shr(rax, 48);
                    A.cmp(eax, VmValue::StringTag >> 48);
                    A.jne(Miss);
                };
                if (Operation == FeatherConcat) String(I.BC.B);
                if (Operation != FeatherNewInstance) String(I.BC.C);
                InvokeSite(Operation, Resume);
            }
            A.bind(Miss);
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
    bool SavesFlag = false;
    Label Miss, Restart;
    void Return() {
        if (SavesFlag) A.pop(rbx);
        A.ret();
    }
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
    Label Cold() {
        if (Replay) return Miss;
        if (!Active) return CallExits[Pc].Script.is_valid() ? CallExits[Pc].Script : Exits[Pc];
        if (Bailouts.empty() || Bailouts.back().first != Pc)
            Bailouts.emplace_back(Pc, A.new_label());
        return Bailouts.back().second;
    }
    const Label& Target() const { return Active ? RegionTarget : Entries[Info.Sites[Pc].Target]; }
    static Mem Slot(unsigned N) { return qword_ptr(Registers, static_cast<int>(N * sizeof(VmValue))); }
    void Poll() {
        LoadCollectFlag(r11);
        A.cmp(byte_ptr(r11), 0);
        A.jne(Cold());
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
            A.jmp(Entries[TargetPc]);
        }
        for (auto [FaultPc, Exit] : Bailouts) {
            A.bind(Exit);
            Spill();
            A.jmp(Exits[FaultPc]);
        }
        Active = nullptr;
        Pc = Region.End - 1;
    }
    void Number(unsigned N, Vec X) {
        if (Active) {
            auto Source = Resident(N);
            if (Source.is_valid()) A.movapd(X, Source);
            else A.movq(X, Slot(N));
            return;
        }
        A.mov(rax, Slot(N));
        if (ScalarResume || !Info.Sites[Pc].KnownNumber(Function.Code[Pc], N)) {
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
    void AccessSlot(Mem Address, unsigned N, bool Set) {
        A.mov(rax, Set ? Slot(N) : Address);
        Checked(rax);
        A.mov(Set ? Address : Slot(N), rax);
    }

    // R8 holds the storage base until a different receiver, equality probe
    // or call needs it. An evicted layout can be reconstructed from the
    // register without repeating tag checks on the proven path.
    void ReceiverStorage(const Instruction& I, bool Array, bool NeedShape = true) {
        const auto& Fact = Info.Sites[Pc];
        bool Proven = !ScalarResume && Fact.LayoutSource != UINT32_MAX;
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
        if (Proven || (!ScalarResume && Fact.KeepLayout)) {
            if (!Array) A.movq(xmm5, r9);
            CachedLayout = Proven ? Fact.LayoutSource : Pc;
        }
    }
    void GuardFieldValue(unsigned N) {
        auto Mask = byte_ptr(r11, offsetof(Codegen::ShapeSite, AcceptedTypes));
        if (!ScalarResume && (Info.Sites[Pc].NumericOperands & 1)) {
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
    void Field(const Instruction& I) {
        auto Binding = ScalarResume ? UINT32_MAX : Info.Sites[Pc].FieldSource;
        ReceiverStorage(I, false, Binding == UINT32_MAX);
        A.mov(r11, reinterpret_cast<uintptr_t>(&Function.Sites.Shapes[Binding == UINT32_MAX ? Pc : Binding]));
        if (Binding == UINT32_MAX) {
            A.cmp(r9, qword_ptr(r11, offsetof(Codegen::ShapeSite, Shape)));
            A.jne(Cold());
        }
        if (I.Code == Op::SetField) GuardFieldValue(I.A);
        A.mov(r9d, dword_ptr(r11, offsetof(Codegen::ShapeSite, Index)));
        AccessSlot(qword_ptr(r8, r9, 3), I.A, I.Code == Op::SetField);
    }

    void Index(const Instruction& I) {
        ReceiverStorage(I, true);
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

    void ResolveMethod(const Instruction& I) {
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
        if (I.A + 1u != I.BC.B) {
            A.mov(rax, Slot(I.BC.B));
            A.mov(Slot(I.A + 1), rax);
        }
        A.mov(rax, qword_ptr(r11, offsetof(Codegen::MethodEntry, Target)));
        A.mov(Slot(I.A), rax);
    }

    // R9 is a non-null key. On a hit R11 points at the matching entry.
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
    void GuardReplayTarget() {
        // Reading through the current callable guards identity even after rebinding.
        A.mov(r10, rax);
        A.shr(r10, 48);
        A.cmp(r10d, VmValue::NativeTag >> 48);
        A.jne(Replay ? Miss : Exits[Pc]);
        A.mov(r10, VmValue::Payload);
        A.and_(rax, r10);
        A.mov(rax, qword_ptr(rax, offsetof(VmNativeBox, Script)));
        A.test(rax, rax);
        if (!Replay && Function.Code[Pc].Code == Op::CallMethod && Function.Code[Pc].BC.C == 1) {
            auto& Add = CallExits[Pc].ArrayAdd;
            if (!Add.is_valid()) Add = A.new_label();
            A.jz(Add);
        } else A.jz(Replay ? Miss : Exits[Pc]);
        A.cmp(r9d, dword_ptr(rax, offsetof(FunctionRuntime, Sites) + offsetof(Codegen::SiteView, Arity)));
        A.jne(Replay ? Miss : Exits[Pc]);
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

    void InvokeReplay(const Instruction& I, unsigned Base, const FunctionRuntime* Known, bool MaybeField) {
        const bool Self = Replay && Known == &Function;
        const auto Direct = Known ? (Replay ? Known->Pure : Known->Replay) : nullptr;
        if (Known && !Self && !Direct) LoadKnownEntry(*Known);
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
        const int Alignment = SavesFlag ? 0 : 8;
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
        auto Tagged = A.new_label(), Immediate = A.new_label(), Done = A.new_label();
        A.mov(r8, Slot(Left));
        A.mov(r9, Slot(Right));
        A.mov(r10, VmValue::NullTag);
        A.cmp(r8, r10);
        A.jae(Tagged);
        A.cmp(r9, r10);
        A.jae(Tagged);
        A.movq(xmm0, r8);
        A.movq(xmm1, r9);
        A.ucomisd(xmm0, xmm1);
        A.sete(al);
        A.setnp(r10b);
        A.and_(al, r10b);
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
        if (!Active) {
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

    void EmitInstruction(const Instruction& I) {
        switch (I.Code) {
        case Op::Move:
            if (Active) {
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
        case Op::Negate:
            Number(I.BC.B, xmm0);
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
            if (Pc + 1 < Entries.size() && !Info.Sites[Pc + 1].Leader &&
                Function.Code[Pc + 1].Code == Op::CallMethod && Function.Code[Pc + 1].BC.B == I.A) {
                // The method IC hit left a non-null callable in RAX. Its pair
                // is already materialized, so a miss resumes at the call PC.
                ++Pc;
                ReplayCall(Function.Code[Pc], true);
            }
            break;
        case Op::Call: case Op::CallGlobal: case Op::CallMethod: ReplayCall(I); break;
        case Op::CheckType: CheckType(I); break;
        case Op::GetField: case Op::SetField: Field(I); break;
        case Op::GetGlobal: case Op::SetGlobal: Global(I); break;
        case Op::GetIndex: case Op::GetIndexOffset: case Op::SetIndex: Index(I); break;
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
        Function.BindNativeSites();
        CodeHolder Code;
        if (Code.init(Runtime.environment()) != Error::kOk) return {};
        EmitErrors Errors;
        Code.set_error_handler(&Errors);
        Codegen::Analysis Info(*Function.Body, *Function.Function->GetOwner());
        Emitter Generate(Code, Function, Info, CollectionPending);
        Generate.Emit();
        const auto Kind = Function.Rooted ? Codegen::ClassifyReplay(*Function.Body, *Function.Function->GetOwner())
                                          : Codegen::ReplayKind::None;
        Label Replay;
        if (Kind != Codegen::ReplayKind::None) {
            Emitter Private(Code, Function, Info, CollectionPending);
            Private.Emit(true);
            Replay = Private.Entry;
        }
        if (Errors.Failed || Code.code_size() > Budget) return {};
        auto Result = std::make_unique<X64Function>(Runtime);
        Result->Entries.reserve(Generate.Entries.size());
        if (Runtime.add(&Result->Base, &Code) != Error::kOk) return {};
        if (Replay.is_valid())
            Result->Replay = reinterpret_cast<ReplayEntry>(Result->Base + Code.label_offset_from_base(Replay));
        Result->Pure = Kind == Codegen::ReplayKind::Pure;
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
