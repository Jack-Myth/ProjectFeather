#include "LlvmEmitter.h"
#include "Format.h"
#include "../Codegen/Analysis.h"
#include "../Codegen/Sites.h"
#include "../Codegen/BoxedType.hpp"
#include "Linker.h"
#include <bit>
#include <map>
#include <llvm/IR/Constants.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Target/TargetMachine.h>

namespace Feather::Aot {
namespace {
using IR = llvm::IRBuilder<>;
using V = llvm::Value;
using Block = llvm::BasicBlock;
using C = llvm::Constant;
constexpr auto Internal = llvm::GlobalValue::InternalLinkage;

llvm::FunctionType* ReplaySignature(IR& B) {
    auto P = B.getPtrTy();
    return llvm::FunctionType::get(B.getInt64Ty(), {P, P, P, P, B.getInt32Ty()}, false);
}

struct NativeBody {
    const CompiledProgram& Unit;
    const FunctionPrototype& Body;
    llvm::Function* Entry;
    llvm::Function* Replay;
    Codegen::ReplayPlan Plan;
    uint32_t BindingIndex;
};

using ReplayFunctions = std::unordered_map<std::string, std::vector<const NativeBody*>>;

class FunctionEmitter {
public:
    FunctionEmitter(const NativeBody& F, const ReplayFunctions& Functions, const Codegen::Analysis& Info, bool Private)
        : F(F), Functions(Functions), Replay(Private), Entry(Private ? F.Replay : F.Entry),
          Info(Info), B(Entry->getContext()) {}
    void Emit() {
        if (!Replay && (Info.HasCalls || Info.HasSiteOperations)) EmitFrameDriver();
        // Keep loop regions fetch-aligned as cold write-barrier blocks change the size of neighboring functions.
        if (!Info.Loops.empty()) Entry->setAlignment(llvm::Align(32));
        // The driver owns relocation and host calls. A native region borrows
        // a disjoint window (the argument buffer for private replay).
        Entry->addParamAttr(1, llvm::Attribute::NoAlias);
        Entry->addParamAttr(1, llvm::Attribute::ReadOnly);
        Entry->addParamAttr(2, llvm::Attribute::NoAlias);
        if (!Replay) {
            Entry->addParamAttr(5, llvm::Attribute::NoAlias);
            Entry->addParamAttr(5, llvm::Attribute::ReadOnly);
        }
        llvm::MDBuilder MD(B.getContext());
        // TBAA distinguishes layout and site loads from stores to boxed value cells.
        auto Root = MD.createTBAARoot("Feather native storage");
        auto Tag = [&](llvm::MDNode* Type) {
            return MD.createTBAAStructTagNode(Type, Type, 0);
        };
        MetadataTag = Tag(MD.createTBAAScalarTypeNode("layout and site metadata", Root));
        auto Cells = MD.createTBAAScalarTypeNode("boxed value cells", Root);
        ValueTag = Tag(Cells);
        // Distinct names occupy distinct slots on a guarded shape. Equal names can alias across any two arguments.
        if (Guarded()) for (const auto& Field : F.Plan.Fields)
            FieldTags.push_back(Tag(MD.createTBAAScalarTypeNode(F.Unit.Program->Constants[Field.Name].Text, Cells)));
        Layouts.resize(Info.Sites.size());
        auto Start = NewBlock();
        B.SetInsertPoint(Start);
        // Private scalar locations give mem2reg a single definition chain per slot.
        // Every entry PC imports the current VM window. Double-typed allocas
        // preserve all boxed bits through bitcasts and give loop PHIs an FP type.
        Locals.resize(F.Body.MaxRegisters);
        for (size_t N = 0; N < Info.Sites.size(); ++N) Blocks.push_back(NewBlock());
        llvm::SwitchInst* Switch = nullptr;
        if (Replay) {
            if (Guarded() || (!Info.HasCalls && F.Body.Code.size() <= 32)) Entry->addFnAttr(llvm::Attribute::AlwaysInline);
            for (unsigned N = 0; N < Locals.size(); ++N) {
                Locals[N] = B.CreateAlloca(B.getDoubleTy());
                V* Initial = B.getInt64(VmValue::NullTag);
                if (N < F.Body.ParameterCount) Initial = B.CreateLoad(B.getInt64Ty(), Address(Window(), N));
                Write(N, Initial);
            }
            Guard(B.CreateIsNotNull(Budget()));
            if (Guarded()) GuardMutator();
            B.CreateBr(Blocks.front());
        } else {
            for (auto N : Info.HotRegisters) {
                Locals[N] = B.CreateAlloca(B.getDoubleTy());
                Write(N, B.CreateLoad(B.getInt64Ty(), Address(Window(), N)));
            }
            auto Invalid = NewBlock();
            llvm::IRBuilder<>(Invalid).CreateUnreachable();
            Switch = B.CreateSwitch(Entry->getArg(6), Invalid, static_cast<unsigned>(Info.Sites.size()));
        }
        auto Standard = Blocks;
        std::vector<std::pair<const Codegen::NaturalLoop*, Block*>> Versions;
        std::map<unsigned, Block*> BranchEntries;
        for (const auto& Loop : Info.Loops) {
            if (Replay && !Loop.Calls.empty()) continue;
            if (!std::ranges::all_of(Loop.Calls, [&](unsigned At) {
                return Functions.contains(Info.CallName(*F.Unit.Program, At));
            })) continue;
            auto Preheader = Blocks[Loop.Header];
            if (Loop.BottomTest) {
                Preheader = NewBlock();
                BranchEntries[Loop.Header - 1] = Preheader;
            } else Standard[Loop.Header] = NewBlock();
            BranchEntries[Loop.Latch] = Standard[Loop.Header];
            Versions.emplace_back(&Loop, Preheader);
        }
        auto CheckedTarget = [&](unsigned At) {
            return BranchEntries.contains(At) ? BranchEntries.at(At) : Blocks[Info.Sites[At].Target];
        };
        std::vector<Block*> Resumes(Blocks.size());
        auto Region = Info.NumericRegions.begin();
        for (Pc = 0; Pc < Blocks.size(); ++Pc) {
            B.SetInsertPoint(Standard[Pc]);
            Cold = nullptr;
            if (Region != Info.NumericRegions.end() && Pc == Region->End) ++Region;
            const bool Inside = !Guarded() && Region != Info.NumericRegions.end() && Region->Begin <= Pc;
            // Direct resumes lack both prefix proofs and numeric-region entry guards.
            if (Switch) {
                if (Info.Sites[Pc].NeedsPrefix || (Inside && Pc != Region->Begin)) Resumes[Pc] = NewBlock();
                Switch->addCase(B.getInt32(Pc), Resumes[Pc] ? Resumes[Pc] : Standard[Pc]);
            }
            Active = nullptr;
            if (Inside && Pc == Region->Begin) {
                for (auto N : Region->Inputs)
                    Guard(B.CreateICmpULT(Read(N), B.getInt64(VmValue::NullTag)));
                LoopBody = NewBlock();
                B.CreateBr(LoopBody);
                B.SetInsertPoint(LoopBody);
                Cold = nullptr; // The body may carry raw NaNs on its back-edge.
            }
            if (Inside) Active = &*Region;
            if (!Guarded() && Info.Sites[Pc].LoopHeader) {
                auto Poll = B.CreateLoad(B.getInt8Ty(), CollectFlag(), true);
                auto Suspend = NewBlock();
                Guard(B.CreateICmpEQ(Poll, B.getInt8(0)), Suspend);
                IR::InsertPointGuard Restore(B);
                B.SetInsertPoint(Suspend);
                if (Replay) ReturnPc(); else Publish(Pc);
            }
            BranchTarget = nullptr;
            if (Info.Sites[Pc].Target != UINT32_MAX)
                BranchTarget = Active && Info.Sites[Pc].Target == Active->Begin ? LoopBody : CheckedTarget(Pc);
            EmitSite(F.Body.Code[Pc]);
            if (!B.GetInsertBlock()->getTerminator()) {
                if (Active && Pc + 1 == Active->End) BoxResidents();
                if (Pc + 1 < Blocks.size()) B.CreateBr(Blocks[Pc+1]);
                else B.CreateUnreachable();
            }
        }
        // Independently resumed PCs have no dominating receiver or tag proof.
        // Share their checked suffixes and rejoin the hot path at the first
        // independent instruction.
        ScalarResume = true;
        Active = nullptr;
        for (Pc = 0; Pc < Resumes.size(); ++Pc) {
            if (!Resumes[Pc]) continue;
            B.SetInsertPoint(Resumes[Pc]);
            Cold = nullptr;
            if (Info.Sites[Pc].Target != UINT32_MAX) BranchTarget = CheckedTarget(Pc);
            EmitSite(F.Body.Code[Pc]);
            if (!B.GetInsertBlock()->getTerminator()) {
                const auto Next = Pc + 1;
                B.CreateBr(Resumes[Next] ? Resumes[Next] : Blocks[Next]);
            }
        }
        for (auto [Loop, Preheader] : Versions) EmitLoop(*Loop, Preheader, Standard, Resumes);
        for (auto [At, Path] : StringPaths) {
            Pc = At;
            B.SetInsertPoint(Path);
            EmitString(Resumes[At + 1] ? Resumes[At + 1] : Standard[At + 1]);
        }
        if (!Replay && (Info.HasCalls || Info.HasSiteOperations) && !Entry->hasFnAttribute(llvm::Attribute::NoInline))
            Entry->addFnAttr(llvm::Attribute::AlwaysInline);
    }
private:
    const NativeBody& F;
    const ReplayFunctions& Functions;
    bool Replay;
    bool Guarded() const { return Replay && F.Plan.Kind == Codegen::ReplayKind::GuardedMutator; }
    std::vector<V*> GuardedSlots;
    std::vector<llvm::MDNode*> FieldTags;
    llvm::MDNode* FieldTag() const { return Guarded() ? FieldTags[F.Plan.FieldAt[Pc]] : ValueTag; }
    bool ScalarResume = false;
    llvm::Function* Entry;
    V* Outgoing = nullptr;
    V* Abi() const { return Entry->getArg(0); }
    V* Sites() const { return Entry->getArg(1); }
    V* Window() const { return Entry->getArg(2); }
    V* CollectFlag() const { return Entry->getArg(3); }
    V* Budget() const { return Entry->getArg(4); }
    const Codegen::Analysis& Info;
    IR B;
    std::vector<Block*> Blocks;
    std::map<uint32_t, Block*> StringPaths;
    std::vector<V*> Locals;
    struct Storage { V* Data; V* Key; }; // Field base and shape, or array base and count.
    std::vector<Storage> Layouts;
    llvm::MDNode *MetadataTag = nullptr, *ValueTag = nullptr;
    const Codegen::NumericRegion* Active = nullptr;
    const Codegen::NaturalLoop* Fast = nullptr;
    V *Counter = nullptr, *Step = nullptr;
    std::map<unsigned, Storage> Arrays;
    std::map<unsigned, V*> Fields, Values, BoundCalls;
    std::vector<Block*> FastBlocks;
    Block* LoopSuspend = nullptr;
    Block* LoopBody = nullptr;
    Block* BranchTarget = nullptr;
    Block* Cold = nullptr;
    uint32_t Pc = 0;
    Block* NewBlock() { return Block::Create(B.getContext(), {}, Entry); }
    Block* Exit() {
        if (!Cold) {
            Cold = NewBlock();
            IR::InsertPointGuard Restore(B);
            B.SetInsertPoint(Cold);
            ReturnPc();
        }
        return Cold;
    }
    // Equal publication masks share one cold epilogue; mem2reg supplies
    // incoming scalar values and only the returned PC needs an explicit PHI.
    std::map<uint32_t, llvm::PHINode*> Publications;
    void Publish(uint32_t ExitCode) {
        BoxResidents();
        auto Mask = Info.Sites[Pc].DirtyIn;
        if (!Mask) { B.CreateRet(B.getInt32(ExitCode)); return; }
        auto& Site = Publications[Mask];
        if (!Site) {
            IR::InsertPointGuard Restore(B);
            B.SetInsertPoint(NewBlock());
            Site = B.CreatePHI(B.getInt32Ty(), 2);
            while (Mask) {
                auto N = Info.HotRegisters[std::countr_zero(Mask)];
                B.CreateStore(Read(N), Address(Window(), N));
                Mask &= Mask - 1;
            }
            B.CreateRet(Site);
        }
        Site->addIncoming(B.getInt32(ExitCode), B.GetInsertBlock());
        B.CreateBr(Site->getParent());
    }
    void ReturnPc() {
        if (Replay) { B.CreateRet(B.getInt64(Codegen::ReplayMiss)); return; }
        const auto& I = F.Body.Code[Pc];
        if (I.Code == Op::NewInstance) { RequestSite(FeatherNewInstance); return; }
        auto Operation = Codegen::StringOperation(I.Code);
        if (Operation != FeatherStringCount && Pc + 1 < Blocks.size()) {
            Block* Target;
            if (Info.Sites[Pc].TryStringLeaf) {
                auto& Path = StringPaths[Pc];
                if (!Path) Path = NewBlock();
                Target = MaterializedEdge(Path);
            } else Target = SiteBlock(FeatherStringSlow);
            auto Other = NewBlock();
            auto Match = B.CreateICmpEQ(B.CreateLShr(Read(I.BC.C), 48), B.getInt64(VmValue::StringTag >> 48));
            B.CreateCondBr(Match, Target, Other);
            B.SetInsertPoint(Other);
        }
        Publish(Pc);
    }
    void EmitString(Block* Next) {
        const auto& I = F.Body.Code[Pc];
        auto Operation = Codegen::StringOperation(I.Code);
        auto P = B.getPtrTy();
        auto U64 = B.getInt64Ty();
        auto Helper = LoadAt(Abi(), offsetof(FeatherRuntimeAbi, Strings) + Operation * sizeof(FeatherStringHelper), P);
        auto Type = llvm::FunctionType::get(U64, {P, U64, U64, U64}, false);
        auto Hit = B.CreateCall(Type, Helper, {Entry->getArg(8), Read(I.BC.B), Read(I.BC.C),
            Operation == FeatherStringIndexSet ? Read(I.A) : B.getInt64(0)});
        Hit->setDoesNotThrow();
        if (Operation != FeatherStringIndexSet) Hit->setOnlyReadsMemory();
        Guard(B.CreateICmpNE(Hit, B.getInt64(UINT64_MAX)), SiteBlock(FeatherStringSlow));
        if (Operation != FeatherStringIndexSet) Write(I.A, Hit);
        B.CreateBr(Next);
    }
    static constexpr uint32_t SiteExit = 1u << 31;

