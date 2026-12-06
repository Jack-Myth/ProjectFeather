#include "../ForeignAbi.hpp"
#include "LlvmEmitter.h"
#include "Format.h"
#include "Linker.h"
#include "../Bytecode/Instruction.h"
#include "../Codegen/Ir.h"
#include "../Codegen/Sites.h"
#include "../Codegen/BoxedType.hpp"
#include <algorithm>
#include <bit>
#include <llvm/IR/Constants.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Target/TargetMachine.h>

namespace Feather::Aot {
namespace {
using namespace Codegen;
using IR = llvm::IRBuilder<>;
using V = llvm::Value;
using Block = llvm::BasicBlock;
using C = llvm::Constant;
using K = IrOp;
constexpr auto Internal = llvm::GlobalValue::InternalLinkage;

struct FunctionEmitter {
    const FunctionIR& F;
    llvm::Function& Entry;
    const std::vector<llvm::Function*>& DirectEntries;
    bool Fast;
    IR B;
    bool KnownClear = Fast && !MayCollectOnDirectPath(F);
    V* ClearFlag() { return KnownClear ? B.getTrue() : B.CreateIsNull(Load(Arg(3), B.getInt8Ty())); }
    std::vector<Block*> Blocks, Cold;
    std::vector<V*> Values;
    V *Window, *Scratch, *Next, *RootRecord, *ConcatParts;
    V* DirectContext = nullptr;
    V* SavedArgs[7]{};
    V* Arg(unsigned J) { return SavedArgs[J]; }
    Block* Transfer;
    llvm::PHINode* IncomingPc;
    std::vector<llvm::PHINode*> Actuals;
    llvm::MDNode *MetadataTag, *ValueTag;
    std::map<unsigned, llvm::MDNode*> Fields;
    std::map<std::pair<ValueId, unsigned>, V*> Projections;
    llvm::MDNode* CellType;

