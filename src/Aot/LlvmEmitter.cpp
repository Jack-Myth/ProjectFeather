#include "LlvmEmitter.hpp"
#include "Format.hpp"
#include "../Codegen/Analysis.hpp"
#include "../Vm/VmValue.hpp"
#include "Linker.hpp"
#include <llvm/IR/Constants.h>
#include <llvm/IR/IRBuilder.h>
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

struct NativeBody {
    const Script& Unit;
    const FunctionPrototype& Body;
    llvm::Function* Entry;
};

using LeafFunctions = std::unordered_map<std::string, std::vector<const NativeBody*>>;

class FunctionEmitter {
public:
    FunctionEmitter(const NativeBody& F, const LeafFunctions& Functions)
        : F(F), Functions(Functions), Info(F.Body), B(F.Entry->getContext()) {}
    void Emit() {
        auto Start = NewBlock();
        B.SetInsertPoint(Start);
        // Private scalar locations give mem2reg a single definition chain per slot.
        // Every entry PC imports the current VM window. Double-typed allocas
        // preserve all boxed bits through bitcasts and give loop PHIs an FP type.
        Locals.resize(F.Body.MaxRegisters);
        for (auto N : Info.HotRegisters) {
            Locals[N] = B.CreateAlloca(B.getDoubleTy());
            Write(N, B.CreateLoad(B.getInt64Ty(), Address(F.Entry->getArg(2), N)));
        }
        auto Invalid = NewBlock();
        llvm::IRBuilder<>(Invalid).CreateUnreachable();
        auto Switch = B.CreateSwitch(F.Entry->getArg(5), Invalid, static_cast<unsigned>(Info.Sites.size()));
        for (size_t N = 0; N < Info.Sites.size(); ++N) Blocks.push_back(NewBlock());
        auto ResumeCold = NewBlock();
        llvm::IRBuilder<>(ResumeCold).CreateRet(F.Entry->getArg(5));
        auto Region = Info.NumericRegions.begin();
        for (Pc = 0; Pc < Blocks.size(); ++Pc) {
            B.SetInsertPoint(Blocks[Pc]);
            Cold = nullptr;
            if (Region != Info.NumericRegions.end() && Pc == Region->End) ++Region;
            const bool Inside = Region != Info.NumericRegions.end() && Region->Begin <= Pc;
            // Only entry through the header establishes the numeric guards. A mid-region entry
            // returns its unexecuted PC with the original window intact.
            Switch->addCase(B.getInt32(Pc), Inside && Pc != Region->Begin ? ResumeCold : Blocks[Pc]);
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
            if (Info.Sites[Pc].LoopHeader) {
                auto Poll = B.CreateLoad(B.getInt8Ty(), F.Entry->getArg(4), true);
                Guard(B.CreateICmpEQ(Poll, B.getInt8(0)));
            }
            BranchTarget = nullptr;
            if (Info.Sites[Pc].Target != UINT32_MAX)
                BranchTarget = Active && Info.Sites[Pc].Target == Active->Begin ? LoopBody : Blocks[Info.Sites[Pc].Target];
            EmitSite(F.Body.Code[Pc]);
            if (!B.GetInsertBlock()->getTerminator()) {
                if (Active && Pc + 1 == Active->End) BoxResidents();
                if (Pc + 1 < Blocks.size()) B.CreateBr(Blocks[Pc+1]);
                else B.CreateUnreachable();
            }
        }
    }
private:
    const NativeBody& F;
    const LeafFunctions& Functions;
    Codegen::Analysis Info;
    IR B;
    std::vector<Block*> Blocks;
    std::vector<V*> Locals;
    const Codegen::NumericRegion* Active = nullptr;
    Block* LoopBody = nullptr;
    Block* BranchTarget = nullptr;
    Block* Cold = nullptr;
    uint32_t Pc = 0;
    Block* NewBlock() { return Block::Create(B.getContext(), {}, F.Entry); }
    Block* Exit() {
        if (!Cold) {
            Cold = NewBlock();
            IR::InsertPointGuard Restore(B);
            B.SetInsertPoint(Cold);
            ReturnPc();
        }
        return Cold;
    }
    void ReturnPc() {
        // The interpreter may observe any initialized slot at this exact PC.
        BoxResidents();
        for (auto N : Info.HotRegisters)
            B.CreateStore(Read(N), Address(F.Entry->getArg(2), N));
        B.CreateRet(B.getInt32(Pc));
    }
    void Guard(V* Ok) {
        auto Pass = NewBlock();
        B.CreateCondBr(Ok, Pass, Exit());
        B.SetInsertPoint(Pass);
    }
    V* Address(V* Base, uint32_t N) { return B.CreateConstGEP1_32(B.getInt64Ty(), Base, N); }
    V* Read(unsigned N) {
        if (Locals[N]) return B.CreateBitCast(B.CreateLoad(B.getDoubleTy(), Locals[N]), B.getInt64Ty());
        return B.CreateLoad(B.getInt64Ty(), Address(F.Entry->getArg(2), N));
    }
    void Write(unsigned N, V* Bits) {
        if (Locals[N]) B.CreateStore(B.CreateBitCast(Bits, B.getDoubleTy()), Locals[N]);
        else B.CreateStore(Bits, Address(F.Entry->getArg(2), N));
    }
    V* Constant(uint32_t N) {
        const auto& K = F.Unit.Program.Program->Constants[N];
        if (K.Type == Feather::Constant::Kind::Number) return B.getInt64(VmValue::FromNumber(K.Numeric).Bits);
        if (K.Type == Feather::Constant::Kind::Byte) return B.getInt64(VmValue::FromByte(K.ByteValue).Bits);
        return B.CreateLoad(B.getInt64Ty(), Address(F.Entry->getArg(3), N));
    }
    V* Checked(V* Bits) {
        Guard(B.CreateICmpULT(Bits, B.getInt64(VmValue::RaisedTag)));
        return Bits;
    }
    V* Number(V* Bits) {
        if (!Active) Guard(B.CreateICmpULT(Bits, B.getInt64(VmValue::NullTag)));
        return B.CreateBitCast(Bits, B.getDoubleTy());
    }
    V* NumericConstant(unsigned N) {
        const auto& K = F.Unit.Program.Program->Constants[N];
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
        B.CreateCondBr(Taken, MaterializedEdge(BranchTarget), MaterializedEdge(Blocks.at(Pc+1)));
    }
    V* LeafTarget(V* Callable, V* Arity) {
        auto P = B.getPtrTy();
        auto Target = LoadAt(F.Entry->getArg(0), offsetof(FeatherRuntimeAbi, LeafTarget), P);
        auto Type = llvm::FunctionType::get(P, {P, B.getInt64Ty(), B.getInt32Ty()}, false);
        auto Call = B.CreateCall(Type, Target, {F.Entry->getArg(1), Callable, Arity});
        // This lookup only reads callable metadata. In particular it cannot
        // invalidate field guards, relocate registers or service a safepoint.
        Call->setOnlyReadsMemory();
        Call->setDoesNotThrow();
        return Call;
    }
    V* Offset(V* P, size_t Bytes) { return B.CreateConstGEP1_64(B.getInt8Ty(), P, Bytes); }
    V* LoadAt(V* P, size_t Bytes, llvm::Type* Type) { return B.CreateLoad(Type, Offset(P, Bytes)); }
    V* Site(size_t Member, size_t Stride) {
        return Offset(LoadAt(F.Entry->getArg(7), Member, B.getPtrTy()), Pc * Stride);
    }
    V* Layout(size_t Member) {
        auto Offsets = LoadAt(F.Entry->getArg(0), offsetof(FeatherRuntimeAbi, ObjectOffsets), B.getPtrTy());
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
        auto Cell = B.CreateLoad(B.getPtrTy(), Site(offsetof(FeatherAotSites, Globals), sizeof(void*)));
        Guard(B.CreateIsNotNull(Cell));
        return Cell;
    }
    V* FieldSlot(const Instruction& I) {
        auto Object = Receiver(Read(I.BC.B));
        auto Cache = Site(offsetof(FeatherAotSites, Fields), sizeof(FeatherFieldSite));
        auto Shape = B.CreateLoad(B.getPtrTy(), Cache);
        Guard(B.CreateIsNotNull(Shape));
        Guard(B.CreateICmpEQ(Shape, B.CreateLoad(B.getPtrTy(), ObjectField(Object, offsetof(FeatherObjectOffsets, Shape)))));
        auto Capacity = B.CreateLoad(B.getInt64Ty(), ObjectField(Object, offsetof(FeatherObjectOffsets, Capacity)));
        Guard(B.CreateICmpEQ(Capacity, B.CreateZExt(Layout(offsetof(FeatherObjectOffsets, InlineCount)), B.getInt64Ty())));
        if (I.Code == Op::SetField) {
            auto Mask = LoadAt(Cache, offsetof(FeatherFieldSite, Types), B.getInt8Ty());
            auto Numeric = B.CreateICmpULT(Read(I.A), B.getInt64(VmValue::NullTag));
            Guard(B.CreateOr(B.CreateICmpEQ(Mask, B.getInt8(255)), B.CreateAnd(Numeric,
                B.CreateICmpNE(B.CreateAnd(Mask,B.getInt8(1u << unsigned(ValueType::Number))), B.getInt8(0)))));
        }
        auto Index = LoadAt(Cache, offsetof(FeatherFieldSite, Slot), B.getInt32Ty());
        return B.CreateGEP(B.getInt64Ty(), ObjectField(Object, offsetof(FeatherObjectOffsets, Inline)), B.CreateZExt(Index,B.getInt64Ty()));
    }
    V* ArraySlot(const Instruction& I) {
        auto Object = Receiver(Read(I.BC.B));
        Guard(B.CreateICmpNE(B.CreateLoad(B.getInt8Ty(), ObjectField(Object, offsetof(FeatherObjectOffsets, Indexed))), B.getInt8(0)));
        auto Key = Number(Read(I.BC.C));
        if (I.Code == Op::GetIndexOffset && I.Flags)
            Key = B.CreateFAdd(Key, llvm::ConstantFP::get(B.getDoubleTy(), std::bit_cast<int8_t>(I.Flags)));
        auto Count = B.CreateLoad(B.getInt64Ty(), ObjectField(Object, offsetof(FeatherObjectOffsets, Count)));
        Guard(B.CreateFCmpOGE(Key, llvm::ConstantFP::get(B.getDoubleTy(), 0.0)));
        Guard(B.CreateFCmpOLT(Key, B.CreateSIToFP(Count, B.getDoubleTy())));
        auto Index = B.CreateFPToSI(Key, B.getInt64Ty());
        Guard(B.CreateFCmpOEQ(B.CreateSIToFP(Index, B.getDoubleTy()), Key));
        auto Data = B.CreateLoad(B.getPtrTy(), ObjectField(Object, offsetof(FeatherObjectOffsets, Data)));
        return B.CreateGEP(B.getInt64Ty(), Data, Index);
    }
    void ResolveMethod(const Instruction& I) {
        auto Self = Read(I.BC.B);
        auto Object = Receiver(Self);
        auto Shape = B.CreateLoad(B.getPtrTy(), ObjectField(Object, offsetof(FeatherObjectOffsets, Shape)));
        auto Indexed = B.CreateLoad(B.getInt8Ty(), ObjectField(Object, offsetof(FeatherObjectOffsets, Indexed)));
        Guard(B.CreateOr(B.CreateIsNotNull(Shape), B.CreateICmpNE(Indexed, B.getInt8(0))));
        auto ReceiverKey = B.CreateSelect(B.CreateIsNotNull(Shape), Shape,
            LoadAt(F.Entry->getArg(7), offsetof(FeatherAotSites, ArrayReceiver), B.getPtrTy()));
        auto Cache = Site(offsetof(FeatherAotSites, Methods), 4 * sizeof(FeatherMethodEntry));
        Guard(B.CreateICmpEQ(ReceiverKey, B.CreateLoad(B.getPtrTy(), Cache)));
        Write(I.A + 1, Self);
        Write(I.A, LoadAt(Cache, offsetof(FeatherMethodEntry, Target), B.getInt64Ty()));
    }
    void CheckType(const Instruction& I) {
        const auto& Name = F.Unit.Program.Program->Constants[I.Bx].Text;
        auto Input = Read(I.A);
        if (Name.empty() || Name == "dynamic") { Checked(Input); return; }
        if (Name == "number") { Number(Input); return; }
        auto Object = Receiver(Input);
        auto Cache = Site(offsetof(FeatherAotSites, Fields), sizeof(FeatherFieldSite));
        auto Shape = B.CreateLoad(B.getPtrTy(), Cache);
        Guard(B.CreateIsNotNull(Shape));
        Guard(B.CreateICmpEQ(Shape, B.CreateLoad(B.getPtrTy(), ObjectField(Object, offsetof(FeatherObjectOffsets, Shape)))));
    }
    void EmitCall(const Instruction& I) {
        // Name-based speculation must guard the actual VM-local callable. Globals
        // can be rebound, namespaces can alias exports, and methods can dispatch.
        std::string Name;
        const bool Global = I.Code == Op::CallGlobal;
        const bool Method = I.Code == Op::CallMethod;
        const unsigned Base = Global ? I.A : I.BC.B;
        if (Global) Name = F.Unit.Program.Program->Constants[I.BC.B].Text;
        else for (uint32_t N = Pc; N > 0 && Pc - N < 16; --N) {
            const auto& Load = F.Body.Code[N-1];
            if (Load.A != Base) continue;
            if (Load.Code == Op::GetGlobal) Name = F.Unit.Program.Program->Constants[Load.Bx].Text;
            if (Load.Code == Op::ResolveMethod || Load.Code == Op::GetField)
                Name = F.Unit.Program.Program->Constants[Load.BC.C].Text;
            break;
        }
        std::vector<const NativeBody*> Candidates;
        auto Found = Functions.find(Name);
        if (Found != Functions.end()) for (auto Target : Found->second) {
            if (Target->Body.ParameterCount == I.BC.C || (Method && Target->Body.ParameterCount == I.BC.C + 1u))
                Candidates.push_back(Target);
        }
        if (Candidates.empty() || F.Body.MaxRegisters - Base > 64) { B.CreateBr(Exit()); return; }
        Guard(B.CreateICmpULT(F.Entry->getArg(6), B.getInt32(1024)));
        auto Callable = Global ? B.CreateLoad(B.getInt64Ty(), GlobalSlot()) : Read(Base);
        V* Arity = B.getInt32(I.BC.C);
        if (Method) {
            auto Field = B.CreateICmpEQ(Callable, B.getInt64(VmValue::NullTag));
            Callable = B.CreateSelect(Field, Read(Base + 1), Callable);
            Arity = B.CreateSelect(Field, Arity, B.getInt32(I.BC.C + 1u));
        }
        auto CalleeSites = LeafTarget(Callable, Arity);
        Guard(B.CreateIsNotNull(CalleeSites));
        auto Target = LoadAt(CalleeSites, offsetof(FeatherAotSites, Entry), B.getPtrTy());
        for (auto Candidate : Candidates) {
            const auto Count = Candidate->Body.ParameterCount;
            const auto First = Base + unsigned(!Global) + unsigned(Method && Count == I.BC.C);
            auto Match = NewBlock(), Miss = NewBlock();
            B.CreateCondBr(B.CreateICmpEQ(Target, Candidate->Entry), Match, Miss);
            B.SetInsertPoint(Match);
            llvm::IRBuilder<> Prologue(&F.Entry->getEntryBlock(), F.Entry->getEntryBlock().begin());
            auto Window = Prologue.CreateAlloca(B.getInt64Ty(), B.getInt32(std::max(1u, Candidate->Body.MaxRegisters)));
            for (uint32_t N = 0; N < Candidate->Body.MaxRegisters; ++N)
                B.CreateStore(N < Count ? Read(First + N) : B.getInt64(VmValue::NullTag), Address(Window, N));
            auto Result = B.CreateCall(Candidate->Entry, {F.Entry->getArg(0), F.Entry->getArg(1), Window,
                F.Entry->getArg(3), F.Entry->getArg(4), B.getInt32(0), F.Entry->getArg(6), CalleeSites});
            Result->addFnAttr(llvm::Attribute::AlwaysInline);
            Guard(B.CreateICmpEQ(Result, B.getInt32(static_cast<uint32_t>(Candidate->Body.Code.size()-1))));
            const auto& Ret = Candidate->Body.Code.back();
            auto Value = Ret.Code == Op::Return ? Checked(B.CreateLoad(B.getInt64Ty(), Address(Window, Ret.A))) :
                                                  B.getInt64(VmValue::NullTag);
            for (uint32_t N = Base; N < F.Body.MaxRegisters; ++N) Write(N, B.getInt64(VmValue::NullTag));
            if (!(I.Flags & Instruction::Discard)) Write(I.A, Value);
            B.CreateBr(Blocks.at(Pc+1));
            B.SetInsertPoint(Miss);
        }
        B.CreateBr(Exit());
    }
    void EmitSite(const Instruction& I) {
        auto OpCode = I.Code;
        switch (OpCode) {
        case Op::Move:
            if (Active) WriteNumber(I.A, Number(Read(I.BC.B)));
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
            auto L = Number(Read(I.BC.B));
            auto R = Info.Sites[Pc].ConstantOperand ? NumericConstant(I.BC.C) : Number(Read(I.BC.C));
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
        case Op::Negate: Write(I.A, Box(B.CreateFNeg(Number(Read(I.BC.B))))); break;
        case Op::MinAssign: {
            auto L = Read(I.A), R = Read(I.BC.B);
            Write(I.A, B.CreateSelect(B.CreateFCmpOLT(Number(R), Number(L)), R, L));
            break;
        }
        case Op::Equal: case Op::NotEqual: case Op::Less: case Op::LessEqual:
        case Op::BranchEqual: case Op::BranchNotEqual: case Op::BranchLess: case Op::BranchLessConst: {
            bool Jumps = Info.Sites[Pc].Target != UINT32_MAX;
            auto L = Number(Read(Jumps ? I.A : I.BC.B));
            auto R = OpCode == Op::BranchLessConst ? NumericConstant(I.BC.B) : Number(Read(Jumps ? I.BC.B : I.BC.C));
            V* Test;
            if (OpCode == Op::Equal || OpCode == Op::BranchEqual) Test = B.CreateFCmpOEQ(L,R);
            else if (OpCode == Op::NotEqual || OpCode == Op::BranchNotEqual) Test = B.CreateFCmpUNE(L,R);
            else if (OpCode == Op::LessEqual) Test = B.CreateFCmpOLE(L,R);
            else Test = B.CreateFCmpOLT(L,R);
            if (Jumps) Branch(I.Flags & Instruction::Invert ? B.CreateNot(Test) : Test);
            else Write(I.A, Boolean(Test));
            break;
        }
        case Op::IncrementBranchLessConst: {
            auto Counter = Number(Read(I.A));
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
                auto Pending = B.CreateLoad(B.getInt8Ty(), F.Entry->getArg(4), true);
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
        case Op::Jump: B.CreateBr(Blocks.at(Info.Sites[Pc].Target)); break;
        case Op::JumpIfTrue: case Op::JumpIfFalse: {
            auto Bits = Checked(Read(I.A));
            Guard(B.CreateICmpNE(B.CreateAnd(Bits, B.getInt64(~VmValue::Payload)), B.getInt64(VmValue::StringTag)));
            auto Truth = B.CreateAnd(B.CreateICmpNE(Bits,B.getInt64(VmValue::NullTag)),
                    B.CreateAnd(B.CreateICmpNE(Bits,B.getInt64(VmValue::BoolTag)), B.CreateICmpNE(Bits,B.getInt64(VmValue::ByteTag))));
            Truth = B.CreateAnd(Truth, B.CreateICmpNE(B.CreateShl(Bits, 1), B.getInt64(0)));
            Branch(OpCode == Op::JumpIfTrue ? Truth : B.CreateNot(Truth));
            break;
        }
        case Op::GetField: Write(I.A, Checked(B.CreateLoad(B.getInt64Ty(), FieldSlot(I)))); break;
        case Op::SetField: B.CreateStore(Checked(Read(I.A)), FieldSlot(I)); break;
        case Op::GetIndex: case Op::GetIndexOffset:
            Write(I.A, Checked(B.CreateLoad(B.getInt64Ty(), ArraySlot(I)))); break;
        case Op::SetIndex: B.CreateStore(Checked(Read(I.A)), ArraySlot(I)); break;
        case Op::GetGlobal: Write(I.A, Checked(B.CreateLoad(B.getInt64Ty(), GlobalSlot()))); break;
        case Op::SetGlobal: {
            auto Bits = Read(I.A);
            Guard(B.CreateICmpULT(Bits, B.getInt64(VmValue::NativeTag)));
            B.CreateStore(Bits, GlobalSlot());
            break;
        }
        case Op::CheckType: CheckType(I); break;
        case Op::ResolveMethod: ResolveMethod(I); break;
        case Op::Call: case Op::CallMethod: case Op::CallGlobal: EmitCall(I); break;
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

void BuildModule(llvm::Module& M, std::span<const Script> Scripts, bool Standalone, uint32_t TargetId) {
    IR B(M.getContext());
    auto P = B.getPtrTy();
    auto U32 = B.getInt32Ty();
    auto Entry = llvm::FunctionType::get(U32, {P,P,P,P,P,U32,U32,P}, false);
    auto Binding = llvm::StructType::get(U32,U32,P);
    auto Image = llvm::StructType::get(P,P,P,P,P,U32,U32,U32);
    auto Header = llvm::StructType::get(U32,U32,U32,U32,U32,U32,P);
    std::vector<NativeBody> Bodies;
    std::unordered_multimap<const FunctionPrototype*, std::string> Names;
    std::vector<C*> Modules;
    for (const auto& Script : Scripts) {
        std::vector<C*> Table;
        const auto& Pool = Script.Program.Program->Constants;
        for (const auto& [Name, Id] : Script.Program.Functions) Names.emplace(Pool.at(Id).Function.get(), Name);
        for (const auto& Class : Script.Program.Program->Classes)
            for (const auto& [Name, Id] : Class.Methods) Names.emplace(Pool.at(Id).Function.get(), Name);
        for (uint32_t N = 0; N < Pool.size(); ++N) {
            if (Pool[N].Type != Feather::Constant::Kind::Function) continue;
            const auto& Body = *Pool[N].Function;
            auto F = llvm::Function::Create(Entry, Internal, Body.DebugName + ".native", M);
            // Each region receives a disjoint register window and immutable constants.
            F->addParamAttr(2, llvm::Attribute::NoAlias);
            // Constants and the site descriptor are separate runtime allocations.
            // Cache cells and heap objects reached through them may still alias.
            for (unsigned Arg : {3u, 7u}) {
                F->addParamAttr(Arg, llvm::Attribute::NoAlias);
                F->addParamAttr(Arg, llvm::Attribute::ReadOnly);
            }
            Bodies.push_back({Script, Body, F});
            Table.push_back(llvm::ConstantStruct::get(Binding, B.getInt32(N),
                B.getInt32(static_cast<uint32_t>(Body.Code.size())), F));
        }
        auto Bytes = SerializeProgram(Script.Program);
        auto Symbols = SerializeSymbols(Script.Program);
        auto Blob = [&](const auto& S) { return Data(M, llvm::ConstantDataArray::get(M.getContext(), llvm::ArrayRef<uint8_t>(S))); };
        auto Path = Data(M, llvm::ConstantDataArray::getString(M.getContext(), Script.Path));
        auto ImportName = Data(M, llvm::ConstantDataArray::getString(M.getContext(), Script.ImportName));
        Modules.push_back(llvm::ConstantStruct::get(Image, Path, ImportName, Blob(Bytes), Blob(Symbols), Array(M, Binding, Table),
            B.getInt32(static_cast<uint32_t>(Bytes.size())), B.getInt32(static_cast<uint32_t>(Symbols.size())),
            B.getInt32(static_cast<uint32_t>(Table.size()))));
    }
    LeafFunctions Leaves;
    for (const auto& Body : Bodies) if (Codegen::ReplayableLeaf(Body.Body, *Body.Unit.Program.Program)) {
        auto [It, End] = Names.equal_range(&Body.Body);
        for (; It != End; ++It) Leaves[It->second].push_back(&Body);
    }
    for (auto& Body : Bodies) FunctionEmitter(Body, Leaves).Emit();
    auto Descriptor = Data(M, llvm::ConstantStruct::get(Header, B.getInt32(Magic), B.getInt32(FormatVersion),
        B.getInt32(TargetId), B.getInt32(1), B.getInt32(sizeof(FeatherRuntimeAbi)),
        B.getInt32(static_cast<uint32_t>(Modules.size())), Array(M, Image, Modules)));
    if (Standalone) {
        auto Startup = M.getOrInsertFunction("FeatherAotMain", llvm::FunctionType::get(U32, {P}, false));
        auto Main = llvm::Function::Create(llvm::FunctionType::get(U32, false), llvm::GlobalValue::ExternalLinkage, "main", M);
        B.SetInsertPoint(Block::Create(M.getContext(), "entry", Main));
        B.CreateRet(B.CreateCall(Startup, {Descriptor}));
    } else {
        auto Query = llvm::Function::Create(llvm::FunctionType::get(P, false), llvm::GlobalValue::ExternalLinkage, "FeatherAotQueryModule", M);
        B.SetInsertPoint(Block::Create(M.getContext(), "entry", Query));
        B.CreateRet(Descriptor);
    }
}
}

void EmitObject(std::span<const Script> Scripts, const std::filesystem::path& Path, bool Standalone) {
    llvm::LLVMContext Context;
    llvm::Module M("feather", Context);
    auto Target = ConfigureTarget(M, Standalone);
    BuildModule(M, Scripts, Standalone, Target.Id);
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