    // Keep the region's alias contract local to one invocation. The driver
    // owns the activation across frame growth, GC and the next region entry.
    void EmitFrameDriver() {
        auto Driver = Entry;
        auto P = B.getPtrTy();
        auto U32 = B.getInt32Ty();
        auto Signature = llvm::FunctionType::get(U32, {P,P,P,P,U32,P,U32,P,P}, false);
        Entry = llvm::Function::Create(Signature, Internal, Driver->getName() + ".region", Driver->getParent());
        auto BlockInDriver = [&] { return Block::Create(B.getContext(), {}, Driver); };
        auto Start = BlockInDriver(), Run = BlockInDriver(), Done = BlockInDriver();
        auto Invoke = BlockInDriver(), Resume = BlockInDriver(), Transfer = BlockInDriver();
        B.SetInsertPoint(Start);
        auto Requested = B.CreateAlloca(P);
        auto State = Driver->getArg(4);
        auto Depth = LoadAt(State, offsetof(FeatherNativeActivation, DepthBudget), U32);
        B.CreateBr(Run);
        B.SetInsertPoint(Run);
        // FeatherCall may grow the VM stack. Re-enter the region with the window returned by the helper.
        auto Registers = B.CreatePHI(P, 2);
        auto Pc = B.CreatePHI(U32, 2);
        Registers->addIncoming(Driver->getArg(2), Start);
        Pc->addIncoming(Driver->getArg(6), Start);
        auto Exit = B.CreateCall(Entry, {Driver->getArg(0), Driver->getArg(1), Registers, Driver->getArg(3),
                                        Depth, Driver->getArg(5), Pc, Requested, State});
        auto Site = B.CreateAnd(Exit, B.getInt32(~SiteExit));
        B.CreateCondBr(B.CreateICmpNE(Exit, Site), Invoke, Done);
        B.SetInsertPoint(Done);
        B.CreateRet(Site);
        B.SetInsertPoint(Invoke);
        auto CallType = llvm::FunctionType::get(P, {P, U32}, false);
        auto Window = B.CreateCall(CallType, B.CreateLoad(P, Requested), {State, Site});
        B.CreateCondBr(B.CreateIsNotNull(Window), Resume, Transfer);
        B.SetInsertPoint(Transfer);
        B.CreateRet(B.getInt32(FEATHER_NATIVE_TRANSFER));
        B.SetInsertPoint(Resume);
        Registers->addIncoming(Window, Resume);
        Pc->addIncoming(B.CreateAdd(Site, B.getInt32(1)), Resume);
        B.CreateBr(Run);
    }