    Block* NewBlock(llvm::StringRef Name = {}) { return Block::Create(B.getContext(), Name, &Entry); }
    llvm::Type* Type(Repr R) {
        switch (R) {
        case Repr::Void:
            return B.getVoidTy();
        case Repr::F64:
            return B.getDoubleTy();
        case Repr::Bool:
            return B.getInt1Ty();
        case Repr::Ptr:
            return B.getPtrTy();
        default:
            return B.getInt64Ty();
        }
    }
    V* Addr(V* P, size_t Offset) { return B.CreateConstGEP1_64(B.getInt8Ty(), P, Offset); }
    V* Cell(V* Base, V* Index) { return B.CreateGEP(B.getInt64Ty(), Base, Index); }
    V* Cell(V* Base, unsigned Index) { return Cell(Base, B.getInt32(Index)); }
    V* Registers() { return B.CreateLoad(B.getPtrTy(), Window); }
    V* Load(V* Address, llvm::Type* T, llvm::MDNode* Tag = nullptr) {
        auto I = B.CreateLoad(T, Address);
        if (Tag) I->setMetadata(llvm::LLVMContext::MD_tbaa, Tag);
        return I;
    }
    V* At(V* Base, size_t Offset, llvm::Type* T) { return Load(Addr(Base, Offset), T, MetadataTag); }
    llvm::CallInst* Helper(size_t Offset, llvm::Type* Result, std::initializer_list<V*> Inputs) {
        std::vector<llvm::Type*> Types;
        for (auto A : Inputs) Types.push_back(A->getType());
        return B.CreateCall(llvm::FunctionType::get(Result, Types, false), At(Arg(0), Offset, B.getPtrTy()),
                            Inputs);
    }
    V* Box(ValueId Id) {
        auto V = Values.at(Id);
        switch (F.Nodes[Id].Type) {
        case Repr::F64:
            return B.CreateSelect(B.CreateFCmpUNO(V, V), B.getInt64(0x7ff8000000000000ULL),
                                  B.CreateBitCast(V, B.getInt64Ty()));
        case Repr::Bool:
            return B.CreateOr(B.CreateZExt(V, B.getInt64Ty()), B.getInt64(VmValue::BoolTag));
        case Repr::I64:
            if (F.Nodes[Id].Fact.Tag == Bytecode::Kind::Byte) return B.CreateOr(V, B.getInt64(VmValue::ByteTag));
            return B.CreateBitCast(B.CreateSIToFP(V, B.getDoubleTy()), B.getInt64Ty());
        case Repr::Boxed:
            return V;
        default:
            throw std::logic_error("invalid frame representation");
        }
    }
    void Spill(V* Base, const FrameState& S) {
        for (auto& Slot : S.Slots) {
            if (Slot.Home) continue;
            auto Bits = Box(Slot.Value);
            if (Slot.Present != NoId) Bits = B.CreateSelect(Values[Slot.Present], Bits, B.getInt64(VmValue::NullTag));
            B.CreateStore(Bits, Cell(Base, Slot.Register));
        }
    }
    void Pack(const std::vector<ValueId>& Input) {
        for (unsigned J = 0; J < Input.size(); ++J) B.CreateStore(Box(Input[J]), Cell(Scratch, J));
    }
    void Continue(V* Ok, Block* Fail) {
        auto Success = NewBlock();
        B.CreateCondBr(Ok, Success, Fail, llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
        B.SetInsertPoint(Success);
    }
    unsigned Publish(StateId Id) {
        std::vector<const FrameState*> Chain;
        for (auto S = Id; S != NoId; S = F.States.at(S).Caller) Chain.push_back(&F.States[S]);
        std::ranges::reverse(Chain);
        V* Base = Registers();
        Spill(Base, *Chain.front());
        for (size_t J = 1; J < Chain.size(); ++J) {
            const auto& Child = *Chain[J];
            Pack(Child.Arguments);
            Base = Helper(offsetof(FeatherRuntimeAbi, RestoreInline), B.getPtrTy(),
                          {Arg(4), B.getInt32(Chain[J - 1]->Pc), B.getInt32(Child.Function), Scratch,
                           B.getInt32(static_cast<unsigned>(Child.Arguments.size()))});
            Continue(B.CreateIsNotNull(Base), Transfer);
            Spill(Base, Child);
        }
        return static_cast<unsigned>(Chain.size() - 1);
    }
    V* Depth() {
        return Fast ? Entry.getArg(1) : At(Arg(4), offsetof(FeatherNativeActivation, DepthBudget), B.getInt32Ty());
    }
    void SaveFrames(StateId Id) {
        for (auto S = Id; S != NoId; S = F.States[S].Caller) {
            auto& State = F.States[S];
            const auto& Body = *F.Owner->Constants[State.Function].Function;
            const unsigned Count = State.Caller == NoId ? Body.ParameterCount : unsigned(State.Arguments.size());
            auto Buffer = Helper(offsetof(FeatherRuntimeAbi, BeginDirectExit), B.getPtrTy(),
                                 {Arg(4), B.getInt32(State.Function), B.getInt32(State.Pc),
                                  B.getInt32(Count), B.getInt32(Body.MaxRegisters)});
            Continue(B.CreateIsNotNull(Buffer),Transfer);
            for (unsigned J = 0; J < Count; ++J) {
                auto Bits = State.Caller == NoId ? static_cast<V*>(Actuals[J]) : Box(State.Arguments[J]);
                B.CreateStore(Bits, Cell(Buffer, J));
            }
            auto Window = Cell(Buffer,Count);
            Spill(Window,State);
        }
        B.CreateRet(B.getInt64(UINT64_MAX));
    }
    void ExitState(StateId Id) {
        if (Fast) { SaveFrames(Id); return; }
        unsigned Frames = Publish(Id);
        auto Pc = B.getInt32(F.States[Id].Pc);
        if (Frames == 0)
            B.CreateRet(Pc);
        else
            B.CreateRet(Helper(offsetof(FeatherRuntimeAbi, ResumeAt), B.getInt32Ty(), {Arg(4), Pc}));
    }
    Block* ExitBlock(StateId S) {
        auto& Exit = Cold.at(S);
        if (!Exit) {
            IR::InsertPointGuard Save(B);
            Exit = NewBlock("deopt");
            B.SetInsertPoint(Exit);
            ExitState(S);
        }
        return Exit;
    }
    V* Object(V* Bits) { return B.CreateIntToPtr(B.CreateAnd(Bits, B.getInt64(VmValue::Payload)), B.getPtrTy()); }
    V* Tagged(V* Bits, uint64_t Tag) { return B.CreateICmpEQ(B.CreateLShr(Bits, 48), B.getInt64(Tag >> 48)); }
    V* LayoutField(V* Base, size_t Member) {
        auto Offsets = At(Arg(0), offsetof(FeatherRuntimeAbi, ObjectOffsets), B.getPtrTy());
        return B.CreateGEP(B.getInt8Ty(), Base, B.CreateZExt(At(Offsets, Member, B.getInt32Ty()), B.getInt64Ty()));
    }
    V* ObjectField(V* Bits, size_t Member) { return LayoutField(Object(Bits), Member); }
    V* Field(V* Bits, size_t Member, llvm::Type* T) { return Load(ObjectField(Bits, Member), T, MetadataTag); }
    V* Sites(unsigned Function) {
        auto S = Arg(1);
        if (Function == F.Function) return S;
        return Load(Cell(At(S, offsetof(SiteView, Functions), B.getPtrTy()), Function), B.getPtrTy(), MetadataTag);
    }
    V* Cache(const IrNode& N) {
        auto P = At(Sites(N.Function), offsetof(SiteView, Shapes), B.getPtrTy());
        return Addr(P, N.Pc * sizeof(ShapeSite));
    }
    llvm::MDNode* FieldTag(unsigned Key) {
        if (!Fields.contains(Key)) {
            llvm::MDBuilder MD(B.getContext());
            auto Field = MD.createTBAAScalarTypeNode("field." + std::to_string(Key), CellType);
            Fields[Key] = MD.createTBAAStructTagNode(Field, Field, 0);
        }
        return Fields[Key];
    }
    V* Step(const IrNode& N, bool Poll = false) {
        const auto& S = F.States.at(N.State);
        if (Fast) {
            B.CreateBr(ExitBlock(N.State));
            B.SetInsertPoint(NewBlock());
            return N.Type == Repr::Void ? nullptr : llvm::PoisonValue::get(Type(N.Type));
        }
        unsigned Frames = Publish(N.State);
        Pack(N.Roots);
        auto W = Helper(offsetof(FeatherRuntimeAbi, StepState), B.getPtrTy(),
                        {Arg(4), B.getInt32(N.Pc), Scratch, B.getInt32(static_cast<unsigned>(N.Roots.size())),
                         B.getInt32(Poll), Next});
        Continue(B.CreateIsNotNull(W), Transfer);
        const auto& I = F.Owner->Constants[N.Function].Function->Code[N.Pc];
        V* Result = nullptr;
        if (!Poll && N.Type != Repr::Void) {
            Result = N.Type == Repr::Bool ? B.CreateICmpNE(Load(Next, B.getInt32Ty()), B.getInt32(N.Pc + 1))
                                          : Load(Cell(W, I.A), B.getInt64Ty());
            auto Capture = [&](unsigned Slot) {
                Projections[{static_cast<ValueId>(&N - F.Nodes.data()), Slot}] = Load(Cell(W, Slot), B.getInt64Ty());
            };
            if (I.Code == Op::CallForeign && I.Flags) {
                auto S = Foreign::ParseSignature(F.Owner->Constants[I.BC.B].Text);
                for (unsigned J = 0; J < S.Params.size(); ++J)
                    if (S.Params[J].ByRef) Capture(I.A + 1 + J);
            }
            if (Bytecode::Describe(I.Code).A == Bytecode::Role::PairDestination) Capture(I.A + 1u);
            if (N.Type == Repr::Bool && I.Flags & Instruction::ReleaseA) Capture(I.A);
            if (N.Type == Repr::Bool && I.Flags & Instruction::ReleaseB) Capture(I.BC.B);
        }
        if (Frames)
            W = Helper(offsetof(FeatherRuntimeAbi, ReleaseInline), B.getPtrTy(), {Arg(4), B.getInt32(Frames)});
        B.CreateStore(W, Window);
        return Result;
    }
    V* Stack(llvm::Type* T, unsigned Count = 1) {
        IR::InsertPointGuard Save(B);
        B.SetInsertPoint(&Entry.getEntryBlock(), Entry.getEntryBlock().begin());
        return B.CreateAlloca(T, B.getInt32(Count));
    }

    V* ReturnFits(unsigned Function, ValueId Input, V* Bits) {
        if (ProvenScalarReturn(F, Function, Input)) return B.getTrue();
        V* Ok = B.CreateICmpULT(Bits, B.getInt64(VmValue::RaisedTag));
        const auto& Name = F.Owner->Constants[Function].Function->ReturnType;
        if (Name.empty() || Name == "dynamic") return Ok;
        auto Check = At(Sites(Function), offsetof(SiteView, CheckReturn), B.getInt8Ty());
        auto Range = PrimitiveRange(Name);
        auto Fits = Range.Limit ? B.CreateICmpULT(B.CreateSub(Bits, B.getInt64(Range.First)),
                                                  B.getInt64(Range.Limit - Range.First))
                                : B.getFalse();
        return B.CreateAnd(Ok, B.CreateOr(B.CreateIsNull(Check), Fits));
    }
    void CheckCallArguments(const IrNode& N, unsigned TargetId) {
        const auto& I = F.Owner->Constants[N.Function].Function->Code[N.Pc];
        const auto& Target = *F.Owner->Constants[TargetId].Function;
        if ((I.Flags & Instruction::ArgumentsProven) || !Target.NeedsParameterCheck()) return;
        auto Args = CallArguments(F, N);
        for (unsigned J = 0; J < Target.ParameterTypes.size(); ++J) {
            if (J == 0 && (N.Op == K::CallVirtual || CallReceiverProven(F, N))) continue;
            auto Range = PrimitiveRange(Target.ParameterTypes[J]);
            auto Fits = Range.Limit ? B.CreateICmpULT(B.CreateSub(Values.at(Args[J]), B.getInt64(Range.First)),
                                                      B.getInt64(Range.Limit - Range.First)) : B.getFalse();
            Continue(Fits, ExitBlock(N.State));
        }
    }
    V* PushRoots(const IrNode& N) {
        if (N.Roots.empty()) return nullptr;
        Pack(N.Roots);
        auto Head = Addr(Arg(4), offsetof(FeatherNativeActivation, Roots));
        auto Parent = B.CreateLoad(B.getPtrTy(), Head);
        B.CreateStore(Parent, Addr(RootRecord, offsetof(FeatherRootSpan, Parent)));
        B.CreateStore(Scratch, Addr(RootRecord, offsetof(FeatherRootSpan, Values)));
        B.CreateStore(B.getInt32(unsigned(N.Roots.size())), Addr(RootRecord, offsetof(FeatherRootSpan, Count)));
        B.CreateStore(RootRecord, Head);
        return Parent;
    }
    void PopRoots(V* Parent) {
        if (Parent) B.CreateStore(Parent, Addr(Arg(4), offsetof(FeatherNativeActivation, Roots)));
    }
    V* Direct(const IrNode& N, unsigned TargetId) {
        auto& S = F.States[N.State];
        const auto& I = F.Owner->Constants[N.Function].Function->Code[N.Pc];
        const auto& Target = *F.Owner->Constants[TargetId].Function;
#ifndef FEATHER_TYPE_CONTRACTS
        if (I.Flags & Instruction::Tail && TargetId == F.Function && S.Caller == NoId && I.Code == Op::CallDirect &&
            Target.ParameterCount == N.Inputs.size() && F.Owner->Verification(Target).AddressTaken.empty() &&
            (I.Flags & Instruction::ArgumentsProven || !Target.NeedsParameterCheck())) {
            auto Active = Arg(4);
            auto Reuse = Fast ? static_cast<V*>(B.getInt32(1))
                              : At(Active, offsetof(FeatherNativeActivation, TailReusable), B.getInt32Ty());
            auto Simple = At(Arg(1), offsetof(SiteView, SimpleArity), B.getInt8Ty());
            Continue(B.CreateAnd(B.CreateIsNotNull(Reuse), B.CreateIsNotNull(Simple)), ExitBlock(N.State));
            Continue(ClearFlag(), ExitBlock(N.State));
            if (Fast) {
                for (unsigned J = 0; J < N.Inputs.size(); ++J)
                    Actuals[J]->addIncoming(Box(N.Inputs[J]), B.GetInsertBlock());
            } else {
                auto W = Registers();
                for (unsigned J = 0; J < N.Inputs.size(); ++J)
                    B.CreateStore(Values[N.Inputs[J]], Cell(W, J));
            }
            IncomingPc->addIncoming(B.getInt32(0), B.GetInsertBlock());
            B.CreateBr(Blocks[0]);
            B.SetInsertPoint(NewBlock());
            return llvm::PoisonValue::get(B.getInt64Ty());
        }
#endif
        auto Actual = CallArguments(F, N);
        if (!DirectEntries[TargetId] || Target.ParameterCount != Actual.size() ||
            (I.Flags & Instruction::Tail) || (N.Op == K::CallDirect && !CanCallDirect(F, N)))
            return Step(N);
        CheckCallArguments(N, TargetId);
        auto Budget = Depth();
        auto Cost = B.getInt32(CallDepth(F, N.State));
        Continue(B.CreateAnd(B.CreateICmpUGE(Budget, B.getInt32(CallDepth(F, N.State) + MaxInlineDepth)), ClearFlag()),
                 ExitBlock(N.State));
        std::vector<V*> Args{DirectContext, B.CreateSub(Budget, Cost)};
        for (auto V : Actual)
            Args.push_back(Box(V));
        auto Parent = PushRoots(N);
        auto Bits = B.CreateCall(DirectEntries[TargetId], Args);
        PopRoots(Parent);
        auto Slow = NewBlock(), Done = NewBlock();
        B.CreateCondBr(B.CreateICmpEQ(Bits, B.getInt64(UINT64_MAX)), Slow, Done);
        B.SetInsertPoint(Slow);
        if (Fast)
            SaveFrames(N.State);
        else {
            Publish(N.State);
            B.CreateRet(Helper(offsetof(FeatherRuntimeAbi, ResumeDirect), B.getInt32Ty(), {Arg(4), B.getInt32(N.Pc)}));
        }
        B.SetInsertPoint(Done);
        return Bits;
    }

    V* CachedMethod(const IrNode& N, V* Key, Block* MissBlock) {
        auto P = B.getPtrTy();
        auto Cache = Addr(At(Sites(N.Function), offsetof(SiteView, Methods), P), N.Pc * sizeof(MethodSite));
        auto Hit = NewBlock();
        auto Target = llvm::PHINode::Create(P, PicEntries, "method", Hit);
        for (unsigned J = 0; J < PicEntries; ++J) {
            auto E = Addr(Cache, J * sizeof(MethodEntry));
            Target->addIncoming(E, B.GetInsertBlock());
            auto Miss = J + 1 == PicEntries ? MissBlock : NewBlock();
            B.CreateCondBr(B.CreateICmpEQ(Key, At(E, offsetof(MethodEntry, Receiver), P)), Hit, Miss);
            B.SetInsertPoint(Miss);
        }
        B.SetInsertPoint(Hit);
        return At(Target, offsetof(MethodEntry, Target), B.getInt64Ty());
    }

    V* Virtual(const IrNode& N) {
        const auto& Method = F.Owner->MethodRefs[N.Key].Name;
        std::vector<unsigned> Candidates;
        for (const auto& Class : F.Owner->Classes) {
            auto It = Class.Methods.find(Method);
            if (It == Class.Methods.end() || !DirectEntries[It->second]) continue;
            if (std::ranges::find(Candidates, It->second) == Candidates.end()) Candidates.push_back(It->second);
        }
        if (Candidates.empty() || Candidates.size() > PicEntries) return Step(N);
        auto Slow = NewBlock("virtual.slow"), Done = NewBlock();
        auto Self = Values[N.Inputs.front()];
        Continue(Tagged(Self, VmValue::ScriptTag), Slow);
        auto Shape = Field(Self, offsetof(FeatherObjectOffsets, Shape), B.getPtrTy());
        Continue(B.CreateIsNotNull(Shape), Slow);
        auto Target = CachedMethod(N, Shape, Slow);
        auto Result = llvm::PHINode::Create(B.getInt64Ty(), Candidates.size() + 1, "virtual.result", Done);
        for (unsigned Id : Candidates) {
            auto Match = NewBlock(), Other = Id == Candidates.back() ? Slow : NewBlock();
            auto Expected = Load(Cell(Arg(5), Id), B.getInt64Ty());
            B.CreateCondBr(B.CreateICmpEQ(Target, Expected), Match, Other);
            B.SetInsertPoint(Match);
            auto Bits = Direct(N, Id);
            Result->addIncoming(Bits, B.GetInsertBlock());
            B.CreateBr(Done);
            B.SetInsertPoint(Other);
        }
        auto Fallback = Step(N);
        Result->addIncoming(Fallback, B.GetInsertBlock());
        B.CreateBr(Done);
        B.SetInsertPoint(Done);
        return Result;
    }

    V* BoxedEqual(const IrNode& N, V* L, V* R, bool& ScalarOnly) {
        auto Left = F.Nodes[N.Inputs[0]].Fact.Tag, Right = F.Nodes[N.Inputs[1]].Fact.Tag;
        auto Valid = [&](V* S) { return B.CreateICmpULT(S, B.getInt64(VmValue::RaisedTag)); };
        // A literal null is already checked. The other operand may carry a pending error.
        const bool NullL = F.Nodes[N.Inputs[0]].Op == K::Null, NullR = F.Nodes[N.Inputs[1]].Op == K::Null;
        if (NullL || NullR) {
            Continue(Valid(NullL ? R : L), ExitBlock(N.State));
            return B.CreateICmpEQ(L, R);
        }

        bool StringL = Left == Bytecode::Kind::String, StringR = Right == Bytecode::Kind::String;
        if (!StringL && !StringR) {
            ScalarOnly = true;
            auto Numbers = B.CreateAnd(B.CreateICmpULT(L, B.getInt64(VmValue::NullTag)),
                                       B.CreateICmpULT(R, B.getInt64(VmValue::NullTag)));
            auto Booleans = B.CreateAnd(Tagged(L, VmValue::BoolTag), Tagged(R, VmValue::BoolTag));
            Continue(B.CreateOr(Numbers, Booleans), ExitBlock(N.State));
            // Emit integer identity first to preserve the x64 boxed-bool hot-loop schedule.
            auto SameBits = B.CreateICmpEQ(L, R);
            auto Floating = B.CreateFCmpOEQ(B.CreateBitCast(L, B.getDoubleTy()), B.CreateBitCast(R, B.getDoubleTy()));
            return B.CreateSelect(Numbers, Floating, SameBits);
        }
        auto Done = NewBlock(), Distinct = NewBlock(), Bytes = NewBlock();
        auto Result = llvm::PHINode::Create(B.getInt1Ty(), 3, "", Done);
        V* LS = StringL ? B.getTrue() : Tagged(L, VmValue::StringTag);
        V* RS = StringR ? B.getTrue() : Tagged(R, VmValue::StringTag);
        if (!StringL || !StringR)
            Continue(B.CreateAnd(Valid(L), Valid(R)), ExitBlock(N.State));
        auto Same = B.CreateICmpEQ(L, R);
        Result->addIncoming(Same, B.GetInsertBlock());
        B.CreateCondBr(B.CreateAnd(B.CreateAnd(LS, RS), B.CreateNot(Same)), Distinct, Done);
        B.SetInsertPoint(Distinct);
        auto Length = [&](V* S) { return Field(S, offsetof(FeatherObjectOffsets, StringLength), B.getInt64Ty()); };
        Result->addIncoming(B.getFalse(), Distinct);
        B.CreateCondBr(B.CreateICmpEQ(Length(L), Length(R)), Bytes, Done);
        B.SetInsertPoint(Bytes);
        auto Match = Helper(offsetof(FeatherRuntimeAbi, EqualStringBytes), B.getInt32Ty(), {L, R});
        Match->setOnlyReadsMemory();
        Match->setDoesNotThrow();
        Match->addFnAttr(llvm::Attribute::WillReturn);
        Result->addIncoming(B.CreateIsNotNull(Match), Bytes);
        B.CreateBr(Done);
        B.SetInsertPoint(Done);
        return Result;
    }

    V* ConvertibleInteger(V* X) {
        auto F64 = B.getDoubleTy();
        return B.CreateAnd(B.CreateFCmpOGT(X, llvm::ConstantFP::get(F64, -0x1p63)),
                           B.CreateFCmpOLT(X, llvm::ConstantFP::get(F64, 0x1p63)));
    }
    V* IntegerBits(V* X) {
        auto FastPath = NewBlock(), Slow = NewBlock(), Done = NewBlock();
        B.CreateCondBr(ConvertibleInteger(X), FastPath, Slow);
        B.SetInsertPoint(FastPath);
        auto Bits = B.CreateTrunc(B.CreateFPToSI(X, B.getInt64Ty()), B.getInt32Ty());
        B.CreateBr(Done);
        B.SetInsertPoint(Slow);
        auto Wrapped = Helper(offsetof(FeatherRuntimeAbi, IntegerBits), B.getInt32Ty(),
                              {B.CreateBitCast(X, B.getInt64Ty())});
        B.CreateBr(Done);
        B.SetInsertPoint(Done);
        auto Result = B.CreatePHI(B.getInt32Ty(), 2);
        Result->addIncoming(Bits, FastPath);
        Result->addIncoming(Wrapped, Slow);
        return B.CreateZExt(Result, B.getInt64Ty());
    }
    V* Remainder(V* X, V* Y) {
        auto U64 = B.getInt64Ty();
        auto F64 = B.getDoubleTy();
        auto Convert = NewBlock(), Integers = NewBlock(), Slow = NewBlock(), Done = NewBlock();
        B.CreateCondBr(B.CreateAnd(ConvertibleInteger(X), ConvertibleInteger(Y)), Convert, Slow);
        B.SetInsertPoint(Convert);
        auto L = B.CreateFPToSI(X, U64), R = B.CreateFPToSI(Y, U64);
        auto Exact = B.CreateAnd(B.CreateFCmpOEQ(X, B.CreateSIToFP(L, F64)),
                                 B.CreateFCmpOEQ(Y, B.CreateSIToFP(R, F64)));
        B.CreateCondBr(B.CreateAnd(Exact, B.CreateIsNotNull(R)), Integers, Slow);
        B.SetInsertPoint(Integers);
        auto Rem = B.CreateSRem(L, R);
        auto Sign = B.CreateAnd(B.CreateBitCast(X, U64), B.getInt64(UINT64_C(1) << 63));
        auto Value = B.CreateSelect(B.CreateIsNull(Rem), B.CreateBitCast(Sign, F64), B.CreateSIToFP(Rem, F64));
        B.CreateBr(Done);
        B.SetInsertPoint(Slow);
        auto General = B.CreateBitCast(Helper(offsetof(FeatherRuntimeAbi, Remainder), U64,
                                               {B.CreateBitCast(X, U64), B.CreateBitCast(Y, U64)}), F64);
        B.CreateBr(Done);
        B.SetInsertPoint(Done);
        auto Result = B.CreatePHI(F64, 2);
        Result->addIncoming(Value, Integers);
        Result->addIncoming(General, Slow);
        return Result;
    }
    V* ForeignCall(const IrNode& N) {
        using namespace Foreign;
        const auto& I = F.Owner->Constants[N.Function].Function->Code[N.Pc];
        auto S = ParseSignature(F.Owner->Constants[N.Key].Text);
        if (!S.Direct(I.Flags)) return Step(N);
        auto Guard = [&](V* Ok) { Continue(Ok, ExitBlock(N.State)); };
        auto P = B.getPtrTy();
        auto U64 = B.getInt64Ty();
        auto Double = B.getDoubleTy();
        auto CType = [&](Kind K) -> llvm::Type* {
            if (K == Kind::Void) return B.getVoidTy();
            if (K == Kind::Ptr || K == Kind::Utf8) return P;
            if (Floating(K)) return K == Kind::F32 ? B.getFloatTy() : Double;
            return B.getIntNTy(Width(K));
        };
        auto Site = Addr(At(Sites(N.Function), offsetof(SiteView, Foreign), P), sizeof(ForeignSite) * N.Key);
        auto EntryPoint = Values.at(N.Inputs.back());
        std::vector<V*> Args, Cells;
        std::vector<llvm::Type*> Types;
        for (unsigned J = 0; J < S.Params.size(); ++J) {
            auto K = S.Params[J].Base;
            V* Bits = Values.at(N.Inputs[J]);
            V* Raw;
            if (F.Nodes[N.Inputs[J]].Type == Repr::I64) Raw = B.CreateTruncOrBitCast(Bits, CType(K));
            else if (K == Kind::Ptr || K == Kind::Utf8) {
                auto Null = B.GetInsertBlock(), Check = NewBlock(), Done = NewBlock();
                B.CreateCondBr(B.CreateICmpEQ(Bits, B.getInt64(VmValue::NullTag)), Done, Check);
                B.SetInsertPoint(Check);
                V* Address;
                if (K == Kind::Utf8) {
                    Guard(Tagged(Bits, VmValue::StringTag));
                    Guard(B.CreateICmpEQ(Field(Bits, offsetof(FeatherObjectOffsets, StringNul), B.getInt8Ty()),
                                         B.getInt8(uint8_t(VmString::NulState::Absent))));
                    Address = Field(Bits, offsetof(FeatherObjectOffsets, StringData), P);
                } else {
                    Guard(Tagged(Bits, VmValue::NativeTag));
                    auto Slot = Field(Bits, offsetof(FeatherObjectOffsets, ForeignAddress), P);
                    Guard(B.CreateIsNotNull(Slot));
                    Address = B.CreateLoad(P, Slot);
                }
                auto Valid = B.GetInsertBlock();
                B.CreateBr(Done);
                B.SetInsertPoint(Done);
                auto Result = B.CreatePHI(P, 2);
                Result->addIncoming(llvm::ConstantPointerNull::get(P), Null);
                Result->addIncoming(Address, Valid);
                Raw = Result;
            } else {
                Guard(B.CreateICmpULT(Bits, B.getInt64(VmValue::NullTag)));
                auto X = B.CreateBitCast(Bits, Double);
                if (K == Kind::F64) Raw = X;
                else if (K == Kind::F32) {
                    auto Abs = B.CreateAnd(Bits, B.getInt64(INT64_MAX));
                    Guard(B.CreateOr(B.CreateICmpULE(Abs, B.getInt64(std::bit_cast<uint64_t>(double(std::numeric_limits<float>::max())))),
                                     B.CreateICmpUGE(Abs, B.getInt64(UINT64_C(0x7ff0000000000000)))));
                    Raw = B.CreateFPTrunc(X, B.getFloatTy());
                } else {
                    auto [Low, High] = IntegerBounds(K);
                    Guard(B.CreateAnd(B.CreateFCmpOGE(X, llvm::ConstantFP::get(Double, double(Low))),
                                      B.CreateFCmpOLE(X, llvm::ConstantFP::get(Double, double(High)))));
                    Raw = B.CreateFPToSI(X, U64);
                    Guard(B.CreateFCmpOEQ(X, B.CreateSIToFP(Raw, Double)));
                    Raw = B.CreateTruncOrBitCast(Raw, CType(K));
                }
            }
            V* Cell = nullptr;
            if (S.Params[J].ByRef) {
                Cell = Stack(CType(K));
                B.CreateStore(Raw, Cell);
                Raw = Cell;
            }
            Args.push_back(Raw);
            Cells.push_back(Cell);
            Types.push_back(Raw->getType());
        }
        auto Depth = At(Site, offsetof(ForeignSite, Depth), P);
        auto Before = B.CreateLoad(B.getInt32Ty(), Depth);
        B.CreateStore(B.CreateAdd(Before, B.getInt32(1)), Depth);
        auto Raw = B.CreateCall(llvm::FunctionType::get(CType(S.Result), Types, false), EntryPoint, Args);
        B.CreateStore(Before, Depth);
#ifndef _WIN32
        // SysV's C ABI extends narrow integer arguments and results to the integer register width.
        for (unsigned J = 0; J < S.Params.size(); ++J) {
            auto& P = S.Params[J];
            if (!P.ByRef && Width(P.Base) < 32)
                Raw->addParamAttr(J, Unsigned(P.Base) ? llvm::Attribute::ZExt : llvm::Attribute::SExt);
        }
        if (Width(S.Result) < 32)
            Raw->addRetAttr(Unsigned(S.Result) ? llvm::Attribute::ZExt : llvm::Attribute::SExt);
#endif
        auto BoxC = [&](Kind K, unsigned Position, V* X, V* Previous) -> V* {
            if (K == Kind::Void) return B.getInt64(VmValue::NullTag);
            if (K == Kind::Ptr || K == Kind::Word || (!Position && K == Kind::U8)) {
                auto Binding = At(Site, offsetof(ForeignSite, Binding), P);
                return Helper(offsetof(FeatherRuntimeAbi, ForeignResult), U64,
                              {Binding, B.getInt32(Position), K == Kind::Ptr ? B.CreatePtrToInt(X, U64) : B.CreateZExtOrBitCast(X, U64), Previous});
            }
            if (K == Kind::U8) return B.CreateOr(B.CreateZExt(X, U64), B.getInt64(VmValue::ByteTag));
            if (K == Kind::F32) X = B.CreateFPExt(X, Double);
            else if (K != Kind::F64) X = Unsigned(K) ? B.CreateUIToFP(X, Double) : B.CreateSIToFP(X, Double);
            return B.CreateSelect(B.CreateFCmpUNO(X, X), B.getInt64(UINT64_C(0x7ff8000000000000)), B.CreateBitCast(X, U64));
        };
        for (unsigned J = 0; J < Cells.size(); ++J)
            if (Cells[J]) Projections[{ValueId(&N - F.Nodes.data()), I.A + 1 + J}] =
                BoxC(S.Params[J].Base, J + 1, B.CreateLoad(CType(S.Params[J].Base), Cells[J]), Values[N.Inputs[J]]);
        return BoxC(S.Result, 0, Raw, B.getInt64(VmValue::NullTag));
    }
    V* Emit(const IrNode& N) {
        const auto& I = F.Owner->Constants[N.Function].Function->Code[N.Pc];
        auto L = N.Inputs.empty() ? nullptr : Values.at(N.Inputs[0]);
        auto R = N.Inputs.size() < 2 ? nullptr : Values.at(N.Inputs[1]);
        auto P = B.getPtrTy();
        auto U64 = B.getInt64Ty();
        auto Guard = [&](V* Ok) { Continue(Ok, ExitBlock(N.State)); };
        auto Flag = [&] { return B.CreateIsNotNull(B.CreateLoad(B.getInt8Ty(), Arg(3))); };
        auto Key = static_cast<unsigned>(N.Key);
        switch (N.Op) {
        case K::EntryAt:
            return B.CreateICmpEQ(IncomingPc, B.getInt32(Key));
        case K::EntrySlot: {
            auto Raw = Load(Cell(Registers(), Key), U64);
            if (N.Fact.Tag != Bytecode::Kind::Uninit || Key >= 64) return Raw;
            auto Masks = At(Arg(1), offsetof(SiteView, Initialized), P);
            auto Mapped = NewBlock(), Done = NewBlock();
            auto Source = B.GetInsertBlock();
            B.CreateCondBr(B.CreateIsNull(Masks), Done, Mapped);
            B.SetInsertPoint(Mapped);
            auto Mask = Load(Cell(Masks, N.Pc), U64, MetadataTag);
            auto Bits = B.CreateSelect(B.CreateIsNotNull(B.CreateAnd(Mask, B.getInt64(uint64_t{1} << Key))), Raw,
                                       B.getInt64(VmValue::NullTag));
            B.CreateBr(Done);
            B.SetInsertPoint(Done);
            auto Phi = B.CreatePHI(U64, 2);
            Phi->addIncoming(Raw, Source);
            Phi->addIncoming(Bits, Mapped);
            return Phi;
        }
        case K::Parameter:
            if (Fast) return Actuals[Key];
            [[fallthrough]];
        case K::HomeLoad:
        case K::CatchSlot:
            return Load(Cell(Registers(), Key), U64);
        case K::Projection:
            if (Fast && !Projections.contains({N.Inputs.front(), Key})) return llvm::PoisonValue::get(Type(N.Type));
            return Projections.at({N.Inputs.front(), Key});
        case K::HomeStore:
            B.CreateStore(L, Cell(Registers(), Key));
            return nullptr;
        case K::Constant:
            if (N.Type == Repr::F64) return llvm::ConstantFP::get(B.getDoubleTy(), std::bit_cast<double>(N.Key));
            if (N.Type == Repr::Bool) return B.getInt1(N.Key != 0);
            if (N.Type == Repr::I64) return B.getInt64(N.Key);
            return Load(Cell(Arg(5), Key), U64);
        case K::Absent:
        case K::Null:
            return B.getInt64(VmValue::NullTag);
        case K::InlineArgument:
            return L;
        case K::InlineLeave:
            return nullptr;
        case K::CheckValue:
            Guard(B.CreateICmpULT(L, B.getInt64(VmValue::RaisedTag)));
            return L;
        case K::CheckReturn:
            Guard(ReturnFits(N.Function, N.Inputs[0], L));
            return L;
        case K::GuardNumber:
            Guard(B.CreateICmpULT(L, B.getInt64(VmValue::NullTag)));
            return L;
        case K::GuardNonNull:
            Guard(Tagged(L, VmValue::ScriptTag));
            return L;
        case K::GuardType: {
            const auto& T = F.Owner->Types[N.Key];
            if (auto Mask = ArrayContractMask(*F.Owner, T)) {
                Guard(Tagged(L, VmValue::ScriptTag));
                Guard(B.CreateIsNotNull(Field(L, offsetof(FeatherObjectOffsets, Indexed), B.getInt8Ty())));
                if (*Mask) Guard(B.CreateICmpEQ(Field(L, offsetof(FeatherObjectOffsets, ElementMask), B.getInt8Ty()),
                                                B.getInt8(*Mask)));
                return L;
            }
            auto Range = T.IsScalarContract() ? PrimitiveRange(T.Name) : BoxedTypeRange{};
            if (!Range.Limit) {
                Guard(Tagged(L, VmValue::ScriptTag));
                auto Shape = Field(L, offsetof(FeatherObjectOffsets, Shape), P);
                Guard(B.CreateIsNotNull(Shape));
                auto Index = At(Cache(N), offsetof(ShapeSite, Index), B.getInt32Ty());
                Guard(B.CreateICmpNE(Index, B.getInt32(UINT32_MAX)));
                auto Table = At(Sites(N.Function), offsetof(SiteView, Casts), P);
                auto Row = B.CreateGEP(B.getInt8Ty(), Table,
                                       B.CreateMul(B.CreateZExt(Index, U64), B.getInt64(sizeof(LocalCastCache))));
                V* Hit = B.getFalse();
                for (unsigned J = 0; J < PicEntries; ++J)
                    Hit = B.CreateOr(Hit, B.CreateICmpEQ(Shape, At(Row, J * sizeof(void*), P)));
                Guard(Hit);
                return L;
            }
            Guard(B.CreateICmpULT(B.CreateSub(L, B.getInt64(Range.First)), B.getInt64(Range.Limit - Range.First)));
            return L;
        }
        case K::Unbox:
            if (N.Type == Repr::F64) return B.CreateBitCast(L, B.getDoubleTy());
            if (N.Type == Repr::Bool) return B.CreateTrunc(L, B.getInt1Ty());
            return B.CreateAnd(L, B.getInt64(255));
        case K::Box:
            return Box(N.Inputs[0]);
        case K::F64MinAssign:
            return B.CreateSelect(B.CreateFCmpOLT(R, L), R, L);
        case K::F64Neg:
            return B.CreateFNeg(L);
        case K::F64Bin:
            switch (static_cast<Op>(Key)) {
            case Op::Add:
                return B.CreateFAdd(L, R);
            case Op::Sub:
                return B.CreateFSub(L, R);
            case Op::Mul:
                return B.CreateFMul(L, R);
            case Op::Div:
                Guard(B.CreateFCmpUNE(R, llvm::ConstantFP::get(B.getDoubleTy(), 0)));
                return B.CreateFDiv(L, R);
            case Op::Mod: return Remainder(L, R);
            default: throw std::logic_error("invalid floating-point operation");
            }
        case K::F64Cmp:
            switch (static_cast<Op>(Key)) {
            case Op::Less:
                return B.CreateFCmpOLT(L, R);
            case Op::LessEqual:
                return B.CreateFCmpOLE(L, R);
            case Op::Equal:
                return B.CreateFCmpOEQ(L, R);
            case Op::NotEqual:
                return B.CreateFCmpUNE(L, R);
            default:
                throw std::logic_error("invalid float comparison");
            }
        case K::ToIntegerBits: return IntegerBits(L);
        case K::I64Bin:
            if (Key >= unsigned(Op::BitAnd) && Key <= unsigned(Op::ShiftRight)) {
                auto A = B.CreateTrunc(L, B.getInt32Ty()), C = B.CreateTrunc(R, B.getInt32Ty());
                V* Bits;
                switch (Op(Key)) {
                case Op::BitAnd: Bits = B.CreateAnd(A, C); break;
                case Op::BitOr: Bits = B.CreateOr(A, C); break;
                case Op::BitXor: Bits = B.CreateXor(A, C); break;
                case Op::ShiftLeft: Bits = B.CreateShl(A, B.CreateAnd(C, 31)); break;
                default: Bits = B.CreateAShr(A, B.CreateAnd(C, 31)); break;
                }
                return B.CreateSExt(Bits, U64);
            }
            switch (static_cast<Op>(Key)) {
            case Op::Add:
                return B.CreateAdd(L, R);
            case Op::Sub:
                return B.CreateSub(L, R);
            case Op::Mul:
                return B.CreateMul(L, R);
            default:
                throw std::logic_error("invalid integer operation");
            }
        case K::I64Cmp:
            switch (static_cast<Op>(Key)) {
            case Op::Less:
                return B.CreateICmpSLT(L, R);
            case Op::LessEqual:
                return B.CreateICmpSLE(L, R);
            case Op::Equal:
                return B.CreateICmpEQ(L, R);
            case Op::NotEqual:
                return B.CreateICmpNE(L, R);
            default:
                throw std::logic_error("invalid integer comparison");
            }
        case K::ByteToF64:
        case K::I64ToF64:
            return B.CreateSIToFP(L, B.getDoubleTy());
        case K::CounterStart: {
            // Unsigned bit order rejects -0, negative values, NaNs and boxed tags.
            auto Bits = B.CreateBitCast(L, U64);
            auto Lower = F.Nodes[N.Inputs[1]].Key;
            if (Lower) Guard(B.CreateICmpUGE(Bits, B.getInt64(std::bit_cast<uint64_t>(double(Lower)))));
            Guard(B.CreateICmpULE(Bits, B.getInt64(std::bit_cast<uint64_t>(double(N.Key)))));
            auto Number = B.CreateBitCast(Bits, B.getDoubleTy());
            auto Index = B.CreateFPToSI(Number, U64);
            Guard(B.CreateFCmpOEQ(Number, B.CreateSIToFP(Index, B.getDoubleTy())));
            return Index;
        }
        case K::F64ToI64Checked: {
            Guard(B.CreateAnd(B.CreateFCmpOGE(L, llvm::ConstantFP::get(B.getDoubleTy(), 0)),
                              B.CreateFCmpOLT(L, llvm::ConstantFP::get(B.getDoubleTy(), 0x1p63))));
            auto Index = B.CreateFPToSI(L, U64);
            Guard(B.CreateFCmpOEQ(L, B.CreateSIToFP(Index, B.getDoubleTy())));
            return Index;
        }
        case K::GuardBounds:
            Guard(B.CreateICmpULT(L, R));
            return nullptr;
        case K::IsPrimitive: {
            auto Range = PrimitiveRange(F.Owner->Types[Key].Name);
            Guard(B.CreateICmpULT(L, B.getInt64(VmValue::RaisedTag)));
            return B.CreateICmpULT(B.CreateSub(L, B.getInt64(Range.First)), B.getInt64(Range.Limit - Range.First));
        }
        case K::GuardString:
            Guard(Tagged(L, VmValue::StringTag));
            return L;
        case K::GuardBuffer:
            Guard(Tagged(L, VmValue::NativeTag));
            Guard(B.CreateIsNotNull(Field(L, offsetof(FeatherObjectOffsets, BufferView), P)));
            return L;
        case K::LoadStringByte: {
            auto Data = Field(L, offsetof(FeatherObjectOffsets, StringData), P);
            return B.CreateZExt(Load(B.CreateGEP(B.getInt8Ty(), Data, R), B.getInt8Ty()), U64);
        }
        case K::StringLength: return Field(L, offsetof(FeatherObjectOffsets, StringLength), U64);
        case K::BufferLength: case K::LoadBufferByte: case K::StoreBufferByte: {
            auto View = Field(L, offsetof(FeatherObjectOffsets, BufferView), P);
            if (N.Op == K::BufferLength)
                return Load(LayoutField(View, offsetof(FeatherObjectOffsets, BufferSize)), U64);
            auto Data = Load(LayoutField(View, offsetof(FeatherObjectOffsets, BufferData)), P);
            auto Address = B.CreateGEP(B.getInt8Ty(), Data, R);
            if (N.Op == K::LoadBufferByte) return B.CreateZExt(Load(Address, B.getInt8Ty()), U64);
            Guard(B.CreateIsNotNull(Helper(offsetof(FeatherRuntimeAbi, CanStoreBufferByte), B.getInt32Ty(), {L})));
            B.CreateStore(B.CreateTrunc(Values[N.Inputs[2]], B.getInt8Ty()), Address);
            return nullptr;
        }
        case K::ConcatStrings: {
            auto Count = unsigned(N.Inputs.size());
            for (unsigned J = 0; J < Count; ++J) B.CreateStore(Box(N.Inputs[J]), Cell(ConcatParts, J));
            auto Parent = PushRoots(N);
            auto Bits = Helper(offsetof(FeatherRuntimeAbi, ConcatStrings), U64, {Arg(4), ConcatParts, B.getInt32(Count)});
            PopRoots(Parent);
            Guard(B.CreateICmpNE(Bits, B.getInt64(UINT64_MAX)));
            return Bits;
        }
        case K::TryConcat: {
            auto Bits = Helper(offsetof(FeatherRuntimeAbi, TryConcat), U64, {Arg(4), L, R});
            Guard(B.CreateICmpNE(Bits, B.getInt64(UINT64_MAX)));
            return Bits;
        }
        case K::LookupStringSlot: {
            auto Slot = Helper(offsetof(FeatherRuntimeAbi, LookupStringSlot), P, {Arg(4), L, R});
            Guard(B.CreateIsNotNull(Slot));
            return Slot;
        }
        case K::LoadDictionaryValue: {
            auto Bits = Load(L, U64, ValueTag);
            Guard(B.CreateICmpULT(Bits, B.getInt64(VmValue::RaisedTag)));
            return Bits;
        }
        case K::StoreDictionaryValue:
            Guard(B.CreateICmpULT(R, B.getInt64(VmValue::RaisedTag)));
            B.CreateStore(R, L)->setMetadata(llvm::LLVMContext::MD_tbaa, ValueTag);
            return nullptr;
        case K::LoadArrayData:
            return Field(L, offsetof(FeatherObjectOffsets, Data), P);
        case K::LoadArrayLen:
            return Field(L, offsetof(FeatherObjectOffsets, Count), U64);
        case K::GuardAppendCapacity: {
            auto Size = Field(L, offsetof(FeatherObjectOffsets, Count), U64);
            Guard(B.CreateICmpULT(Size, Field(L, offsetof(FeatherObjectOffsets, Capacity), U64)));
            return Size;
        }
        case K::ArrayAppend:
        case K::LoadArrayElem:
        case K::StoreArrayElem: {
            const bool Append = N.Op == K::ArrayAppend, Read = N.Op == K::LoadArrayElem;
            auto Index = Append ? R : Values[N.Inputs[2]];
            auto Data = Append ? Field(L, offsetof(FeatherObjectOffsets, Data), P) : R;
            auto Access = [&](bool Compact) -> V* {
                llvm::Type* T = Compact ? B.getInt8Ty() : U64;
                auto Cell = B.CreateGEP(T, Data, Index);
                if (!Read) {
                    auto Input = Values[N.Inputs.back()];
                    B.CreateStore(Compact ? B.CreateTrunc(Input, T) : Input, Cell);
                    return nullptr;
                }
                auto Bits = Load(Cell, T);
                if (!Compact) return Bits;
                if (N.Type == Repr::Bool) return B.CreateIsNotNull(Bits);
                return B.CreateOr(B.getInt64(VmValue::BoolTag), B.CreateZExt(Bits, U64));
            };
            V* Result = nullptr;
            if (N.Elements == ArrayLayout::Runtime) {
                auto Small = NewBlock(), Wide = NewBlock(), Done = NewBlock();
                B.CreateCondBr(B.CreateIsNotNull(Field(L, offsetof(FeatherObjectOffsets, Kind), B.getInt8Ty())), Small, Wide);
                B.SetInsertPoint(Small);
                auto Byte = Access(true);
                B.CreateBr(Done);
                B.SetInsertPoint(Wide);
                auto Word = Access(false);
                B.CreateBr(Done);
                B.SetInsertPoint(Done);
                if (Read) {
                    auto Phi = B.CreatePHI(U64, 2);
                    Phi->addIncoming(Byte, Small);
                    Phi->addIncoming(Word, Wide);
                    Result = Phi;
                }
            } else Result = Access(N.Elements == ArrayLayout::Bool8);
            if (Append) B.CreateStore(B.CreateAdd(Index, B.getInt64(1)), ObjectField(L, offsetof(FeatherObjectOffsets, Count)));
            if (Read && (N.Effects & MayThrow)) Guard(B.CreateICmpULT(Result, B.getInt64(VmValue::RaisedTag)));
            return Result;
        }
        case K::GuardShape: {
            Guard(Tagged(L, VmValue::ScriptTag));
            if (I.Code == Op::GetIndex || I.Code == Op::GetIndexOffset || I.Code == Op::SetIndex)
                Guard(B.CreateIsNotNull(Field(L, offsetof(FeatherObjectOffsets, Indexed), B.getInt8Ty())));
            else {
                auto Shape = At(Cache(N), offsetof(ShapeSite, Shape), P);
                Guard(B.CreateAnd(B.CreateIsNotNull(Shape),
                                  B.CreateICmpEQ(Shape, Field(L, offsetof(FeatherObjectOffsets, Shape), P))));
            }
            return L;
        }
        case K::CheckStore: {
            using T = Bytecode::Kind;
            auto Fact = F.Nodes[N.Inputs[1]].Fact.Tag;
            std::optional<ValueType> Known;
            switch (Fact) {
            case T::Number:
                Known = ValueType::Number;
                break;
            case T::Bool:
                Known = ValueType::Bool;
                break;
            case T::Null:
                Known = ValueType::Null;
                break;
            case T::String:
                Known = ValueType::String;
                break;
            case T::Byte:
                Known = ValueType::Byte;
                break;
            case T::NonNullClass:
                Known = ValueType::Object;
                break;
            default:
                Guard(B.CreateICmpULT(R, B.getInt64(VmValue::RaisedTag)));
                break;
            }
            if ((I.Code == Op::ArrayAppend || I.Code == Op::ArraySet) && (I.Flags & Instruction::Proven)) return nullptr;
            if (I.Code == Op::StoreSlot) {
                auto Site = Cache(N);
                auto Receiver = Field(L, offsetof(FeatherObjectOffsets, Shape), P);
                Guard(B.CreateAnd(B.CreateIsNotNull(Receiver),
                                  B.CreateICmpEQ(Receiver, At(Site, offsetof(ShapeSite, Shape), P))));
                Guard(Tagged(R, VmValue::ScriptTag));
                auto Shape = Field(R, offsetof(FeatherObjectOffsets, Shape), P);
                Guard(B.CreateAnd(B.CreateIsNotNull(Shape),
                                  B.CreateICmpEQ(Shape, At(Site, offsetof(ShapeSite, AcceptedShape), P))));
                return nullptr;
            }
            auto Mask = I.Code == Op::SetField
                            ? At(Cache(F.Nodes[N.Inputs[0]]), offsetof(ShapeSite, AcceptedTypes), B.getInt8Ty())
                            : Field(L, offsetof(FeatherObjectOffsets, ElementMask), B.getInt8Ty());
            auto Done = NewBlock();
            if (I.Code != Op::SetField) {
                auto Checked = NewBlock(), Primitive = NewBlock();
                B.CreateCondBr(B.CreateIsNull(Mask), Checked, Primitive);
                B.SetInsertPoint(Checked);
                Guard(B.CreateIsNotNull(Helper(offsetof(FeatherRuntimeAbi, AcceptsArrayElement),
                                               B.getInt32Ty(), {Object(L), R})));
                B.CreateBr(Done);
                B.SetInsertPoint(Primitive);
            }
            if (Known && *Known != ValueType::Object) {
                Guard(B.CreateIsNotNull(B.CreateAnd(Mask, B.getInt8(TypeBit(*Known)))));
                B.CreateBr(Done);
                B.SetInsertPoint(Done);
                return nullptr;
            }
            V* Bit = B.getInt8(TypeBit(ValueType::Object));
            for (auto [Tag, T] : {std::pair{VmValue::StringTag, ValueType::String},
                                  {VmValue::ByteTag, ValueType::Byte},
                                  {VmValue::BoolTag, ValueType::Bool},
                                  {VmValue::NullTag, ValueType::Null}})
                Bit = B.CreateSelect(Tagged(R, Tag), B.getInt8(TypeBit(T)), Bit);
            Bit = B.CreateSelect(B.CreateICmpULT(R, B.getInt64(VmValue::NullTag)), B.getInt8(TypeBit(ValueType::Number)),
                                 Bit);
            auto Accepted = B.CreateIsNotNull(B.CreateAnd(Mask, Bit));
            if (I.Code == Op::SetField) {
                auto Typed = NewBlock();
                B.CreateCondBr(Accepted, Done, Typed);
                B.SetInsertPoint(Typed);
                Guard(Tagged(R, VmValue::ScriptTag));
                auto Shape = At(Cache(F.Nodes[N.Inputs[0]]), offsetof(ShapeSite, AcceptedShape), P);
                Guard(B.CreateAnd(B.CreateIsNotNull(Shape),
                                  B.CreateICmpEQ(Shape, Field(R, offsetof(FeatherObjectOffsets, Shape), P))));
            } else Guard(Accepted);
            B.CreateBr(Done);
            B.SetInsertPoint(Done);
            return nullptr;
        }
        case K::LoadFieldBase:
            return Field(L, offsetof(FeatherObjectOffsets, Fields), P);
        case K::LoadSlot:
        case K::StoreSlot:
        case K::LoadDynField:
        case K::StoreDynField: {
            bool Dynamic = N.Op == K::LoadDynField || N.Op == K::StoreDynField;
            if (Dynamic && !N.Guarded) return Step(N);
            V* Offset =
                Dynamic ? At(Cache(F.Nodes[N.Inputs[0]]), offsetof(ShapeSite, Index), B.getInt32Ty()) : B.getInt32(Key);
            auto Base = Dynamic ? Field(L, offsetof(FeatherObjectOffsets, Fields), P) : R;
            auto A = Cell(Base, Offset);
            auto Tag = Dynamic ? FieldTag(Key) : ValueTag;
            if (N.Op == K::StoreSlot || N.Op == K::StoreDynField) {
                auto Stored = Values[N.Inputs.back()];
                B.CreateStore(Stored, A)->setMetadata(llvm::LLVMContext::MD_tbaa, Tag);
                return Stored;
            }
            auto Bits = Load(A, U64, Tag);
            if (N.Effects & MayThrow) Guard(B.CreateICmpULT(Bits, B.getInt64(VmValue::RaisedTag)));
            return Bits;
        }
        case K::WriteBarrier: {
            using T = Bytecode::Kind;
            auto Tag = F.Nodes[N.Inputs[1]].Fact.Tag;
            if (Tag == T::Number || Tag == T::Bool || Tag == T::Null || Tag == T::Byte || Tag == T::String) return nullptr;
            auto Done = NewBlock(), Remember = NewBlock();
            B.CreateCondBr(B.CreateAnd(Tagged(R, VmValue::ScriptTag),
                                       B.CreateICmpEQ(Field(L, offsetof(FeatherObjectOffsets, Age), B.getInt8Ty()),
                                                      B.getInt8(unsigned(ScriptAge::Old)))),
                           Remember, Done);
            B.SetInsertPoint(Remember);
            auto Head = LayoutField(Field(L, offsetof(FeatherObjectOffsets, OwnerVm), P), offsetof(FeatherObjectOffsets, RememberedHead));
            B.CreateStore(Load(Head, P), ObjectField(L, offsetof(FeatherObjectOffsets, RememberedNext)));
            B.CreateStore(Object(L), Head);
            B.CreateStore(B.getInt8(unsigned(ScriptAge::Remembered)), ObjectField(L, offsetof(FeatherObjectOffsets, Age)));
            B.CreateBr(Done);
            B.SetInsertPoint(Done);
            return nullptr;
        }
        case K::SafepointPoll: {
            auto Slow = NewBlock(), Done = NewBlock();
            B.CreateCondBr(Flag(), Slow, Done);
            B.SetInsertPoint(Slow);
            Step(N, true);
            ExitState(N.State);
            B.SetInsertPoint(Done);
            return nullptr;
        }
        case K::GuardCallable: {
            auto Expected = Load(Cell(Arg(5), N.Target), U64);
            if (I.Code == Op::CallVirtual) {
                Guard(Tagged(L, VmValue::ScriptTag));
                auto Cache = Addr(At(Sites(N.Function), offsetof(SiteView, Methods), P), N.Pc * sizeof(MethodSite));
                auto Shape = Field(L, offsetof(FeatherObjectOffsets, Shape), P);
                V* Hit = B.getFalse();
                for (unsigned J = 0; J < PicEntries; ++J) {
                    auto E = Addr(Cache, J * sizeof(MethodEntry));
                    Hit = B.CreateOr(Hit, B.CreateAnd(B.CreateICmpEQ(Shape, At(E, offsetof(MethodEntry, Receiver), P)),
                                                      B.CreateICmpEQ(Expected, At(E, offsetof(MethodEntry, Target), U64))));
                }
                Guard(Hit);
            } else {
                Guard(B.CreateICmpEQ(L, Expected));
                if (I.Code == Op::CallMethod) Guard(Tagged(Values[N.Inputs[1]], VmValue::ScriptTag));
            }
            return nullptr;
        }
        case K::InlineEnter: {
            unsigned Depth = CallDepth(F, N.State);
            Guard(B.CreateAnd(ClearFlag(), Fast ? B.getTrue() : B.CreateICmpUGE(this->Depth(), B.getInt32(Depth))));
            CheckCallArguments(N, N.Target);
            return nullptr;
        }
        case K::ResolveForeign: {
            auto Site = Addr(At(Sites(N.Function), offsetof(SiteView, Foreign), P), sizeof(ForeignSite) * N.Key);
            auto Target = At(Site, offsetof(ForeignSite, Entry), P);
            Guard(B.CreateIsNotNull(Target));
            return Target;
        }
        case K::CallForeign: return ForeignCall(N);
        case K::RuntimeOp: {
            if (I.Code == Op::BranchEqual || I.Code == Op::BranchNotEqual || I.Code == Op::NotEqual ||
                I.Code == Op::Equal) {
                bool ScalarOnly = false;
                V* Eq = BoxedEqual(N, L, R, ScalarOnly);
                if (I.Code == Op::BranchNotEqual || I.Code == Op::NotEqual) Eq = B.CreateNot(Eq);
                if (N.Type != Repr::Bool) return B.CreateOr(B.CreateZExt(Eq, U64), B.getInt64(VmValue::BoolTag));
                auto V = static_cast<ValueId>(&N - F.Nodes.data());
                auto Released = [&](llvm::Value* Bits) {
                    if (ScalarOnly) return Bits;
                    return B.CreateSelect(B.CreateICmpUGE(Bits, B.getInt64(VmValue::ScriptTag)),
                                          B.getInt64(VmValue::NullTag), Bits);
                };
                if (I.Flags & Instruction::ReleaseA) Projections[{V, I.A}] = Released(L);
                if (I.Flags & Instruction::ReleaseB) Projections[{V, I.BC.B}] = Released(R);
                return I.Flags & Instruction::Invert ? B.CreateNot(Eq) : Eq;
            }
            if (I.Code == Op::ResolveMethod) {
                Guard(Tagged(L, VmValue::ScriptTag));
                auto Shape = Field(L, offsetof(FeatherObjectOffsets, Shape), P);
                auto Indexed = Field(L, offsetof(FeatherObjectOffsets, Indexed), B.getInt8Ty());
                Guard(B.CreateOr(B.CreateIsNotNull(Shape), B.CreateIsNotNull(Indexed)));
                auto View = Sites(N.Function);
                auto Key = B.CreateSelect(B.CreateIsNotNull(Shape), Shape, At(View, offsetof(SiteView, ArrayReceiver), P));
                auto Target = CachedMethod(N, Key, ExitBlock(N.State));
                Projections[{static_cast<ValueId>(&N - F.Nodes.data()), I.A + 1u}] = L;
                return Target;
            }
            if (I.Code == Op::GetGlobal) {
                auto Slot = Load(Cell(At(Sites(N.Function), offsetof(SiteView, Globals), P), N.Pc), P, MetadataTag);
                Guard(B.CreateIsNotNull(Slot));
                auto Bits = Load(Slot, U64, ValueTag);
                Guard(B.CreateICmpULT(Bits, B.getInt64(VmValue::RaisedTag)));
                return Bits;
            }
            if (I.Code == Op::JumpIfTrue || I.Code == Op::JumpIfFalse) {
                Guard(B.CreateICmpULT(L, B.getInt64(VmValue::RaisedTag)));
                Guard(B.CreateNot(Tagged(L, VmValue::StringTag)));
                auto Truth = B.CreateAnd(B.CreateICmpNE(B.CreateAnd(L, B.getInt64(INT64_MAX)), B.getInt64(0)),
                                         B.CreateAnd(B.CreateICmpNE(L, B.getInt64(VmValue::NullTag)),
                                                     B.CreateAnd(B.CreateICmpNE(L, B.getInt64(VmValue::BoolTag)),
                                                                 B.CreateICmpNE(L, B.getInt64(VmValue::ByteTag)))));
                return I.Code == Op::JumpIfTrue ? Truth : B.CreateNot(Truth);
            }
            return Step(N);
        }
        case K::CallDirect:
            return Direct(N, N.Target);
        case K::CallVirtual:
            return Virtual(N);
        case K::NewInstance:
            if (I.Code == Op::NewInstance) {
                auto Bits = Helper(offsetof(FeatherRuntimeAbi,TryNewInstance), U64,
                                   {Arg(4),B.getInt32(N.Function),B.getInt32(N.Pc)});
                Continue(B.CreateICmpNE(Bits,B.getInt64(UINT64_MAX)), ExitBlock(N.State));
                return Bits;
            }
            return Step(N);
        case K::CallDynamic:
        case K::NewArray:
            return Step(N);
        default:
            throw std::logic_error("unexpected SSA node");
        }
    }

    void Run() {
        auto Start = NewBlock("entry");
        for (auto& Block : F.Blocks) Blocks.push_back(NewBlock());
        Cold.resize(F.States.size());
        Values.resize(F.Nodes.size());
        Transfer = NewBlock("transfer");
        B.SetInsertPoint(Transfer);
        if (Fast) B.CreateRet(B.getInt64(UINT64_MAX));
        else B.CreateRet(B.getInt32(FEATHER_NATIVE_TRANSFER));
        B.SetInsertPoint(Start);
        if (Fast) {
            DirectContext = Entry.getArg(0);
            auto P = B.getPtrTy();
            SavedArgs[0] = B.CreateLoad(P, Addr(DirectContext, offsetof(FeatherDirectContext, Abi)));
            auto Fn = B.CreateLoad(P, Addr(DirectContext, offsetof(FeatherDirectContext, Functions)));
            SavedArgs[1] = B.CreateLoad(P,Cell(Fn,F.Function));
            SavedArgs[2] = llvm::ConstantPointerNull::get(P);
            SavedArgs[3] = B.CreateLoad(P, Addr(DirectContext, offsetof(FeatherDirectContext, CollectFlag)));
            SavedArgs[4] = B.CreateLoad(P, Addr(DirectContext, offsetof(FeatherDirectContext, Activation)));
            SavedArgs[5] = B.CreateLoad(P, Addr(DirectContext, offsetof(FeatherDirectContext, Constants)));
            SavedArgs[6] = B.getInt32(0);
        } else {
            for (unsigned J=0; J<7; ++J) SavedArgs[J] = Entry.getArg(J);
            DirectContext = Stack(B.getInt64Ty(),sizeof(FeatherDirectContext)/8);
            B.CreateStore(Arg(0),Addr(DirectContext,offsetof(FeatherDirectContext,Abi)));
            B.CreateStore(B.CreateLoad(B.getPtrTy(),Addr(Arg(1),offsetof(SiteView,Functions))),
                          Addr(DirectContext,offsetof(FeatherDirectContext,Functions)));
            B.CreateStore(Arg(3),Addr(DirectContext,offsetof(FeatherDirectContext,CollectFlag)));
            B.CreateStore(Arg(4),Addr(DirectContext,offsetof(FeatherDirectContext,Activation)));
            B.CreateStore(Arg(5),Addr(DirectContext,offsetof(FeatherDirectContext,Constants)));
        }
        Window = B.CreateAlloca(B.getPtrTy());
        B.CreateStore(Arg(2), Window);
        unsigned Capacity = 1;
        unsigned MaxParts = 0;
        for (auto& N : F.Nodes) {
            Capacity = std::max(Capacity, unsigned(N.Roots.size()));
            if (N.Op == K::ConcatStrings) MaxParts = std::max(MaxParts, unsigned(N.Inputs.size()));
        }
        RootRecord = Stack(B.getInt64Ty(), sizeof(FeatherRootSpan) / 8);
        if (MaxParts) ConcatParts = Stack(B.getInt64Ty(), MaxParts);
        for (auto& S : F.States) Capacity = std::max(Capacity, unsigned(S.Arguments.size()));
        constexpr unsigned StackWords = 128;
        if (Fast || Capacity <= StackWords)
            Scratch = B.CreateAlloca(B.getInt64Ty(), B.getInt32(Capacity));
        else {
            Scratch = Helper(offsetof(FeatherRuntimeAbi, StateBuffer), B.getPtrTy(),
                             {Arg(4), llvm::ConstantPointerNull::get(B.getPtrTy()), B.getInt32(Capacity)});
            Continue(B.CreateIsNotNull(Scratch), Transfer);
            Start = B.GetInsertBlock();
        }
        Next = B.CreateAlloca(B.getInt32Ty());
        auto Resume = NewBlock("resume");
        auto Dispatch = B.CreateSwitch(Arg(6), Resume);
        Dispatch->addCase(B.getInt32(0), Blocks[0]);
        IncomingPc = llvm::PHINode::Create(B.getInt32Ty(), 1, "start.pc", Blocks[0]);
        IncomingPc->addIncoming(Arg(6), Start);
        if (Fast) for (unsigned J=0; J<F.Owner->Constants[F.Function].Function->ParameterCount; ++J) {
            auto Phi = llvm::PHINode::Create(B.getInt64Ty(),1,"argument",Blocks[0]);
            Phi->addIncoming(Entry.getArg(2+J),Start);
            Actuals.push_back(Phi);
        }
        for (auto& N : F.Nodes)
            if (N.Op == K::EntryAt) {
                Dispatch->addCase(B.getInt32(static_cast<unsigned>(N.Key)), Blocks[0]);
                IncomingPc->addIncoming(Arg(6), Start);
            }
        B.SetInsertPoint(Resume);
        if (Fast) B.CreateUnreachable(); else B.CreateRet(Arg(6));
        llvm::MDBuilder MD(B.getContext());
        auto Root = MD.createTBAARoot("Feather");
        auto Meta = MD.createTBAAScalarTypeNode("metadata", Root);
        CellType = MD.createTBAAScalarTypeNode("value", Root);
        ValueTag = MD.createTBAAStructTagNode(CellType, CellType, 0);
        MetadataTag = MD.createTBAAStructTagNode(Meta, Meta, 0);
        std::vector<unsigned> Order;
        std::vector<bool> Seen(Blocks.size());
        auto Visit = [&](auto& Self, unsigned Index) -> void {
            if (Seen[Index]) return;
            Seen[Index] = true;
            for (auto& E : F.Blocks[Index].End.Edges) Self(Self, E.To);
            for (auto& E : F.Blocks[Index].Exceptions) Self(Self, E.Landing);
            Order.push_back(Index);
        };
        Visit(Visit, 0);
        std::ranges::reverse(Order);
        for (unsigned J : Order) {
            B.SetInsertPoint(Blocks[J]);
            for (auto V : F.Blocks[J].Params)
                Values[V] = B.CreatePHI(Type(F.Nodes[V].Type), static_cast<unsigned>(F.Blocks[J].Pred.size()));
        }
        std::vector<Block*> Tails(Blocks.size());
        for (unsigned J : Order) {
            auto& Block = F.Blocks[J];
            B.SetInsertPoint(Blocks[J]);
            for (auto V : Block.Code) {
                const auto& N = F.Nodes[V];
                Values[V] = Emit(N);
                if (N.Committed != NoId)
                    Continue(ClearFlag(), ExitBlock(N.Committed));
            }
            auto& T = Block.End;
            Tails[J] = B.GetInsertBlock();
            switch (T.Kind) {
            case Exit::Jump:
                B.CreateBr(Blocks[T.Edges[0].To]);
                break;
            case Exit::CondBranch:
                B.CreateCondBr(Values[T.Input], Blocks[T.Edges[1].To], Blocks[T.Edges[0].To]);
                break;
            case Exit::Return: {
                const auto& S = F.States[T.State];
                auto Bits = Box(T.Input);
                // Other non-home registers die at a successful return. Collection
                // and a failing return contract still need the full fault state.
                auto Clear = ClearFlag();
                Continue(B.CreateAnd(Clear, ReturnFits(S.Function, T.Input, Bits)), ExitBlock(T.State));
                if (Fast) { B.CreateRet(Bits); break; }
                const auto& I = F.Owner->Constants[S.Function].Function->Code[S.Pc];
                if (I.Code == Op::Return) B.CreateStore(Bits, Cell(Registers(), I.A));
                B.CreateRet(B.getInt32(S.Pc));
                break;
            }
            case Exit::Throw:
                if (Fast) { SaveFrames(T.State); break; }
                Publish(T.State);
                B.CreateRet(Helper(offsetof(FeatherRuntimeAbi, UnwindAt), B.getInt32Ty(),
                                   {Arg(4), B.getInt32(F.States[T.State].Pc)}));
                break;
            default:
                ExitState(T.State);
                break;
            }
        }
        for (unsigned J : Order)
            for (auto& E : F.Blocks[J].End.Edges)
                for (unsigned I = 0; I < E.Args.size(); ++I)
                    llvm::cast<llvm::PHINode>(Values[F.Blocks[E.To].Params[I]])->addIncoming(Values[E.Args[I]], Tails[J]);
        if (!Fast && Capacity > StackWords) {
            auto Done = NewBlock("release");
            B.SetInsertPoint(Done);
            auto Result = B.CreatePHI(B.getInt32Ty(), 0);
            Helper(offsetof(FeatherRuntimeAbi, StateBuffer), B.getPtrTy(), {Arg(4), Scratch, B.getInt32(0)});
            B.CreateRet(Result);
            for (auto& Block : Entry) {
                auto Ret = llvm::dyn_cast<llvm::ReturnInst>(Block.getTerminator());
                if (!Ret || &Block == Done) continue;
                Result->addIncoming(Ret->getReturnValue(), &Block);
                B.SetInsertPoint(Ret);
                B.CreateBr(Done);
                Ret->eraseFromParent();
            }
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
    auto Entry = llvm::FunctionType::get(U32, {P, P, P, P, P, P, U32}, false);
    auto Binding = llvm::StructType::get(U32, U32, P, P);
    auto Image = llvm::StructType::get(P, P, P, P, P, U32, U32, U32);
    auto Header = llvm::StructType::get(U32, U32, U32, U32, U32, U32, P);
    auto Owner = Program.Program->FreezeModule();
    const auto Profile = PredictIrSites(*Owner);
    std::vector<llvm::Function*> Entries(Owner->Constants.size());
    for (unsigned N = 0; N < Entries.size(); ++N)
        if (auto& Body = Owner->Constants[N].Function)
            Entries[N] = llvm::Function::Create(Entry, Internal, Body->DebugName + ".ssa", M);
    std::vector<std::optional<FunctionIR>> Functions(Entries.size());
    std::vector<llvm::Function*> DirectEntries(Entries.size());
    for (unsigned N = 0; N < Entries.size(); ++N) {
        auto& Body = Owner->Constants[N].Function;
        if (!Body) continue;
        try {
            auto Graph = BuildIr(Owner, N, Owner->Verification(*Body), Profile, true);
            OptimizeIr(Graph, Profile);
            if (HasDirectEntry(*Owner,N)) {
                std::vector<llvm::Type*> Args{P,U32};
                Args.resize(2 + Body->ParameterCount,B.getInt64Ty());
                auto Signature = llvm::FunctionType::get(B.getInt64Ty(),Args,false);
                DirectEntries[N] = llvm::Function::Create(Signature,Internal,Body->DebugName + ".direct",M);
            }
            Functions[N] = std::move(Graph);
        } catch (const std::exception& Error) {
            throw std::runtime_error(Body->DebugName + ": " + Error.what());
        }
    }
    std::vector<C*> Table;
    for (unsigned N = 0; N < Entries.size(); ++N) {
        if (!Entries[N]) continue;
        FunctionEmitter{*Functions[N], *Entries[N], DirectEntries, false, IR(M.getContext())}.Run();
        C* Callback = llvm::ConstantPointerNull::get(P);
        if (DirectEntries[N]) {
            auto Graph = BuildIr(Owner,N,Owner->Verification(*Owner->Constants[N].Function),Profile);
            OptimizeIr(Graph,Profile);
            if (ReplayableCallback(Graph)) Callback = DirectEntries[N];
            FunctionEmitter{Graph, *DirectEntries[N], DirectEntries, true, IR(M.getContext())}.Run();
        }
        Table.push_back(llvm::ConstantStruct::get(
            Binding, B.getInt32(N), B.getInt32(static_cast<unsigned>(Owner->Constants[N].Function->Code.size())),
            Entries[N], Callback));
        Functions[N].reset();
    }
    auto Bytes = SerializeProgram(Program);
    auto Symbols = SerializeSymbols(Program);
    auto Blob = [&](const auto& S) {
        return Data(M, llvm::ConstantDataArray::get(M.getContext(), llvm::ArrayRef<uint8_t>(S)));
    };
    auto Path = Data(M, llvm::ConstantDataArray::getString(M.getContext(), ModuleName));
    auto Module =
        Data(M, llvm::ConstantStruct::get(Image, Path, llvm::ConstantPointerNull::get(P), Blob(Bytes), Blob(Symbols),
                                          Array(M, Binding, Table), B.getInt32(static_cast<uint32_t>(Bytes.size())),
                                          B.getInt32(static_cast<uint32_t>(Symbols.size())),
                                          B.getInt32(static_cast<uint32_t>(Table.size()))));
    auto Descriptor = Data(M, llvm::ConstantStruct::get(Header, B.getInt32(Magic), B.getInt32(FormatVersion),
                                                        B.getInt32(TargetId), B.getInt32(FeatherRuntimeAbiVersion),
                                                        B.getInt32(sizeof(FeatherRuntimeAbi)), B.getInt32(1), Module));
    auto Query = llvm::Function::Create(llvm::FunctionType::get(P, false), llvm::GlobalValue::ExternalLinkage,
                                        "FeatherAotQueryModule", M);
    B.SetInsertPoint(Block::Create(M.getContext(), "entry", Query));
    B.CreateRet(Descriptor);
}
} // namespace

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
} // namespace Feather::Aot