    void RequestSite(FeatherSiteOperation Operation) {
        auto Offset = offsetof(FeatherRuntimeAbi, Sites) + Operation * sizeof(FeatherSiteHelper);
        B.CreateStore(LoadAt(Abi(), Offset, B.getPtrTy()), Entry->getArg(7));
        Publish(Pc | SiteExit);
    }
    Block* SiteBlock(FeatherSiteOperation Operation) {
        IR::InsertPointGuard Restore(B);
        auto Invoke = NewBlock();
        B.SetInsertPoint(Invoke);
        if (Operation == FeatherCall) {
            auto Miss = NewBlock();
            Guard(B.CreateIsNotNull(Budget()), Miss);
            IR::InsertPointGuard Point(B);
            B.SetInsertPoint(Miss);
            Publish(Pc);
        }
        RequestSite(Operation);
        return Invoke;
    }
    void Guard(V* Ok, Block* Failure = nullptr) {
        auto Pass = NewBlock();
        B.CreateCondBr(Ok, Pass, Failure ? Failure : Exit());
        B.SetInsertPoint(Pass);
    }
    V* Address(V* Base, uint32_t N) { return B.CreateConstGEP1_32(B.getInt64Ty(), Base, N); }
    V* Read(unsigned N) {
        if (Counter && Fast->Counter->Slot == N)
            return B.CreateBitCast(B.CreateSIToFP(IntCounter(), B.getDoubleTy()), B.getInt64Ty());
        if (Locals[N]) return B.CreateBitCast(B.CreateLoad(B.getDoubleTy(), Locals[N]), B.getInt64Ty());
        return B.CreateLoad(B.getInt64Ty(), Address(Window(), N));
    }
    void Write(unsigned N, V* Bits) {
        if (Locals[N]) B.CreateStore(B.CreateBitCast(Bits, B.getDoubleTy()), Locals[N]);
        else B.CreateStore(Bits, Address(Window(), N));
    }
    V* Constant(uint32_t N) {
        const auto& K = F.Unit.Program->Constants[N];
        if (K.Type == Feather::Constant::Kind::Number) return B.getInt64(VmValue::FromNumber(K.Numeric).Bits);
        if (K.Type == Feather::Constant::Kind::Byte) return B.getInt64(VmValue::FromByte(K.ByteValue).Bits);
        return B.CreateLoad(B.getInt64Ty(), Address(Entry->getArg(5), N));
    }
    V* Checked(V* Bits) {
        if (!Guarded()) Guard(B.CreateICmpULT(Bits, B.getInt64(VmValue::RaisedTag)));
        return Bits;
    }
    V* Number(unsigned Slot) {
        if (Counter && Slot == Fast->Counter->Slot) return B.CreateSIToFP(IntCounter(), B.getDoubleTy());
        auto Bits = Read(Slot);
        if (!Guarded() && !Active && ((ScalarResume && !Fast) || !Info.Sites[Pc].KnownNumber(F.Body.Code[Pc], Slot)))
            Guard(B.CreateICmpULT(Bits, B.getInt64(VmValue::NullTag)));
        return B.CreateBitCast(Bits, B.getDoubleTy());
    }
    V* NumericConstant(unsigned N) {
        const auto& K = F.Unit.Program->Constants[N];
        return llvm::ConstantFP::get(B.getDoubleTy(), K.Type == Feather::Constant::Kind::Byte ? K.ByteValue : K.Numeric);
    }
    V* Box(V* Number) {
        return B.CreateSelect(B.CreateFCmpUNO(Number, Number), B.getInt64(0x7ff8000000000000ULL),
                              B.CreateBitCast(Number, B.getInt64Ty()));
    }
    V* Boolean(V* Bit) { return B.CreateOr(B.CreateZExt(Bit, B.getInt64Ty()), B.getInt64(VmValue::BoolTag)); }
    bool Deferred(unsigned N) const {
        return Active && Locals[N] && std::ranges::any_of(Active->Residents,
            [N](auto& R) { return R.Slot == N && R.LiveIn && R.Written; });
    }
    void WriteNumber(unsigned N, V* Value) {
        if (Fast) {
            // Keep the ordered result in its native representation. The checked instruction boxes rare NaNs.
            Guard(B.CreateFCmpORD(Value, Value));
            Write(N, B.CreateBitCast(Value, B.getInt64Ty()));
            return;
        }
        Write(N, Deferred(N) ? B.CreateBitCast(Value, B.getInt64Ty()) : Box(Value));
    }
    void BoxResidents() {
        // Only guarded, private scalars can contain raw NaNs. Boxing on exits
        // leaves the arithmetic recurrence in XMM registers after promotion.
        if (Active) for (auto& R : Active->Residents)
            if (Deferred(R.Slot)) Write(R.Slot, Box(B.CreateBitCast(Read(R.Slot), B.getDoubleTy())));
    }
    Block* MaterializedEdge(Block* Next) {
        if (!Active || Next == LoopBody) return Next;
        IR::InsertPointGuard Restore(B);
        auto Edge = NewBlock();
        B.SetInsertPoint(Edge);
        BoxResidents();
        B.CreateBr(Next);
        return Edge;
    }
    void Branch(V* Taken) {
        B.CreateCondBr(Taken, MaterializedEdge(BranchTarget), MaterializedEdge(Successor(Pc+1)));
    }
    V* ScriptTarget(V* Callable, Block* Fallback) {
        auto P = B.getPtrTy();
        Guard(B.CreateICmpEQ(B.CreateLShr(Callable, 48), B.getInt64(VmValue::NativeTag >> 48)), Fallback);
        auto Box = B.CreateIntToPtr(B.CreateAnd(Callable, B.getInt64(VmValue::Payload)), P);
        return B.CreateLoad(P, ObjectField(Box, offsetof(FeatherObjectOffsets, BoxScript)));
    }
    V* ReplayTarget(V* Callable, V* Arity, Block* Fallback, Block* HostMethod) {
        auto Runtime = ScriptTarget(Callable, Fallback);
        Guard(B.CreateIsNotNull(Runtime), HostMethod ? HostMethod : Fallback);
        auto Bound = ObjectField(Runtime, offsetof(FeatherObjectOffsets, RuntimeSites));
        Guard(B.CreateICmpEQ(Arity, LoadAt(Bound, offsetof(Codegen::SiteView, Arity), B.getInt32Ty())), Fallback);
        if (Replay) Guard(B.CreateIsNotNull(LoadAt(Bound, offsetof(Codegen::SiteView, Pure), B.getInt8Ty())));
        return Bound;
    }
    V* Offset(V* P, size_t Bytes) { return B.CreateConstGEP1_64(B.getInt8Ty(), P, Bytes); }
    V* Metadata(V* Address, llvm::Type* Type) {
        auto Load = B.CreateLoad(Type, Address);
        Load->setMetadata(llvm::LLVMContext::MD_tbaa, MetadataTag);
        return Load;
    }
    V* LoadAt(V* P, size_t Bytes, llvm::Type* Type) { return Metadata(Offset(P, Bytes), Type); }
    V* LoadCell(V* Address, llvm::MDNode* Tag = nullptr) {
        auto Load = B.CreateLoad(B.getInt64Ty(), Address);
        Load->setMetadata(llvm::LLVMContext::MD_tbaa, Tag ? Tag : ValueTag);
        return Checked(Load);
    }
    void StoreCell(V* Address, V* Bits, llvm::MDNode* Tag = nullptr) {
        B.CreateStore(Bits, Address)->setMetadata(llvm::LLVMContext::MD_tbaa, Tag ? Tag : ValueTag);
    }
    void WriteBarrier(const Instruction& I, V* Bits) {
        if (Guarded() || ((!ScalarResume || Fast) && NumericStore(Pc)) ||
            (Fast && Fast->Counter && Fast->Counter->Slot == I.A)) return;
        auto Done = NewBlock(), CheckAge = NewBlock(), Remember = NewBlock();
        // Only script values stored in an unremembered old receiver enter the non-allocating helper.
        B.CreateCondBr(B.CreateICmpEQ(B.CreateLShr(Bits, 48), B.getInt64(VmValue::ScriptTag >> 48)), CheckAge, Done);
        B.SetInsertPoint(CheckAge);
        auto P = B.getPtrTy();
        auto Owner = B.CreateIntToPtr(B.CreateAnd(Read(I.BC.B), B.getInt64(VmValue::Payload)), P);
        auto Age = B.CreateLoad(B.getInt8Ty(), ObjectField(Owner, offsetof(FeatherObjectOffsets, Age)));
        B.CreateCondBr(B.CreateICmpEQ(Age, B.getInt8(static_cast<uint8_t>(ScriptAge::Old))), Remember, Done);
        B.SetInsertPoint(Remember);
        auto Helper = LoadAt(Abi(), offsetof(FeatherRuntimeAbi, WriteBarrier), P);
        auto Machine = Metadata(ObjectField(Owner, offsetof(FeatherObjectOffsets, OwnerVm)), P);
        auto Call = B.CreateCall(llvm::FunctionType::get(B.getVoidTy(), {P, P}, false), Helper, {Machine, Owner});
        Call->setDoesNotThrow();
        Call->addFnAttr(llvm::Attribute::Cold);
        B.CreateBr(Done);
        B.SetInsertPoint(Done);
    }
    V* SiteAt(uint32_t At, size_t Member, size_t Stride) {
        return Offset(LoadAt(Sites(), Member, B.getPtrTy()), At * Stride);
    }
    V* Site(size_t Member, size_t Stride) { return SiteAt(Pc, Member, Stride); }
    V* Layout(size_t Member) {
        auto Offsets = LoadAt(Abi(), offsetof(FeatherRuntimeAbi, ObjectOffsets), B.getPtrTy());
        return LoadAt(Offsets, Member, B.getInt32Ty());
    }
    V* ObjectField(V* Object, size_t Member) {
        return B.CreateGEP(B.getInt8Ty(), Object, B.CreateZExt(Layout(Member), B.getInt64Ty()));
    }
    V* Receiver(V* Bits) {
        Guard(B.CreateICmpEQ(B.CreateAnd(Bits, B.getInt64(~VmValue::Payload)), B.getInt64(VmValue::ScriptTag)));
        return B.CreateIntToPtr(B.CreateAnd(Bits, B.getInt64(VmValue::Payload)), B.getPtrTy());
    }
    V* GlobalSlot() {
        auto Cell = Metadata(Site(offsetof(Codegen::SiteView, Globals), sizeof(void*)), B.getPtrTy());
        Guard(B.CreateIsNotNull(Cell));
        return Cell;
    }
    // Fallthrough can reuse the guarded shape/field base or array data/count. Direct entry reloads both.
    Storage ReceiverStorage(const Instruction& I, bool Array) {
        const auto& Fact = Info.Sites[Pc];
        if ((!ScalarResume || Fast) && Fact.LayoutSource != UINT32_MAX) return Layouts[Fact.LayoutSource];
        auto Object = Receiver(Read(I.BC.B));
        auto Member = [&](size_t Offset, llvm::Type* T) { return Metadata(ObjectField(Object, Offset), T); };
        Storage S;
        if (Array) {
            Guard(B.CreateIsNotNull(Member(offsetof(FeatherObjectOffsets, Indexed), B.getInt8Ty())));
            S.Key = Member(offsetof(FeatherObjectOffsets, Count), B.getInt64Ty());
            S.Data = Member(offsetof(FeatherObjectOffsets, Data), B.getPtrTy());
        } else {
            S.Key = Member(offsetof(FeatherObjectOffsets, Shape), B.getPtrTy());
            Guard(B.CreateIsNotNull(S.Key));
            S.Data = Member(offsetof(FeatherObjectOffsets, Fields), B.getPtrTy());
        }
        if ((!ScalarResume || Fast) && Fact.KeepLayout) Layouts[Pc] = S;
        return S;
    }
    // A nullable class field admits null via its mask and objects via the shape validated by the VM.
    void GuardFieldValue(V* Cache, V* Bits) {
        auto Mask = LoadAt(Cache, offsetof(Codegen::ShapeSite, AcceptedTypes), B.getInt8Ty());
        auto Allows = [&](ValueType Type) { return B.CreateIsNotNull(B.CreateAnd(Mask, B.getInt8(TypeBit(Type)))); };
        if ((!ScalarResume || Fast) && (Info.Sites[Pc].NumericOperands & 1)) {
            Guard(Allows(ValueType::Number));
            return;
        }
        auto Numeric = B.CreateAnd(B.CreateICmpULT(Bits, B.getInt64(VmValue::NullTag)), Allows(ValueType::Number));
        auto Null = B.CreateAnd(B.CreateICmpEQ(Bits, B.getInt64(VmValue::NullTag)), Allows(ValueType::Null));
        auto Accepted = NewBlock(), ObjectCase = NewBlock();
        B.CreateCondBr(B.CreateOr(B.CreateICmpEQ(Mask, B.getInt8(UINT8_MAX)), B.CreateOr(Numeric, Null)), Accepted, ObjectCase);
        B.SetInsertPoint(ObjectCase);
        auto Expected = LoadAt(Cache, offsetof(Codegen::ShapeSite, AcceptedShape), B.getPtrTy());
        Guard(B.CreateIsNotNull(Expected));
        auto Object = Receiver(Bits);
        Guard(B.CreateICmpEQ(Expected, Metadata(ObjectField(Object, offsetof(FeatherObjectOffsets, Shape)), B.getPtrTy())));
        B.CreateBr(Accepted);
        B.SetInsertPoint(Accepted);
    }
    struct ReceiverView { V *Shape, *Data, *Count; };
    ReceiverView FieldView(unsigned Slot) {
        auto Object = Receiver(Read(Slot));
        auto Shape = Metadata(ObjectField(Object, offsetof(FeatherObjectOffsets, Shape)), B.getPtrTy());
        Guard(B.CreateIsNotNull(Shape));
        return {Shape, Metadata(ObjectField(Object, offsetof(FeatherObjectOffsets, Fields)), B.getPtrTy()),
                Metadata(ObjectField(Object, offsetof(FeatherObjectOffsets, FieldCount)), B.getInt64Ty())};
    }
    void GuardMutator() {
        // Validate the complete footprint before branching into the body. Keep addresses, never snapshots of field values.
        auto IsNumber = [&](V* Bits) { return B.CreateICmpULT(Bits, B.getInt64(VmValue::NullTag)); };
        for (auto N : F.Plan.NumericParameters) Guard(IsNumber(Read(N)));
        std::map<unsigned, ReceiverView> Views;
        for (const auto& Field : F.Plan.Fields) {
            auto& View = Views[Field.Receiver];
            if (!View.Shape) View = FieldView(Field.Receiver);
            auto IndexAt = [&](unsigned Pc, bool Store) {
                auto Cache = SiteAt(Pc, offsetof(Codegen::SiteView, Shapes), sizeof(Codegen::ShapeSite));
                Guard(B.CreateICmpEQ(View.Shape, Metadata(Cache, B.getPtrTy())));
                if (Store) {
                    auto Mask = LoadAt(Cache, offsetof(Codegen::ShapeSite, AcceptedTypes), B.getInt8Ty());
                    Guard(B.CreateIsNotNull(B.CreateAnd(Mask, B.getInt8(TypeBit(ValueType::Number)))));
                }
                return LoadAt(Cache, offsetof(Codegen::ShapeSite, Index), B.getInt32Ty());
            };
            V* Index = nullptr;
            if (Field.WriteSite != UINT32_MAX) Index = IndexAt(Field.WriteSite, true);
            if (Field.ReadSite != UINT32_MAX) {
                auto ReadIndex = IndexAt(Field.ReadSite, false);
                if (Index) Guard(B.CreateICmpEQ(Index, ReadIndex));
                Index = ReadIndex;
            }
            Index = B.CreateZExt(Index, B.getInt64Ty());
            Guard(B.CreateICmpULT(Index, View.Count));
            auto Slot = B.CreateGEP(B.getInt64Ty(), View.Data, Index);
            if (Field.ReadSite != UINT32_MAX) Guard(IsNumber(LoadCell(Slot, FieldTags[GuardedSlots.size()])));
            GuardedSlots.push_back(Slot);
        }
    }
    V* IntCounter() { return B.CreateLoad(B.getInt64Ty(), Counter); }

    Block* SpillEdge(Block* Next) {
        if (!Counter) return Next;
        // Rebox the integer induction variable on exit so the checked path sees the current Feather value.
        IR::InsertPointGuard Restore(B);
        auto Edge = NewBlock();
        B.SetInsertPoint(Edge);
        Write(Fast->Counter->Slot, Read(Fast->Counter->Slot));
        B.CreateBr(Next);
        return Edge;
    }
    Block* Successor(uint32_t Next) {
        if (Fast && Next == Fast->Header) {
            // Poll on each edge into the header. The successful edge enters the body with all guards satisfied.
            IR::InsertPointGuard Restore(B);
            auto Poll = NewBlock();
            B.SetInsertPoint(Poll);
            auto Pending = B.CreateLoad(B.getInt8Ty(), CollectFlag(), true);
            B.CreateCondBr(B.CreateIsNull(Pending), FastBlocks.front(), Replay ? LoopSuspend : SpillEdge(LoopSuspend));
            return Poll;
        }
        if (Fast && Next > Fast->Header && Next <= Fast->Latch) return FastBlocks[Next - Fast->Header];
        return SpillEdge(Blocks.at(Next));
    }
    V* ExactInt32(unsigned Slot) {
        auto Bits = Read(Slot);
        auto X = B.CreateBitCast(Bits, B.getDoubleTy());
        // Bound before fptosi. Bit equality also excludes negative zero, which a cold exit must preserve.
        Guard(B.CreateFCmpOGE(X, llvm::ConstantFP::get(B.getDoubleTy(), INT32_MIN)));
        Guard(B.CreateFCmpOLE(X, llvm::ConstantFP::get(B.getDoubleTy(), INT32_MAX)));
        auto Int = B.CreateFPToSI(X, B.getInt64Ty());
        Guard(B.CreateICmpEQ(Bits, B.CreateBitCast(B.CreateSIToFP(Int, B.getDoubleTy()), B.getInt64Ty())));
        return Int;
    }
    bool NumericStore(unsigned At) const {
        return (Info.Sites[At].NumericOperands & 1) != 0;
    }
    V* FieldCache(unsigned At) {
        auto Binding = Info.Sites[At].FieldSource;
        return SiteAt(Binding == UINT32_MAX ? At : Binding, offsetof(Codegen::SiteView, Shapes), sizeof(Codegen::ShapeSite));
    }
    void GuardLoopInputs(const Codegen::NaturalLoop& Loop) {
        // Hoist invariant field addresses, array views and callable lookups into the fast loop's preheader.
        std::map<unsigned, ReceiverView> Objects;
        for (auto At : Loop.Fields) {
            Pc = At;
            const auto& I = F.Body.Code[Pc];
            auto& View = Objects[I.BC.B];
            if (!View.Shape) View = FieldView(I.BC.B);
            auto Cache = FieldCache(Pc);
            Guard(B.CreateICmpEQ(View.Shape, Metadata(Cache, B.getPtrTy())));
            auto Index = B.CreateZExt(LoadAt(Cache, offsetof(Codegen::ShapeSite, Index), B.getInt32Ty()), B.getInt64Ty());
            Guard(B.CreateICmpULT(Index, View.Count));
            Fields[Pc] = B.CreateGEP(B.getInt64Ty(), View.Data, Index);
            if (I.Code == Op::SetField && NumericStore(Pc)) {
                auto Mask = LoadAt(Cache, offsetof(Codegen::ShapeSite, AcceptedTypes), B.getInt8Ty());
                Guard(B.CreateIsNotNull(B.CreateAnd(Mask, B.getInt8(TypeBit(ValueType::Number)))));
            }
        }
        for (auto At : Loop.Arrays) {
            Pc = At;
            const auto& I = F.Body.Code[At];
            if (!Arrays.contains(I.BC.B)) Arrays[I.BC.B] = ReceiverStorage(I, true);
        }
        for (auto At : Loop.Globals) { Pc = At; Values[At] = LoadCell(GlobalSlot()); }
        for (auto At : Loop.Methods) { Pc = At; Values[At] = MethodTarget(Read(F.Body.Code[At].BC.B)); }
        for (auto [At, Source] : Loop.CallSources) {
            const auto& Name = Info.CallName(*F.Unit.Program, At);
            const auto& Candidates = Functions.at(Name);
            const auto& Call = F.Body.Code[At];
            if (Candidates.size() != 1) continue;
            auto* Local = Candidates.front();
            if (Local->Body.ParameterCount != Call.BC.C + unsigned(Call.Code == Op::CallMethod)) continue;
            auto Table = LoadAt(Sites(), offsetof(Codegen::SiteView, Functions), B.getPtrTy());
            auto Bound = LoadAt(Table, Local->BindingIndex * sizeof(void*), B.getPtrTy());
            Guard(B.CreateICmpEQ(Values.at(Source), LoadAt(Bound, offsetof(Codegen::SiteView, Self), B.getInt64Ty())));
            Guard(B.CreateICmpEQ(Local->Replay, LoadAt(Bound, offsetof(Codegen::SiteView, Replay), B.getPtrTy())));
            BoundCalls[At] = Bound;
        }
    }
    void EmitLoop(const Codegen::NaturalLoop& Loop, Block* Preheader, const std::vector<Block*>& Standard,
                  const std::vector<Block*>& Resumes) {
        // Speculative probes have no VM-visible writes. A miss enters the original loop at the same bytecode PC.
        Pc = Loop.Header;
        LoopSuspend = NewBlock();
        B.SetInsertPoint(LoopSuspend);
        if (Replay) ReturnPc(); else Publish(Pc);
        B.SetInsertPoint(Preheader);
        Cold = Standard[Loop.FirstPc()];
        GuardLoopInputs(Loop);
        Fast = &Loop;
        if (Loop.Counter) {
            auto Initial = ExactInt32(Loop.Counter->Slot);
            Step = Loop.Counter->StepSlot == UINT32_MAX ? B.getInt64(Loop.Counter->Step) : ExactInt32(Loop.Counter->StepSlot);
            if (Loop.Counter->Subtract) Step = B.CreateNeg(Step);
            IR Prologue(&Entry->getEntryBlock(), Entry->getEntryBlock().begin());
            Counter = Prologue.CreateAlloca(B.getInt64Ty());
            B.CreateStore(Initial, Counter);
        }
        for (auto At = Loop.Header; At <= Loop.Latch; ++At) FastBlocks.push_back(NewBlock());
        B.CreateBr(Successor(Loop.FirstPc()));
        for (Pc = Loop.Header; Pc <= Loop.Latch; ++Pc) {
            B.SetInsertPoint(FastBlocks[Pc - Loop.Header]);
            // Replay, bounds and value misses resume the checked instruction before any host effect.
            Cold = Replay ? LoopSuspend : SpillEdge(Resumes[Pc] ? Resumes[Pc] : Standard[Pc]);
            if (Info.Sites[Pc].Target != UINT32_MAX) BranchTarget = Successor(Info.Sites[Pc].Target);
            const auto& I = F.Body.Code[Pc];
            if (Counter && Pc == Loop.Counter->Update) {
                auto Next = B.CreateAdd(IntCounter(), Step);
                if (!Loop.Counter->Bounded)
                    Guard(B.CreateICmpEQ(Next, B.CreateSExt(B.CreateTrunc(Next, B.getInt32Ty()), B.getInt64Ty())));
                B.CreateStore(Next, Counter);
                if (I.Code == Op::IncrementBranchLessConst) {
                    auto Test = Loop.Counter->Bounded ? B.CreateICmpSLT(Next, B.CreateFPToSI(NumericConstant(I.BC.B), B.getInt64Ty())) :
                        B.CreateFCmpOLT(B.CreateSIToFP(Next, B.getDoubleTy()), NumericConstant(I.BC.B));
                    Branch(Test);
                }
            } else EmitSite(I);
            if (!B.GetInsertBlock()->getTerminator()) B.CreateBr(Successor(Pc + 1));
        }
        Fast = nullptr;
        Counter = nullptr;
        BoundCalls.clear();
        Fields.clear();
        Arrays.clear();
        Values.clear();
        FastBlocks.clear();
    }
    V* FieldSlot(const Instruction& I) {
        if (Fast && Fields.contains(Pc)) {
            if (I.Code == Op::SetField && !NumericStore(Pc))
                GuardFieldValue(FieldCache(Pc), Read(I.A));
            return Fields.at(Pc);
        }
        if (Guarded()) return GuardedSlots[F.Plan.FieldAt[Pc]];
        auto S = ReceiverStorage(I, false);
        auto Binding = (ScalarResume && !Fast) || F.Plan.Kind == Codegen::ReplayKind::GuardedMutator ? UINT32_MAX : Info.Sites[Pc].FieldSource;
        auto At = Binding == UINT32_MAX ? Pc : Binding;
        if (F.Plan.Kind == Codegen::ReplayKind::GuardedMutator) At = F.Plan.BindingAt(Pc, I.Code == Op::SetField);
        auto Cache = SiteAt(At, offsetof(Codegen::SiteView, Shapes), sizeof(Codegen::ShapeSite));
        if (Binding == UINT32_MAX) Guard(B.CreateICmpEQ(S.Key, Metadata(Cache, B.getPtrTy())));
        if (I.Code == Op::SetField) GuardFieldValue(Cache, Read(I.A));
        auto Index = LoadAt(Cache, offsetof(Codegen::ShapeSite, Index), B.getInt32Ty());
        return B.CreateGEP(B.getInt64Ty(), S.Data, B.CreateZExt(Index, B.getInt64Ty()));
    }
    V* ArraySlot(const Instruction& I) {
        auto S = Fast && Arrays.contains(I.BC.B) ? Arrays.at(I.BC.B) : ReceiverStorage(I, true);
        if (Counter && Fast->Counter->Slot == I.BC.C) {
            auto Index = IntCounter();
            if (I.Code == Op::GetIndexOffset) Index = B.CreateAdd(Index, B.getInt64(std::bit_cast<int8_t>(I.Flags)));
            Guard(B.CreateICmpULT(Index, S.Key));
            return B.CreateGEP(B.getInt64Ty(), S.Data, Index);
        }
        auto Key = Number(I.BC.C);
        if (I.Code == Op::GetIndexOffset && I.Flags)
            Key = B.CreateFAdd(Key, llvm::ConstantFP::get(B.getDoubleTy(), std::bit_cast<int8_t>(I.Flags)));
        Guard(B.CreateFCmpOGE(Key, llvm::ConstantFP::get(B.getDoubleTy(), 0.0)));
        Guard(B.CreateFCmpOLT(Key, B.CreateSIToFP(S.Key, B.getDoubleTy())));
        auto Index = B.CreateFPToSI(Key, B.getInt64Ty());
        Guard(B.CreateFCmpOEQ(B.CreateSIToFP(Index, B.getDoubleTy()), Key));
        return B.CreateGEP(B.getInt64Ty(), S.Data, Index);
    }
    // Entry zero hits skip the remaining PIC probes. All hits feed the same guarded call path.
    V* ProbePic(V* Cache, V* Key, size_t Stride) {
        auto Hit = NewBlock();
        auto Selected = llvm::PHINode::Create(B.getPtrTy(), Codegen::PicEntries, {}, Hit);
        for (unsigned N = 0; N < Codegen::PicEntries; ++N) {
            auto Entry = Offset(Cache, N * Stride);
            auto Match = B.CreateICmpEQ(Key, B.CreateLoad(B.getPtrTy(), Entry));
            Selected->addIncoming(Entry, B.GetInsertBlock());
            auto Miss = N + 1 == Codegen::PicEntries ? Exit() : NewBlock();
            B.CreateCondBr(Match, Hit, Miss);
            B.SetInsertPoint(Miss);
        }
        B.SetInsertPoint(Hit);
        return Selected;
    }
    V* MethodTarget(V* Self) {
        auto Object = Receiver(Self);
        auto Shape = B.CreateLoad(B.getPtrTy(), ObjectField(Object, offsetof(FeatherObjectOffsets, Shape)));
        auto Indexed = B.CreateLoad(B.getInt8Ty(), ObjectField(Object, offsetof(FeatherObjectOffsets, Indexed)));
        Guard(B.CreateOr(B.CreateIsNotNull(Shape), B.CreateICmpNE(Indexed, B.getInt8(0))));
        auto ReceiverKey = B.CreateSelect(B.CreateIsNotNull(Shape), Shape,
            LoadAt(Sites(), offsetof(Codegen::SiteView, ArrayReceiver), B.getPtrTy()));
        auto Cache = Site(offsetof(Codegen::SiteView, Methods), sizeof(Codegen::MethodSite));
        auto Entry = ProbePic(Cache, ReceiverKey, sizeof(Codegen::MethodEntry));
        return LoadAt(Entry, offsetof(Codegen::MethodEntry, Target), B.getInt64Ty());
    }
    void ResolveMethod(const Instruction& I) {
        auto Self = Read(I.BC.B);
        auto Target = Fast && Values.contains(Pc) ? Values.at(Pc) : MethodTarget(Self);
        Write(I.A + 1, Self);
        Write(I.A, Target);
    }
    void CheckType(const Instruction& I) {
        const auto& Name = F.Unit.Program->Constants[I.Bx].Text;
        auto Input = Read(I.A);
        auto Range = Codegen::PrimitiveRange(Name);
        if (Range.Limit) {
            Guard(B.CreateICmpULT(B.CreateSub(Input, B.getInt64(Range.First)), B.getInt64(Range.Limit - Range.First)));
            return;
        }
        auto Object = Receiver(Input);
        auto Shape = B.CreateLoad(B.getPtrTy(), ObjectField(Object, offsetof(FeatherObjectOffsets, Shape)));
        Guard(B.CreateIsNotNull(Shape));
        auto SiteInfo = Site(offsetof(Codegen::SiteView, Shapes), sizeof(Codegen::ShapeSite));
        auto Index = LoadAt(SiteInfo, offsetof(Codegen::ShapeSite, Index), B.getInt32Ty());
        Guard(B.CreateICmpNE(Index, B.getInt32(UINT32_MAX)));
        auto Table = LoadAt(Sites(), offsetof(Codegen::SiteView, Casts), B.getPtrTy());
        auto Bytes = B.CreateMul(B.CreateZExt(Index, B.getInt64Ty()), B.getInt64(sizeof(Codegen::LocalCastCache)));
        ProbePic(B.CreateGEP(B.getInt8Ty(), Table, Bytes), Shape, sizeof(const ObjectShape*));
    }
    void ClearCallWindow(unsigned Base) {
        auto Null = B.getInt64(VmValue::NullTag);
        const auto End = F.Body.MaxRegisters;
        if (End - Base <= 64) {
            for (unsigned N = Base; N < End; ++N) Write(N, Null);
            return;
        }
        // A normal caller can have a much wider window than its callee. Keep
        // code size bounded and synchronize promoted slots with the cleared suffix.
        for (auto N : Info.HotRegisters) if (N >= Base) Write(N, Null);
        auto Start = B.GetInsertBlock(), Loop = NewBlock(), Done = NewBlock();
        B.CreateBr(Loop);
        B.SetInsertPoint(Loop);
        auto Index = B.CreatePHI(B.getInt32Ty(), 2);
        Index->addIncoming(B.getInt32(Base), Start);
        B.CreateStore(Null, B.CreateGEP(B.getInt64Ty(), Window(), Index));
        auto Next = B.CreateAdd(Index, B.getInt32(1));
        Index->addIncoming(Next, Loop);
        B.CreateCondBr(B.CreateICmpNE(Next, B.getInt32(End)), Loop, Done);
        B.SetInsertPoint(Done);
    }
    V* CallArguments(const Instruction& I, unsigned Base, V* Field, bool Tail) {
        // Every entry receives space for 32 arguments. A tail transfer can
        // forward that storage after reading all operands into private locals.
        if (!Tail && !Outgoing) {
            IR Prologue(&Entry->getEntryBlock(), Entry->getEntryBlock().begin());
            Outgoing = Prologue.CreateAlloca(B.getInt64Ty(), B.getInt32(Codegen::LeafRegisterLimit + 1));
        }
        V* Args = Tail ? Window() : Outgoing;
        if (Field) B.CreateStore(Read(Base + 1), Args);
        const unsigned First = Base + unsigned(I.Code != Op::CallGlobal) + unsigned(Field != nullptr);
        for (unsigned N = 0; N < I.BC.C; ++N)
            B.CreateStore(Read(First + N), Address(Args, N + unsigned(Field != nullptr)));
        if (Field) Args = B.CreateSelect(Field, Address(Args, 1), Args);
        return Args;
    }
    void EmitCall(const Instruction& I) {
        const bool Global = I.Code == Op::CallGlobal, Method = I.Code == Op::CallMethod;
        const bool Tail = Replay && (I.Flags & Instruction::Tail);
        const unsigned Base = Global ? I.A : I.BC.B;
        auto Callable = Global ? (Fast ? Values.at(Pc) : B.CreateLoad(B.getInt64Ty(), GlobalSlot())) : Read(Base);
        V* Arity = B.getInt32(I.BC.C);
        V* Field = nullptr;
        if (Method) {
            Field = B.CreateICmpEQ(Callable, B.getInt64(VmValue::NullTag));
            Callable = B.CreateSelect(Field, Read(Base + 1), Callable);
            Arity = B.CreateSelect(Field, Arity, B.getInt32(I.BC.C + 1u));
        }
        auto* Fallback = Replay ? nullptr : Exit();
        if (!Replay && !Fast && Pc + 1 < Blocks.size()) Cold = SiteBlock(FeatherCall);
        if (I.BC.C > Codegen::LeafRegisterLimit) {
            B.CreateBr(Exit());
            return;
        }
        const auto& Name = Info.CallName(*F.Unit.Program, Pc);
        std::vector<const NativeBody*> Candidates;
        auto Found = Functions.find(Name);
        if (Found != Functions.end()) for (auto* Body : Found->second) {
            if (Replay && Body->Plan.Kind != Codegen::ReplayKind::Pure) continue;
            const auto Count = Body->Body.ParameterCount;
            if (Count == I.BC.C || (Method && Count == I.BC.C + 1u)) Candidates.push_back(Body);
        }
        const bool Self = Replay && !Method && !Name.empty() && Name == F.Body.DebugName && F.Body.ParameterCount == I.BC.C;
        const auto* Local = Candidates.size() == 1 ? Candidates.front() : nullptr;
        // Keep a monomorphic replay loop and its inlined callee independent
        // of the frame driver. Indirect and framed loops can inline the driver.
        if (Local && !Replay && Info.Sites[Pc].InLoop) Entry->addFnAttr(llvm::Attribute::NoInline);
        auto HostMethod = !Fast && !Replay && Method && I.BC.C == 1 ? SiteBlock(FeatherArrayAdd) : nullptr;
        V* CalleeSites;
        if (Self) {
            Guard(B.CreateICmpEQ(Callable, LoadAt(Sites(), offsetof(Codegen::SiteView, Self), B.getInt64Ty())));
            CalleeSites = Sites();
        } else if (Fast && BoundCalls.contains(Pc)) {
            CalleeSites = BoundCalls.at(Pc);
        } else if (Local) {
            auto Table = LoadAt(Sites(), offsetof(Codegen::SiteView, Functions), B.getPtrTy());
            CalleeSites = LoadAt(Table, Local->BindingIndex * sizeof(void*), B.getPtrTy());
            Block* Mismatch = Cold;
            if (HostMethod) {
                IR::InsertPointGuard Restore(B);
                Mismatch = NewBlock();
                B.SetInsertPoint(Mismatch);
                B.CreateCondBr(B.CreateIsNull(ScriptTarget(Callable, Fallback)), HostMethod, Cold);
            }
            Guard(B.CreateICmpEQ(Callable, LoadAt(CalleeSites, offsetof(Codegen::SiteView, Self), B.getInt64Ty())), Mismatch);
            if (Method) Guard(B.CreateICmpEQ(Arity, B.getInt32(Local->Body.ParameterCount)));
            Guard(B.CreateICmpEQ(Local->Replay, LoadAt(CalleeSites, offsetof(Codegen::SiteView, Replay), B.getPtrTy())));
        } else CalleeSites = ReplayTarget(Callable, Arity, Fallback, HostMethod);

        if (Tail) Guard(B.CreateIsNull(B.CreateLoad(B.getInt8Ty(), CollectFlag(), true)));
        auto Args = CallArguments(I, Base, Field, Tail);
        auto Depth = Replay ? B.CreateSub(Budget(), B.getInt32(1)) : Budget();
        auto Done = Tail ? nullptr : NewBlock();
        auto Result = Done ? llvm::PHINode::Create(B.getInt64Ty(), 2, {}, Done) : nullptr;
        auto Invoke = [&](V* Target) {
            auto Call = B.CreateCall(ReplaySignature(B), Target, {Abi(), CalleeSites, Args, CollectFlag(), Depth});
            if (Tail) {
                Call->setTailCallKind(llvm::CallInst::TCK_MustTail);
                B.CreateRet(Call);
            } else {
                Result->addIncoming(Call, B.GetInsertBlock());
                B.CreateBr(Done);
            }
        };
        // Identity guards make direct calls safe under rebinding and expose recursion and inlining
        // to LLVM at O3. Tail calls forward the argument window with musttail.
        if (Self) Invoke(F.Replay);
        else if (Local) Invoke(Local->Replay);
        else {
            auto Target = LoadAt(CalleeSites, offsetof(Codegen::SiteView, Replay), B.getPtrTy());
            for (auto* Candidate : Candidates) {
                auto Hit = NewBlock(), Next = NewBlock();
                B.CreateCondBr(B.CreateICmpEQ(Target, Candidate->Replay), Hit, Next);
                B.SetInsertPoint(Hit);
                Invoke(Candidate->Replay);
                B.SetInsertPoint(Next);
            }
            if (!Candidates.empty()) B.CreateBr(Exit());
            else {
                Guard(B.CreateIsNotNull(Target));
                Invoke(Target);
            }
        }
        if (Tail) return;
        B.SetInsertPoint(Done);
        Guard(B.CreateICmpNE(Result, B.getInt64(Codegen::ReplayMiss)));
        ClearCallWindow(Base);
        if (!(I.Flags & Instruction::Discard)) Write(I.A, Result);
    }
    // Numeric pairs need IEEE equality. A bool or null operand makes boxed identity sufficient.
    V* Equality(V* L, V* R) {
        auto NumericEqual = B.CreateFCmpOEQ(B.CreateBitCast(L, B.getDoubleTy()), B.CreateBitCast(R, B.getDoubleTy()));
        if (Guarded()) return F.Plan.NumericEquality[Pc] ? NumericEqual : B.CreateICmpEQ(L, R);
        auto Null = B.getInt64(VmValue::NullTag);
        auto BothNumbers = B.CreateAnd(B.CreateICmpULT(L, Null), B.CreateICmpULT(R, Null));
        auto Immediate = [&](V* Bits) {
            return B.CreateICmpULT(B.CreateSub(Bits, Null), B.getInt64(VmValue::ByteTag - VmValue::NullTag));
        };
        Guard(B.CreateOr(BothNumbers, B.CreateOr(Immediate(L), Immediate(R))));
        Checked(L);
        Checked(R);
        return B.CreateSelect(BothNumbers, NumericEqual, B.CreateICmpEQ(L, R));
    }
    void ReleaseReference(unsigned Slot, V* Bits) {
        Write(Slot, B.CreateSelect(B.CreateICmpUGE(Bits, B.getInt64(VmValue::ScriptTag)),
                                   B.getInt64(VmValue::NullTag), Bits));
    }
    void NumericBinary(const Instruction& I) {
        auto Left = Read(I.BC.B), Right = Read(I.BC.C);
        Block* Done = nullptr;
        if (I.Code != Op::Mod) {
            auto Convert = NewBlock(), Inline = NewBlock(), Slow = NewBlock();
            Done = NewBlock();
            auto X = B.CreateBitCast(Left, B.getDoubleTy()), Y = B.CreateBitCast(Right, B.getDoubleTy());
            auto Fits = [&](V* N) {
                // Ordered comparisons exclude NaN, including all boxed tags, before fptosi.
                auto Min = llvm::ConstantFP::get(B.getDoubleTy(), INT32_MIN);
                auto Max = llvm::ConstantFP::get(B.getDoubleTy(), INT32_MAX);
                return B.CreateAnd(B.CreateFCmpOGT(N, Min), B.CreateFCmpOLE(N, Max));
            };
            B.CreateCondBr(B.CreateAnd(Fits(X), Fits(Y)), Convert, Slow);
            B.SetInsertPoint(Convert);
            auto L = B.CreateFPToSI(X, B.getInt32Ty()), R = B.CreateFPToSI(Y, B.getInt32Ty());
            auto Exact = [&](V* N, V* Int) { return B.CreateFCmpOEQ(N, B.CreateSIToFP(Int, B.getDoubleTy())); };
            B.CreateCondBr(B.CreateAnd(Exact(X, L), Exact(Y, R)), Inline, Slow);
            B.SetInsertPoint(Inline);
            V* Result;
            switch (I.Code) {
            case Op::BitAnd: Result = B.CreateAnd(L, R); break;
            case Op::BitOr: Result = B.CreateOr(L, R); break;
            case Op::BitXor: Result = B.CreateXor(L, R); break;
            case Op::ShiftLeft: Result = B.CreateShl(L, B.CreateAnd(R, 31)); break;
            default: Result = B.CreateAShr(L, B.CreateAnd(R, 31)); break;
            }
            Write(I.A, B.CreateBitCast(B.CreateSIToFP(Result, B.getDoubleTy()), B.getInt64Ty()));
            B.CreateBr(Done);
            B.SetInsertPoint(Slow);
        }
        auto U64 = B.getInt64Ty();
        auto Helper = LoadAt(Abi(), offsetof(FeatherRuntimeAbi, NumericBinary), B.getPtrTy());
        auto Type = llvm::FunctionType::get(U64, {U64, U64, B.getInt32Ty()}, false);
        auto Result = B.CreateCall(Type, Helper, {Left, Right, B.getInt32(static_cast<unsigned>(I.Code))});
        Guard(B.CreateICmpNE(Result, B.getInt64(UINT64_MAX)));
        Write(I.A, Result);
        if (Done) {
            B.CreateBr(Done);
            B.SetInsertPoint(Done);
        }
    }
    void EmitSite(const Instruction& I) {
        auto OpCode = I.Code;
        switch (OpCode) {
        case Op::Move:
            if (Active || (Fast && Info.Sites[Pc].NumericMove)) WriteNumber(I.A, Number(I.BC.B));
            else Write(I.A, Checked(Read(I.BC.B)));
            break;
        case Op::LoadConst: Write(I.A, Constant(I.Bx)); break;
        case Op::LoadNull: Write(I.A, B.getInt64(VmValue::NullTag)); break;
        case Op::LoadBool: Write(I.A, B.getInt64(VmValue::BoolTag | I.BC.B)); break;
        case Op::Clear:
            if (I.BC.B - I.A > 32) { B.CreateBr(Exit()); break; }
            for (unsigned N = I.A; N <= I.BC.B; ++N) Write(N, B.getInt64(VmValue::NullTag));
            break;
        case Op::Add: case Op::Sub: case Op::Mul: case Op::Div:
        case Op::AddConst: case Op::SubConst: case Op::MulConst: {
            auto L = Number(I.BC.B);
            auto R = Info.Sites[Pc].ConstantOperand ? NumericConstant(I.BC.C) : Number(I.BC.C);
            V* Result;
            if (OpCode == Op::Add || OpCode == Op::AddConst) Result = B.CreateFAdd(L, R);
            else if (OpCode == Op::Sub || OpCode == Op::SubConst) Result = B.CreateFSub(L, R);
            else if (OpCode == Op::Mul || OpCode == Op::MulConst) Result = B.CreateFMul(L, R);
            else {
                Guard(B.CreateFCmpONE(R, llvm::ConstantFP::get(B.getDoubleTy(), 0.0)));
                Result = B.CreateFDiv(L, R);
            }
            WriteNumber(I.A, Result);
            break;
        }
        case Op::Mod: case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::ShiftLeft: case Op::ShiftRight:
            NumericBinary(I);
            break;
        case Op::Negate: Write(I.A, Box(B.CreateFNeg(Number(I.BC.B)))); break;
        case Op::MinAssign: {
            auto L = Read(I.A), R = Read(I.BC.B);
            Write(I.A, B.CreateSelect(B.CreateFCmpOLT(Number(I.BC.B), Number(I.A)), R, L));
            break;
        }
        case Op::Equal: case Op::NotEqual: case Op::BranchEqual: case Op::BranchNotEqual: {
            bool Jumps = OpCode == Op::BranchEqual || OpCode == Op::BranchNotEqual;
            auto L = Read(Jumps ? I.A : I.BC.B), R = Read(Jumps ? I.BC.B : I.BC.C);
            auto Test = Equality(L, R);
            if (OpCode == Op::NotEqual || OpCode == Op::BranchNotEqual) Test = B.CreateNot(Test);
            if (Jumps) {
                // Apply operand releases before either successor observes the VM slots.
                if (!Guarded() && (I.Flags & Instruction::ReleaseA)) ReleaseReference(I.A, L);
                if (!Guarded() && (I.Flags & Instruction::ReleaseB)) ReleaseReference(I.BC.B, R);
                Branch(I.Flags & Instruction::Invert ? B.CreateNot(Test) : Test);
            } else Write(I.A, Boolean(Test));
            break;
        }
        case Op::Less: case Op::LessEqual: case Op::BranchLess: case Op::BranchLessConst: {
            bool Jumps = Info.Sites[Pc].Target != UINT32_MAX;
            auto L = Number(Jumps ? I.A : I.BC.B);
            auto R = OpCode == Op::BranchLessConst ? NumericConstant(I.BC.B) : Number(Jumps ? I.BC.B : I.BC.C);
            auto Test = OpCode == Op::LessEqual ? B.CreateFCmpOLE(L,R) : B.CreateFCmpOLT(L,R);
            if (Jumps) Branch(I.Flags & Instruction::Invert ? B.CreateNot(Test) : Test);
            else Write(I.A, Boolean(Test));
            break;
        }
        case Op::IncrementBranchLessConst: {
            auto Counter = Number(I.A);
            auto R = NumericConstant(I.BC.B);
            auto One = llvm::ConstantFP::get(B.getDoubleTy(), 1.0);
            if (Info.Sites[Pc].Target == Pc) {
                auto Start = B.GetInsertBlock();
                auto Loop = NewBlock(), Poll = NewBlock(), Suspend = NewBlock(), Done = NewBlock();
                B.CreateBr(Loop);
                B.SetInsertPoint(Loop);
                auto Induction = B.CreatePHI(B.getDoubleTy(), 2);
                Induction->addIncoming(Counter, Start);
                auto Next = B.CreateFAdd(Induction, One);
                B.CreateCondBr(B.CreateFCmpOLT(Next, R), Poll, Done);
                B.SetInsertPoint(Poll);
                auto Pending = B.CreateLoad(B.getInt8Ty(), CollectFlag(), true);
                B.CreateCondBr(B.CreateICmpNE(Pending, B.getInt8(0)), Suspend, Loop);
                Induction->addIncoming(Next, Poll);
                B.SetInsertPoint(Suspend);
                Write(I.A, B.CreateBitCast(Next, B.getInt64Ty()));
                ReturnPc();
                B.SetInsertPoint(Done);
                WriteNumber(I.A, Next);
            } else {
                auto Next = B.CreateFAdd(Counter, One);
                WriteNumber(I.A, Next);
                Branch(B.CreateFCmpOLT(Next, R));
            }
            break;
        }
        case Op::Jump: B.CreateBr(BranchTarget); break;
        case Op::JumpIfTrue: case Op::JumpIfFalse: {
            auto Bits = Checked(Read(I.A));
            if (!Guarded()) Guard(B.CreateICmpNE(B.CreateAnd(Bits, B.getInt64(~VmValue::Payload)), B.getInt64(VmValue::StringTag)));
            auto Truth = B.CreateAnd(B.CreateICmpNE(Bits,B.getInt64(VmValue::NullTag)),
                    B.CreateAnd(B.CreateICmpNE(Bits,B.getInt64(VmValue::BoolTag)), B.CreateICmpNE(Bits,B.getInt64(VmValue::ByteTag))));
            Truth = B.CreateAnd(Truth, B.CreateICmpNE(B.CreateShl(Bits, 1), B.getInt64(0)));
            Branch(OpCode == Op::JumpIfTrue ? Truth : B.CreateNot(Truth));
            break;
        }
        case Op::GetField: Write(I.A, LoadCell(FieldSlot(I), FieldTag())); break;
        case Op::SetField: {
            auto Slot = FieldSlot(I);
            auto Value = Read(I.A);
            StoreCell(Slot, Fast && NumericStore(Pc) ? Value : Checked(Value), FieldTag());
            WriteBarrier(I, Value);
            break;
        }
        case Op::GetIndex: case Op::GetIndexOffset:
            Write(I.A, LoadCell(ArraySlot(I))); break;
        case Op::SetIndex: {
            auto Slot = ArraySlot(I);
            auto Value = Checked(Read(I.A));
            StoreCell(Slot, Value);
            WriteBarrier(I, Value);
            break;
        }
        case Op::GetGlobal: Write(I.A, Fast ? Values.at(Pc) : LoadCell(GlobalSlot())); break;
        case Op::SetGlobal: {
            auto Bits = Read(I.A);
            Guard(B.CreateICmpULT(Bits, B.getInt64(VmValue::NativeTag)));
            StoreCell(GlobalSlot(), Bits);
            break;
        }
        case Op::Return: case Op::ReturnNull:
            if (Replay) B.CreateRet(OpCode == Op::Return ? Checked(Read(I.A)) : B.getInt64(VmValue::NullTag));
            else B.CreateBr(Exit());
            break;
        case Op::CheckType: if (!Guarded()) CheckType(I); break;
        case Op::ResolveMethod: ResolveMethod(I); break;
        case Op::Call: case Op::CallMethod: case Op::CallGlobal: EmitCall(I); break;
        case Op::MakeClosure: // Allocate and register the GC object at the VM safepoint.
        default: B.CreateBr(Exit()); break;
        }
    }
};

C* Data(llvm::Module& M, C* Init) {
    auto G = new llvm::GlobalVariable(M, Init->getType(), true, Internal, Init);
    G->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    return G;
}
C* Array(llvm::Module& M, llvm::Type* Element, const std::vector<C*>& Values) {
    return Data(M, llvm::ConstantArray::get(llvm::ArrayType::get(Element, Values.size()), Values));
}

void BuildModule(llvm::Module& M, const CompiledProgram& Program, std::string_view ModuleName, uint32_t TargetId) {
    IR B(M.getContext());
    auto P = B.getPtrTy();
    auto U32 = B.getInt32Ty();
    auto Entry = llvm::FunctionType::get(U32, {P,P,P,P,P,P,U32}, false);
    auto ReplayType = ReplaySignature(B);
    auto Binding = llvm::StructType::get(U32,U32,P,P);
    auto Image = llvm::StructType::get(P,P,P,P,P,U32,U32,U32);
    auto Header = llvm::StructType::get(U32,U32,U32,U32,U32,U32,P);
    std::vector<NativeBody> Bodies;
    std::unordered_multimap<const FunctionPrototype*, std::string> Names;
    std::vector<C*> Table;
    const auto& Pool = Program.Program->Constants;
    for (const auto& [Name, Id] : Program.Functions) Names.emplace(Pool.at(Id).Function.get(), Name);
    for (const auto& Class : Program.Program->Classes)
        for (const auto& [Name, Id] : Class.Methods) Names.emplace(Pool.at(Id).Function.get(), Name);
    for (uint32_t N = 0; N < Pool.size(); ++N) {
        if (Pool[N].Type != Feather::Constant::Kind::Function) continue;
        const auto& Body = *Pool[N].Function;
        auto F = llvm::Function::Create(Entry, Internal, Body.DebugName + ".native", M);
        auto Plan = Codegen::ClassifyReplay(Body, *Program.Program);
        auto Replay = Plan.Kind == Codegen::ReplayKind::None ? nullptr :
            llvm::Function::Create(ReplayType, Internal, Body.DebugName + ".replay", M);
        Bodies.push_back({Program, Body, F, Replay, std::move(Plan), static_cast<uint32_t>(Table.size())});
        Table.push_back(llvm::ConstantStruct::get(Binding, B.getInt32(N),
            B.getInt32(static_cast<uint32_t>(Body.Code.size())), F, Replay ? static_cast<C*>(Replay) : llvm::ConstantPointerNull::get(P)));
    }
    auto Bytes = SerializeProgram(Program);
    auto Symbols = SerializeSymbols(Program);
    auto Blob = [&](const auto& S) { return Data(M, llvm::ConstantDataArray::get(M.getContext(), llvm::ArrayRef<uint8_t>(S))); };
    auto Path = Data(M, llvm::ConstantDataArray::getString(M.getContext(), ModuleName));
    auto Module = Data(M, llvm::ConstantStruct::get(Image, Path, llvm::ConstantPointerNull::get(P), Blob(Bytes), Blob(Symbols), Array(M, Binding, Table),
        B.getInt32(static_cast<uint32_t>(Bytes.size())), B.getInt32(static_cast<uint32_t>(Symbols.size())),
        B.getInt32(static_cast<uint32_t>(Table.size()))));
    ReplayFunctions Targets;
    for (const auto& Body : Bodies) if (Body.Replay) {
        auto [It, End] = Names.equal_range(&Body.Body);
        for (; It != End; ++It) Targets[It->second].push_back(&Body);
    }
    for (auto& Body : Bodies) {
        // Promote up to 24 hot virtual registers to SSA. Cold exits publish the incoming dirty set.
        Codegen::Analysis Info(Body.Body, *Body.Unit.Program, Codegen::Analysis::PromotionLimit);
        FunctionEmitter(Body, Targets, Info, false).Emit();
        if (Body.Replay) FunctionEmitter(Body, Targets, Info, true).Emit();
    }
    auto Descriptor = Data(M, llvm::ConstantStruct::get(Header, B.getInt32(Magic), B.getInt32(FormatVersion),
        B.getInt32(TargetId), B.getInt32(FeatherRuntimeAbiVersion), B.getInt32(sizeof(FeatherRuntimeAbi)),
        B.getInt32(1), Module));
    auto Query = llvm::Function::Create(llvm::FunctionType::get(P, false), llvm::GlobalValue::ExternalLinkage, "FeatherAotQueryModule", M);
    B.SetInsertPoint(Block::Create(M.getContext(), "entry", Query));
    B.CreateRet(Descriptor);
}
}

void EmitObject(const CompiledProgram& Program, std::string_view ModuleName, const std::filesystem::path& Path) {
    llvm::LLVMContext Context;
    llvm::Module M("feather", Context);
    auto Target = ConfigureTarget(M);
    BuildModule(M, Program, ModuleName, Target.Id);
    if (llvm::verifyModule(M, &llvm::errs())) throw std::runtime_error("invalid generated LLVM IR");
    llvm::PassBuilder Passes(Target.Machine.get());
    llvm::LoopAnalysisManager Loops;
    llvm::FunctionAnalysisManager Functions;
    llvm::CGSCCAnalysisManager Sccs;
    llvm::ModuleAnalysisManager Modules;
    Passes.registerLoopAnalyses(Loops);
    Passes.registerFunctionAnalyses(Functions);
    Passes.registerCGSCCAnalyses(Sccs);
    Passes.registerModuleAnalyses(Modules);
    Passes.crossRegisterProxies(Loops, Functions, Sccs, Modules);
    Passes.buildPerModuleDefaultPipeline(llvm::OptimizationLevel::O3).run(M, Modules);
    WriteObject(M, *Target.Machine, Path);
}
}
