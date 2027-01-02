// 实现 ProjectFeather 的 LLVM AOT 代码生成后端：将 SSA IR 降低为带 TBAA/分支权重元数据的 LLVM IR，
// 生成常规入口、类型化直调 worker、Callable/Callback 适配器及 .fnc 导出表，最后执行 O3 优化并写出目标文件。
#include "../ForeignAbi.hpp"
#include "../TypeParameters.hpp"
#include "LlvmEmitter.h"
#include "Format.h"
#include "Linker.h"
#include "../Bytecode/Instruction.h"
#include "../Codegen/Ir.h"
#include "../Codegen/IrInternal.h"
#include "../Codegen/ObjectLayout.h"
#include "../Codegen/BoxedType.hpp"
#include <algorithm>
#include <bit>
#include <set>
#include <llvm/IR/Constants.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Transforms/Utils/Cloning.h>

namespace Feather::Aot
{
namespace
{
using namespace Codegen;
using IR = llvm::IRBuilder<>;
using V = llvm::Value;
using Block = llvm::BasicBlock;
using C = llvm::Constant;
using K = IrOp;
using Layout = NativeObjectLayout;
// 两个哨兵值均位于装箱 VmValue 域之外；ArgumentMiss 表示参数契约未命中且尚未执行任何脚本逻辑。
constexpr uint64_t ArgumentMiss = UINT64_MAX - 1;
constexpr auto Internal = llvm::GlobalValue::InternalLinkage;

llvm::Type* WorkerType(IR& B, std::string_view Type)
{
    if (Type == "number")
        return B.getDoubleTy();
    if (Type == "bool")
        return B.getInt1Ty();
    if (Type == "byte")
        return B.getInt8Ty();
    return B.getInt64Ty();
}

V* UnboxScalar(IR& B, V* Bits, llvm::Type* T)
{
    return (T->isIntegerTy(1) || T->isIntegerTy(8)) ? B.CreateTrunc(Bits, T) : B.CreateBitCast(Bits, T);
}

// The double here carries the bits of a valid boxed number. Arithmetic results
// pass through Box before crossing the worker boundary.
V* ScalarBits(IR& B, V* Scalar)
{
    if (Scalar->getType()->isIntegerTy(1))
        return B.CreateOr(B.CreateZExt(Scalar, B.getInt64Ty()), B.getInt64(VmValue::BoolTag));
    if (Scalar->getType()->isIntegerTy(8))
        return B.CreateOr(B.CreateZExt(Scalar, B.getInt64Ty()), B.getInt64(VmValue::ByteTag));
    return B.CreateBitCast(Scalar, B.getInt64Ty());
}

void ContextAttributes(llvm::Function& Fn, size_t Bytes)
{
    Fn.addParamAttr(0, llvm::Attribute::NonNull);
    Fn.addDereferenceableParamAttr(0, Bytes);
}

// 闭包与工厂绑定的类型环境优先于当前首参；仅在首参确为脚本对象时才读取其接收者类型描述符。
void ProbeEnvironment(IR& B, V* Site, V* Hidden, V* First, Block* Slow)
{
    auto P = B.getPtrTy();
    auto Start = B.GetInsertBlock();
    auto Next = [&]
    {
        return Block::Create(B.getContext(), "", Start->getParent());
    };
    V* Env = Hidden;
    if (First)
    {
        auto Fallback = Next(), Receiver = Next(), Bound = Next();
        B.CreateCondBr(B.CreateIsNotNull(Hidden), Bound, Fallback);
        B.SetInsertPoint(Fallback);
        auto Tag = B.CreateLShr(First, 48);
        B.CreateCondBr(B.CreateICmpEQ(Tag, B.getInt64(VmValue::ScriptTag >> 48)), Receiver, Slow);
        B.SetInsertPoint(Receiver);
        auto Self = B.CreateIntToPtr(B.CreateAnd(First, B.getInt64(VmValue::Payload)), P);
        auto Type = B.CreateLoad(P, B.CreateConstGEP1_64(B.getInt8Ty(), Self, Layout::InstanceType));
        B.CreateBr(Bound);
        B.SetInsertPoint(Bound);
        auto Binding = B.CreatePHI(P, 2);
        Binding->addIncoming(Hidden, Start);
        Binding->addIncoming(Type, Receiver);
        Env = Binding;
    }
    auto Cached = B.CreateLoad(P, B.CreateConstGEP1_64(B.getInt8Ty(), Site, offsetof(TypeGuard, Environment)));
    auto Hit = Next();
    B.CreateCondBr(B.CreateICmpEQ(Env, Cached), Hit, Slow);
    B.SetInsertPoint(Hit);
}

// 发射参数类型契约检查：先检查原始类型范围或缓存 TypeGuard，未命中时调用运行时 AcceptsParameter
V* ParameterFits(IR& B, V* Context, const Module& Owner, unsigned Function, unsigned Index, V* Bits, V* First,
                 V* Callable = nullptr)
{
    auto& Body = *Owner.Constants[Function].Function;
    auto Range = PrimitiveRange(Body.ParameterTypes[Index]);
    if (Range.Limit)
        return B.CreateICmpULT(B.CreateSub(Bits, B.getInt64(Range.First)), B.getInt64(Range.Limit - Range.First));
    auto P = B.getPtrTy();
    auto Pointer = [&](V* Base, size_t Offset)
    {
        return B.CreateLoad(P, B.CreateConstGEP1_64(B.getInt8Ty(), Base, Offset));
    };
    // Probe the same immutable identity or positive subtype witness as the VM.
    // A miss (including a null or unbound descriptor) still takes the full check.
    auto* Fn = B.GetInsertBlock()->getParent();
    Block* Hit = nullptr;
    auto Id = ParameterContract(Owner, Body, Index);
    if (Id && (Owner.Types[*Id].Kind == TypeKind::DeclRef || Owner.Types[*Id].Kind == TypeKind::FunctionSignature))
    {
        bool Signature = Owner.Types[*Id].Kind == TypeKind::FunctionSignature;
        auto Probe = Block::Create(B.getContext(), "argument.probe", Fn);
        auto Slow = Block::Create(B.getContext(), "argument.slow", Fn);
        Hit = Block::Create(B.getContext(), "argument.hit", Fn);
        auto Tag = Signature ? VmValue::NativeTag : VmValue::ScriptTag;
        B.CreateCondBr(B.CreateICmpEQ(B.CreateLShr(Bits, 48), B.getInt64(Tag >> 48)), Probe, Slow);
        B.SetInsertPoint(Probe);
        auto Functions = Pointer(Context, offsetof(FeatherDirectContext, Functions));
        auto Sites = Pointer(Functions, Function * sizeof(void*));
        auto Types = Pointer(Sites, offsetof(SiteView, Types));
        auto Guard = B.CreateConstGEP1_64(B.getInt8Ty(), Types, *Id * sizeof(TypeGuard));
        if (!Owner.IsClosedType(*Id))
        {
            V* Hidden = llvm::ConstantPointerNull::get(P);
            if (Callable)
                Hidden = Pointer(Callable, Layout::ClosureEnvironment);
            ProbeEnvironment(B, Guard, Hidden, First, Slow);
        }
        auto Object = B.CreateIntToPtr(B.CreateAnd(Bits, B.getInt64(VmValue::Payload)), P);
        auto Actual = Pointer(Object, Signature ? Layout::VerifiedSignature : Layout::InstanceType);
        V* Fits = B.CreateICmpEQ(Actual, Pointer(Guard, offsetof(TypeGuard, Expected)));
        if (!Signature)
            Fits = B.CreateOr(Fits, B.CreateICmpEQ(Actual, Pointer(Guard, offsetof(TypeGuard, AcceptedInstance))));
        B.CreateCondBr(B.CreateAnd(B.CreateIsNotNull(Actual), Fits), Hit, Slow);
        B.SetInsertPoint(Slow);
    }
    auto Abi = Pointer(Context, offsetof(FeatherDirectContext, Abi));
    auto Activation = Pointer(Context, offsetof(FeatherDirectContext, Activation));
    auto Check = Pointer(Abi, offsetof(FeatherRuntimeAbi, AcceptsParameter));
    auto U32 = B.getInt32Ty();
    auto Signature = llvm::FunctionType::get(U32, {P, U32, U32, B.getInt64Ty(), B.getInt64Ty(), P}, false);
    auto Valid = B.CreateIsNotNull(B.CreateCall(Signature, Check,
                                                {Activation, B.getInt32(Function), B.getInt32(Index), Bits, First,
                                                 Callable ? Callable : llvm::ConstantPointerNull::get(P)}));
    if (!Hit)
        return Valid;
    auto Slow = B.GetInsertBlock();
    auto Probe = Hit->getSinglePredecessor();
    B.CreateBr(Hit);
    B.SetInsertPoint(Hit);
    auto Fits = B.CreatePHI(B.getInt1Ty(), 2);
    Fits->addIncoming(B.getTrue(), Probe);
    Fits->addIncoming(Valid, Slow);
    return Fits;
}

// 单个函数的 LLVM IR 发射器：管理 TBAA 别名标签、反优化冷路径、GC 根栈、直调/虚调用与指令级 lowering
struct FunctionEmitter
{
    const FunctionIR& F;
    llvm::Function& Entry;
    const std::vector<llvm::Function*>& DirectEntries;
    const std::vector<bool>& ModuleMayCollect;
    bool Fast;
    IR B;
    bool KeepBytecode = true;
    bool KnownClear = Fast && !ModuleMayCollect[F.Function];
    Block* AotDeopt = nullptr;

    V* ClearFlag()
    {
        return KnownClear ? B.getTrue() : B.CreateIsNull(Load(Arg(3), B.getInt8Ty(), RuntimeTag));
    }

    std::vector<Block*> Blocks, Cold;
    std::vector<V*> Values;
    std::map<ValueId, V*> ClosureCells;
    std::set<V*> DynamicArrays;
    V *Window, *Scratch, *Next, *RootRecord, *Operands;
    V* DirectContext = nullptr;
    V* SavedArgs[7]{};

    V* Arg(unsigned J)
    {
        return SavedArgs[J];
    }

    Block* Transfer;
    llvm::PHINode* IncomingPc;
    std::vector<llvm::PHINode*> Actuals;
    llvm::MDNode *RuntimeTag, *ImmutableTag, *ArrayElemTag, *BufferBytesTag, *StringBytesTag, *ValueTag;
    std::map<std::string_view, llvm::MDNode*> Fields;
    std::map<std::pair<ValueId, unsigned>, V*> Projections;
    llvm::MDNode* CellType;
    BlockId CurrentBlock = 0;
    ValueId CurrentNode = NoId;
    Block* ActiveIndexSlow = nullptr;

    Block* NewBlock(llvm::StringRef Name = {})
    {
        return Block::Create(B.getContext(), Name, &Entry);
    }

    llvm::Type* Type(Repr R)
    {
        switch (R)
        {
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

    V* Addr(V* P, size_t Offset)
    {
        return B.CreateConstGEP1_64(B.getInt8Ty(), P, Offset);
    }

    V* Cell(V* Base, V* Index)
    {
        return B.CreateGEP(B.getInt64Ty(), Base, Index);
    }

    V* Cell(V* Base, unsigned Index)
    {
        return Cell(Base, B.getInt32(Index));
    }

    V* Registers()
    {
        return B.CreateLoad(B.getPtrTy(), Window);
    }

    V* Load(V* Address, llvm::Type* T, llvm::MDNode* Tag = nullptr)
    {
        auto I = B.CreateLoad(T, Address);
        if (Tag)
            I->setMetadata(llvm::LLVMContext::MD_tbaa, Tag);
        if (Tag && (Tag == ImmutableTag || Tag == StringBytesTag))
            I->setMetadata(llvm::LLVMContext::MD_invariant_load, llvm::MDNode::get(B.getContext(), {}));
        return I;
    }

    void Store(V* Value, V* Address, llvm::MDNode* Tag)
    {
        B.CreateStore(Value, Address)->setMetadata(llvm::LLVMContext::MD_tbaa, Tag);
    }

    V* At(V* Base, size_t Offset, llvm::Type* T)
    {
        return Load(Addr(Base, Offset), T, RuntimeTag);
    }

    // 发射对 FeatherRuntimeAbi 中运行时辅助函数的间接调用，并附加只读/WillReturn/Cold/NoThrow 等 LLVM 属性
    llvm::CallInst* Helper(size_t Offset, llvm::Type* Result, std::initializer_list<V*> Inputs)
    {
        std::vector<llvm::Type*> Types;
        for (auto A : Inputs)
            Types.push_back(A->getType());
        auto Callee = Load(Addr(Arg(0), Offset), B.getPtrTy(), ImmutableTag);
        auto Call = B.CreateCall(llvm::FunctionType::get(Result, Types, false), Callee, Inputs);
        switch (Offset)
        {
        case offsetof(FeatherRuntimeAbi, StringQuery):
        case offsetof(FeatherRuntimeAbi, EqualStringBytes):
        case offsetof(FeatherRuntimeAbi, EqualValues):
        case offsetof(FeatherRuntimeAbi, CanStoreBufferByte):
        case offsetof(FeatherRuntimeAbi, LookupStringSlot):
            Call->setOnlyReadsMemory();
            [[fallthrough]];
        case offsetof(FeatherRuntimeAbi, IntegerBits):
        case offsetof(FeatherRuntimeAbi, Remainder):
            Call->addFnAttr(llvm::Attribute::WillReturn);
            break;
        case offsetof(FeatherRuntimeAbi, BeginDirectExit):
        case offsetof(FeatherRuntimeAbi, RestoreInline):
        case offsetof(FeatherRuntimeAbi, ReleaseInline):
        case offsetof(FeatherRuntimeAbi, ResumeAt):
        case offsetof(FeatherRuntimeAbi, ResumeDirect):
        case offsetof(FeatherRuntimeAbi, UnwindAt):
            Call->addFnAttr(llvm::Attribute::Cold);
            break;
        case offsetof(FeatherRuntimeAbi, StepState):
        case offsetof(FeatherRuntimeAbi, TryConcat):
        case offsetof(FeatherRuntimeAbi, AcceptsArrayElement):
        case offsetof(FeatherRuntimeAbi, ConcatStrings):
        case offsetof(FeatherRuntimeAbi, Substring):
        case offsetof(FeatherRuntimeAbi, TryNativeMember):
        case offsetof(FeatherRuntimeAbi, TryCallNative):
        case offsetof(FeatherRuntimeAbi, ArrayOp):
        case offsetof(FeatherRuntimeAbi, TryGrowArray):
        case offsetof(FeatherRuntimeAbi, TryNewTyped):
        case offsetof(FeatherRuntimeAbi, TryNewInstance):
        case offsetof(FeatherRuntimeAbi, IsType):
        case offsetof(FeatherRuntimeAbi, LoadGlobalSlow):
        case offsetof(FeatherRuntimeAbi, ResolveMethodSlow):
        case offsetof(FeatherRuntimeAbi, GetMemberSlow):
        case offsetof(FeatherRuntimeAbi, CallAny):
        case offsetof(FeatherRuntimeAbi, PrepareThrow):
            break;
        default:
            return Call;
        }
        Call->setDoesNotThrow();
        return Call;
    }

    // 发射多态存储布局分发（Boxed/Bool8/Byte8/Float64），并为 Boxed 路径赋予最高分支权重以利于热路径剥离
    template <class Emit> V* DispatchStorage(V* Kind, bool Read, Emit Access)
    {
        auto Fallback = NewBlock(), Done = NewBlock();
        // Boxed is the common case at polymorphic sites. Give it an explicit
        // case so machine lowering can peel a single test off the hot path.
        auto Dispatch = B.CreateSwitch(Kind, Fallback, 3);
        Dispatch->setMetadata(llvm::LLVMContext::MD_prof,
                              llvm::MDBuilder(B.getContext()).createBranchWeights({1, 1024, 1, 1}));
        auto Phi = Read ? llvm::PHINode::Create(B.getInt64Ty(), 4, "element", Done) : nullptr;
        for (auto Knd : {StorageKind::Boxed, StorageKind::Bool8, StorageKind::Byte8, StorageKind::Float64})
        {
            auto Path = Knd == StorageKind::Float64 ? Fallback : NewBlock();
            if (Path != Fallback)
                Dispatch->addCase(B.getInt8(uint8_t(Knd)), Path);
            B.SetInsertPoint(Path);
            auto Value = Access(Knd);
            if (Read)
                Phi->addIncoming(Value, Path);
            B.CreateBr(Done);
        }
        B.SetInsertPoint(Done);
        return Phi;
    }

    V* CachedField(const IrNode& N, V* Receiver, V* Site, llvm::MDNode* Tag, V* Input = nullptr)
    {
        auto Payload = ObjectField(Receiver, Layout::InlineFields);
        auto External = Field(Receiver, Layout::ExternalCapacity, B.getInt32Ty());
        // A named field hit guarantees a word of payload. Its first word can
        // alias the actual field, so this speculative load has no runtime TBAA.
        auto Base = B.CreateSelect(B.CreateIsNull(External), Payload, Load(Payload, B.getPtrTy()));
        auto Offset = At(Site, offsetof(ShapeSite, Index), B.getInt32Ty());
        auto Address = B.CreateGEP(B.getInt8Ty(), Base, B.CreateZExt(Offset, B.getInt64Ty()));
        // After CheckStore a number can only target a boxed or binary64 cell.
        // Its boxed bits, including canonical NaN, are valid in either layout.
        if (N.Type == Repr::F64 || (Input && F.Nodes[N.Inputs.back()].Fact.Tag == Bytecode::Kind::Number))
        {
            if (Input)
            {
                Store(Input, Address, Tag);
                return nullptr;
            }
            auto Mask = At(Site, offsetof(ShapeSite, AcceptedTypes), B.getInt8Ty());
            if (F.DeoptFree)
            {
                auto CheckBits = NewBlock("field.num.bits"), Miss = NewBlock("field.num.miss"),
                     Done = NewBlock("field.num.done");
                B.CreateCondBr(B.CreateIsNotNull(B.CreateAnd(Mask, B.getInt8(TypeBit(ValueType::Number)))), CheckBits,
                               Miss, llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                B.SetInsertPoint(CheckBits);
                auto Bits = Load(Address, B.getInt64Ty(), Tag);
                auto FastVal = B.CreateBitCast(Bits, B.getDoubleTy());
                auto FastFrom = B.GetInsertBlock();
                B.CreateCondBr(B.CreateICmpULT(Bits, B.getInt64(VmValue::NullTag)), Done, Miss,
                               llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                B.SetInsertPoint(Miss);
                auto SlowCall = B.CreateCall(GetReadNumFieldSlowHelper(), {Address, Site});
                SlowCall->setCallingConv(llvm::CallingConv::Fast);
                auto SlowVal = B.CreateExtractValue(SlowCall, 0);
                auto SlowErrCode = B.CreateExtractValue(SlowCall, 1);
                auto SlowErr = NewBlock("field.num.err");
                auto SlowFrom = B.GetInsertBlock();
                B.CreateCondBr(B.CreateICmpEQ(SlowErrCode, B.getInt64(0)), Done, SlowErr,
                               llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                B.SetInsertPoint(SlowErr);
                auto IsRaised = NewBlock("field.num.raised"), BadType = NewBlock("field.num.badtype");
                B.CreateCondBr(B.CreateICmpUGE(SlowErrCode, B.getInt64(VmValue::RaisedTag)), IsRaised, BadType,
                               ColdWeights());
                B.SetInsertPoint(IsRaised);
                if (CanDispatchError(CurrentBlock, CurrentNode, N))
                {
                    Helper(offsetof(FeatherRuntimeAbi, PrepareThrow), B.getInt64Ty(),
                           {Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), SlowErrCode});
                    DispatchNativeError(CurrentBlock, CurrentNode);
                }
                else
                    B.CreateBr(ExitBlock(N.State));
                B.SetInsertPoint(BadType);
                EmitRaiseRuntimeError(N, FEATHER_ERR_TYPE_MISMATCH);
                B.SetInsertPoint(Done);
                auto Phi = B.CreatePHI(B.getDoubleTy(), 2, "field.num");
                Phi->addIncoming(FastVal, FastFrom);
                Phi->addIncoming(SlowVal, SlowFrom);
                return Phi;
            }
            auto Miss = ExitBlock(N.State);
            Continue(B.CreateIsNotNull(B.CreateAnd(Mask, B.getInt8(TypeBit(ValueType::Number)))), Miss);
            auto Bits = Load(Address, B.getInt64Ty(), Tag);
            // A raw float whose NaN payload overlaps a tag resumes at GetField.
            Continue(B.CreateICmpULT(Bits, B.getInt64(VmValue::NullTag)), Miss);
            return B.CreateBitCast(Bits, B.getDoubleTy());
        }
        auto Kind = At(Site, offsetof(ShapeSite, FieldKind), B.getInt8Ty());
        return DispatchStorage(Kind, !Input,
                               [&](StorageKind Knd) -> V*
                               {
                                   if (!Input)
                                       return ReadCell(Address, Knd, Repr::Boxed, Tag);
                                   WriteCell(Address, Knd, Input, Tag);
                                   return nullptr;
                               });
    }

    V* BoxDouble(V* Number)
    {
        return B.CreateSelect(B.CreateFCmpUNO(Number, Number), B.getInt64(0x7ff8000000000000ULL),
                              B.CreateBitCast(Number, B.getInt64Ty()));
    }

    V* ReadCell(V* Address, StorageKind Kind, Repr Result, llvm::MDNode* Tag)
    {
        if (Kind == StorageKind::Float64)
        {
            auto Number = Load(Address, B.getDoubleTy(), Tag);
            return Result == Repr::F64 ? Number : BoxDouble(Number);
        }
        if (StorageWidth(Kind) == 1)
        {
            auto Byte = Load(Address, B.getInt8Ty(), Tag);
            if (Result == Repr::Bool)
                return B.CreateIsNotNull(Byte);
            auto Word = B.CreateZExt(Byte, B.getInt64Ty());
            if (Result == Repr::I64)
                return Word;
            return B.CreateOr(Word, B.getInt64(Kind == StorageKind::Bool8 ? VmValue::BoolTag : VmValue::ByteTag));
        }
        return Load(Address, B.getInt64Ty(), Tag);
    }

    void WriteCell(V* Address, StorageKind Kind, V* Input, llvm::MDNode* Tag)
    {
        if (StorageWidth(Kind) == 1)
            Input = B.CreateZExtOrTrunc(Input, B.getInt8Ty());
        Store(Input, Address, Tag);
    }

    std::vector<int8_t> Canonical;

    bool CanonicalFloat(ValueId V)
    {
        if (Canonical.empty())
            Canonical.assign(F.Nodes.size(), -1);
        std::vector<ValueId> Path;
        while (Canonical[V] < 0)
        {
            const auto& N = F.Nodes[V];
            if (N.Op != K::F64Bin)
            {
                Canonical[V] = N.Op == K::Unbox || N.Op == K::I64ToF64 || N.Op == K::ByteToF64 ||
                               (N.Op == K::Constant && VmValue::FromNumber(std::bit_cast<double>(N.Key)).Bits == N.Key);
                break;
            }
            const auto& R = F.Nodes[N.Inputs[1]];
            double KValue = std::bit_cast<double>(R.Key);
            auto O = Op(N.Key);
            if (R.Op != K::Constant || !std::isfinite(KValue) ||
                !(O == Op::Add || O == Op::Sub || ((O == Op::Mul || O == Op::Div) && KValue != 0)))
            {
                Canonical[V] = false;
                break;
            }
            Path.push_back(V);
            V = N.Inputs[0];
        }
        for (auto U : Path)
            Canonical[U] = Canonical[V];
        return Canonical[V];
    }

    V* Box(ValueId Id)
    {
        auto V = Values.at(Id);
        switch (F.Nodes[Id].Type)
        {
        case Repr::F64:
            return CanonicalFloat(Id) ? B.CreateBitCast(V, B.getInt64Ty()) : BoxDouble(V);
        case Repr::Bool:
            return B.CreateOr(B.CreateZExt(V, B.getInt64Ty()), B.getInt64(VmValue::BoolTag));
        case Repr::I64:
            if (F.Nodes[Id].Fact.Tag == Bytecode::Kind::Byte)
                return B.CreateOr(V, B.getInt64(VmValue::ByteTag));
            return B.CreateBitCast(B.CreateSIToFP(V, B.getDoubleTy()), B.getInt64Ty());
        case Repr::Boxed:
            return V;
        default:
            throw std::logic_error("invalid frame representation");
        }
    }

    using RecoveredValues = std::map<ValueId, V*>;

    V* Recover(ValueId Id, RecoveredValues& Recovered)
    {
        auto Source = F.Nodes[Id].VirtualClosure;
        if (Source == NoId)
            return Box(Id);
        if (auto Found = Recovered.find(Source); Found != Recovered.end())
            return Found->second;
        auto Def = LiteralDefinition(F, Source);
        const auto& N = F.Nodes[Def];
        auto CellPtr = ClosureCells.at(Source);
        auto Cached = Load(CellPtr, B.getInt64Ty());
        auto Hit = B.GetInsertBlock(), Create = NewBlock("closure.materialize"), Done = NewBlock();
        B.CreateCondBr(B.CreateICmpEQ(Cached, B.getInt64(VmValue::NullTag)), Create, Done);
        B.SetInsertPoint(Create);
        for (unsigned J = 0; J < N.Inputs.size(); ++J)
            B.CreateStore(Box(N.Inputs[J]), Cell(Operands, J));
        auto Target = InstructionOf(F, N).BC.B;
        auto Bits = Helper(offsetof(FeatherRuntimeAbi, MaterializeClosure), B.getInt64Ty(),
                           {Arg(4), B.getInt32(Target), Operands,
                            Def == Source ? llvm::ConstantPointerNull::get(B.getPtrTy())
                                          : Field(Box(Source), Layout::ClosureEnvironment, B.getPtrTy())});
        Continue(B.CreateICmpNE(Bits, B.getInt64(UINT64_MAX)), Transfer);
        B.CreateStore(Bits, CellPtr);
        auto Created = B.GetInsertBlock();
        B.CreateBr(Done);
        B.SetInsertPoint(Done);
        auto Result = B.CreatePHI(B.getInt64Ty(), 2);
        Result->addIncoming(Cached, Hit);
        Result->addIncoming(Bits, Created);
        Recovered.emplace(Source, Result);
        return Result;
    }

    void Spill(V* Base, const FrameState& S, RecoveredValues& Recovered)
    {
        for (auto& Slot : S.Slots)
        {
            if (Slot.Home)
                continue;
            auto Bits = Recover(Slot.Value, Recovered);
            if (Slot.Present != NoId)
                Bits = B.CreateSelect(Values[Slot.Present], Bits, B.getInt64(VmValue::NullTag));
            B.CreateStore(Bits, Cell(Base, Slot.Register));
        }
    }

    void PackRoots(const std::vector<ValueId>& Roots)
    {
        for (unsigned J = 0; J < Roots.size(); ++J)
        {
            auto Id = Roots[J], Source = F.Nodes[Id].VirtualClosure;
            auto Bits = Source == NoId ? Box(Id) : Load(ClosureCells.at(Source), B.getInt64Ty());
            B.CreateStore(Bits, Cell(Scratch, J));
        }
    }

    llvm::MDNode* ColdWeights()
    {
        return llvm::MDBuilder(B.getContext()).createBranchWeights(1, 1024);
    }

    void Continue(V* Ok, Block* Fail)
    {
        auto Success = NewBlock();
        B.CreateCondBr(Ok, Success, Fail, llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
        B.SetInsertPoint(Success);
    }

    // 将外层及所有内联帧状态回写到物理激活帧，用于反优化、慢路径步进或异常展开
    unsigned Publish(StateId Id)
    {
        auto Chain = FrameChain(F, Id);
        V* Base = Registers();
        RecoveredValues Recovered;
        Spill(Base, *Chain.front(), Recovered);
        for (size_t J = 1; J < Chain.size(); ++J)
        {
            const auto& Child = *Chain[J];
            for (unsigned K = 0; K < Child.Arguments.size(); ++K)
                B.CreateStore(Recover(Child.Arguments[K], Recovered), Cell(Scratch, K));
            Base = Helper(offsetof(FeatherRuntimeAbi, RestoreInline), B.getPtrTy(),
                          {Arg(4), B.getInt32(Chain[J - 1]->Pc), B.getInt32(Child.Function), Scratch,
                           B.getInt32(static_cast<unsigned>(Child.Arguments.size()))});
            Continue(B.CreateIsNotNull(Base), Transfer);
            Spill(Base, Child, Recovered);
        }
        return static_cast<unsigned>(Chain.size() - 1);
    }

    V* Depth()
    {
        return Fast ? Entry.getArg(1) : At(Arg(4), offsetof(FeatherNativeActivation, DepthBudget), B.getInt32Ty());
    }

    void ReturnDirect(V* Bits = nullptr)
    {
        auto T = Entry.getReturnType();
        if (!T->isStructTy())
        {
            B.CreateRet(Bits ? Bits : B.getInt64(UINT64_MAX));
            return;
        }
        auto Scalar = T->getStructElementType(0);
        auto Payload = Bits ? UnboxScalar(B, Bits, Scalar) : llvm::Constant::getNullValue(Scalar);
        auto Pair = B.CreateInsertValue(llvm::PoisonValue::get(T), Payload, 0);
        B.CreateRet(B.CreateInsertValue(Pair, B.getInt1(Bits != nullptr), 1));
    }

    V* Environment()
    {
        return Entry.getArg(unsigned(Entry.arg_size() - 1));
    }

    V* HiddenEnvironment(const IrNode& N)
    {
        auto P = B.getPtrTy();
        if (auto Id = InlineClosure(F, N.State); Id != NoId)
            return Field(Box(Id), Layout::ClosureEnvironment, P);
        if (F.States[N.State].Caller != NoId)
            return llvm::ConstantPointerNull::get(P);
        return Fast ? Load(Addr(Environment(), Layout::ClosureEnvironment), P, ImmutableTag)
                    : At(Arg(4), offsetof(FeatherNativeActivation, TypeEnvironment), P);
    }

    // DirectEntry 发生反优化或异常时按调用链保存延迟帧，并返回失败哨兵通知调用方恢复解释执行
    void SaveFrames(StateId Id)
    {
        RecoveredValues Recovered;
        for (auto S = Id; S != NoId; S = F.States[S].Caller)
        {
            auto& State = F.States[S];
            const unsigned Count = BodyOf(F, State.Function).ParameterCount;
            const bool HasEnvArg = Entry.arg_size() == 3u + BodyOf(F, F.Function).ParameterCount;
            V* EnvArg = (State.Caller == NoId && HasEnvArg) ? Environment() : llvm::ConstantPointerNull::get(B.getPtrTy());
            auto Buffer = Helper(offsetof(FeatherRuntimeAbi, BeginDirectExit), B.getPtrTy(),
                                 {Arg(4), B.getInt32(State.Function), B.getInt32(State.Pc), EnvArg});
            Continue(B.CreateIsNotNull(Buffer), Transfer);
            for (unsigned J = 0; J < Count; ++J)
            {
                auto Bits = State.Caller == NoId ? ScalarBits(B, Actuals[J]) : Recover(State.Arguments[J], Recovered);
                B.CreateStore(Bits, Cell(Buffer, J));
            }
            auto Window = Cell(Buffer, Count);
            Spill(Window, State, Recovered);
        }
        ReturnDirect();
    }

    void ExitState(StateId Id)
    {
        if (Fast)
        {
            SaveFrames(Id);
            return;
        }
        unsigned Frames = Publish(Id);
        auto Pc = B.getInt32(F.States[Id].Pc);
        if (Frames == 0)
            B.CreateRet(Pc);
        else
            B.CreateRet(Helper(offsetof(FeatherRuntimeAbi, ResumeAt), B.getInt32Ty(), {Arg(4), Pc}));
    }

    Block* ExitBlock(StateId S)
    {
        if (!KeepBytecode)
        {
            if (!AotDeopt)
            {
                IR::InsertPointGuard Save(B);
                AotDeopt = NewBlock("aot.deopt");
                B.SetInsertPoint(AotDeopt);
                if (Fast)
                {
                    auto HasAct = NewBlock("aot.deopt.act"), Done = NewBlock("aot.deopt.ret");
                    B.CreateCondBr(B.CreateIsNotNull(Arg(4)), HasAct, Done, ColdWeights());
                    B.SetInsertPoint(HasAct);
                    Helper(offsetof(FeatherRuntimeAbi, ResumeAt), B.getInt32Ty(), {Arg(4), B.getInt32(0)});
                    B.CreateBr(Done);
                    B.SetInsertPoint(Done);
                    ReturnDirect();
                }
                else
                {
                    B.CreateRet(Helper(offsetof(FeatherRuntimeAbi, ResumeAt), B.getInt32Ty(), {Arg(4), B.getInt32(0)}));
                }
            }
            return AotDeopt;
        }
        auto& Exit = Cold.at(S);
        if (!Exit)
        {
            IR::InsertPointGuard Save(B);
            Exit = NewBlock("deopt");
            B.SetInsertPoint(Exit);
            ExitState(S);
        }
        return Exit;
    }

    V* Object(V* Bits)
    {
        return B.CreateIntToPtr(B.CreateAnd(Bits, B.getInt64(VmValue::Payload)), B.getPtrTy());
    }

    V* Tagged(V* Bits, uint64_t Tag)
    {
        return B.CreateICmpEQ(B.CreateLShr(Bits, 48), B.getInt64(Tag >> 48));
    }

    V* ObjectField(V* Bits, size_t Offset)
    {
        return Addr(Object(Bits), Offset);
    }

    V* Field(V* Bits, size_t Offset, llvm::Type* T)
    {
        return Load(ObjectField(Bits, Offset), T, RuntimeTag);
    }

    V* Sites(unsigned Function)
    {
        auto S = Arg(1);
        if (Function == F.Function)
            return S;
        return Load(Cell(At(S, offsetof(SiteView, Functions), B.getPtrTy()), Function), B.getPtrTy(), RuntimeTag);
    }

    V* Cache(const IrNode& N)
    {
        auto P = At(Sites(N.Function), offsetof(SiteView, Shapes), B.getPtrTy());
        return Addr(P, N.Pc * sizeof(ShapeSite));
    }

    llvm::MDNode* FieldTag(std::string_view Key)
    {
        if (!Fields.contains(Key))
        {
            llvm::MDBuilder MD(B.getContext());
            auto Field = MD.createTBAAScalarTypeNode("field." + std::string(Key), CellType);
            Fields[Key] = MD.createTBAAStructTagNode(Field, Field, 0);
        }
        return Fields[Key];
    }

    // 检查当前节点是否安全支持显式原生错误分发（不越过局部 try 处理器，也不提前抛出被 LICM 外提的投机守卫）。
    bool CanDispatchError(BlockId BlockIndex, ValueId Site, const IrNode& N) const
    {
        if (N.Speculative)
            return false;
        if (Fast)
            return true;
        const auto& ExcList = F.Blocks[BlockIndex].Exceptions;
        if (std::ranges::find(ExcList, Site, &ExceptionEdge::Site) != ExcList.end())
            return true;
        const auto& Body = BodyOf(F, F.Function);
        for (const auto& H : Body.Handlers)
            if (N.Pc >= H.Start && N.Pc < H.End)
                return false;
        return true;
    }

    // 在调用可能解码操作数的 ABI 辅助函数前，写入原始 64 位指令字（供无字节码 .fnc 使用）。
    void SetEncodedInst(const Instruction& Inst)
    {
        Store(B.getInt64(std::bit_cast<uint64_t>(Inst)), Addr(Arg(4), offsetof(FeatherNativeActivation, EncodedInst)),
              RuntimeTag);
    }

    // 在安全点处检查 CollectionPending；置位时发布 GC 根并原地调用 Poll（不触发去优化退出）。
    void EmitPoll(StateId RootState, const IrNode* RootNode = nullptr)
    {
        if (!Fast || ModuleMayCollect[F.Function])
        {
            auto Slow = NewBlock("poll.slow"), Done = NewBlock("poll.done");
            B.CreateCondBr(ClearFlag(), Done, Slow, llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
            B.SetInsertPoint(Slow);
            auto Parent = RootNode && !RootNode->Roots.empty() ? PushRoots(*RootNode) : PushStateRoots(RootState);
            Helper(offsetof(FeatherRuntimeAbi, Poll), B.getInt32Ty(), {Arg(4)});
            PopRoots(Parent);
            B.CreateBr(Done);
            B.SetInsertPoint(Done);
        }
    }

    // 扫描 ExportPc 之后的同一基本块指令，返回紧跟的 CallScalar 签名 ID（不存在返回 UINT32_MAX）。
    uint32_t FindScalarSigForExport(unsigned FuncIdx, unsigned ExportPc) const
    {
        const auto& Code = BodyOf(F, FuncIdx).Code;
        if (ExportPc >= Code.size())
            return UINT32_MAX;
        const auto Dest = Code[ExportPc].A;
        for (unsigned Next = ExportPc + 1; Next < Code.size(); ++Next)
        {
            const auto& NextI = Code[Next];
            if (NextI.Code == Op::CallScalar && NextI.A == Dest)
                return NextI.BC.B;
            if (Bytecode::Describe(NextI.Code).Control != Bytecode::Flow::Next)
                break;
        }
        return UINT32_MAX;
    }

    // 在安全节点上抛出预定义运行时错误并走原生异常分发；否则回退至 ExitBlock。
    void EmitRaiseRuntimeError(const IrNode& N, uint32_t Kind)
    {
        if (!CanDispatchError(CurrentBlock, CurrentNode, N))
        {
            B.CreateBr(ExitBlock(N.State));
            return;
        }
        Helper(offsetof(FeatherRuntimeAbi, RaiseRuntimeError), B.getVoidTy(),
               {Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), B.getInt32(Kind)});
        DispatchNativeError(CurrentBlock, CurrentNode);
    }

    // 检查条件 Cond；失败时抛出预定义运行时错误（若允许）或走 ExitBlock。
    void GuardOrRaise(const IrNode& N, V* Cond, uint32_t Kind)
    {
        auto Ok = NewBlock(), Fail = NewBlock("guard.err");
        B.CreateCondBr(Cond, Ok, Fail, llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
        B.SetInsertPoint(Fail);
        EmitRaiseRuntimeError(N, Kind);
        B.SetInsertPoint(Ok);
    }

    // 三路检查原生辅助调用返回值：FEATHER_NATIVE_ERROR 走原生错误分发，UINT64_MAX 走去优化，其余继续。
    void CheckNativeResult(const IrNode& N, V* Bits)
    {
        auto CheckFallback = NewBlock("native.check"), ErrBlock = NewBlock("native.error"),
             OkBlock = NewBlock("native.ok");
        B.CreateCondBr(B.CreateICmpEQ(Bits, B.getInt64(FEATHER_NATIVE_ERROR)), ErrBlock, CheckFallback, ColdWeights());
        B.SetInsertPoint(ErrBlock);
        if (CanDispatchError(CurrentBlock, CurrentNode, N))
            DispatchNativeError(CurrentBlock, CurrentNode);
        else
            B.CreateBr(ExitBlock(N.State));
        B.SetInsertPoint(CheckFallback);
        B.CreateCondBr(B.CreateICmpEQ(Bits, B.getInt64(UINT64_MAX)), ExitBlock(N.State), OkBlock, ColdWeights());
        B.SetInsertPoint(OkBlock);
    }

    // 在不含 MayGC 的冷慢路径上，按整个 FrameState Caller 链打包所有活跃非 Home 槽位与参数作为 GC 根。
    V* PushStateRoots(StateId S)
    {
        if (S == NoId)
            return nullptr;
        std::vector<ValueId> Live;
        auto Add = [&](ValueId Id)
        {
            if (Id == NoId || Id >= Values.size() || !Values[Id] || F.Nodes[Id].Type != Repr::Boxed)
                return;
            if (std::ranges::find(Live, Id) == Live.end())
                Live.push_back(Id);
        };
        for (StateId Cur = S; Cur != NoId; Cur = F.States[Cur].Caller)
        {
            const auto& State = F.States[Cur];
            for (const auto& Slot : State.Slots)
                if (!Slot.Home)
                    Add(Slot.Value);
            for (auto ArgId : State.Arguments)
                Add(ArgId);
        }
        if (Live.empty())
            return nullptr;
        PackRoots(Live);
        auto Head = Addr(Arg(4), offsetof(FeatherNativeActivation, Roots));
        auto Parent = Load(Head, B.getPtrTy(), RuntimeTag);
        B.CreateStore(Parent, Addr(RootRecord, offsetof(FeatherRootSpan, Parent)));
        B.CreateStore(Scratch, Addr(RootRecord, offsetof(FeatherRootSpan, Values)));
        B.CreateStore(B.getInt32(unsigned(Live.size())), Addr(RootRecord, offsetof(FeatherRootSpan, Count)));
        Store(RootRecord, Head, RuntimeTag);
        return Parent;
    }

    llvm::Function* GetWorkerOpStub()
    {
        auto* M = Entry.getParent();
        if (auto* Existing = M->getFunction("__feather.worker_op_slow"))
            return Existing;
        auto* P = B.getPtrTy();
        auto* U64 = B.getInt64Ty();
        auto* U32 = B.getInt32Ty();
        auto* Fn = llvm::Function::Create(
            llvm::FunctionType::get(U64, {P, P, U32, U32, P, P, U32, U64}, false),
            llvm::GlobalValue::InternalLinkage, "__feather.worker_op_slow", M);
        Fn->setCallingConv(llvm::CallingConv::Fast);
        Fn->addFnAttr(llvm::Attribute::NoInline);
        Fn->addFnAttr(llvm::Attribute::Cold);
        IR HB(llvm::BasicBlock::Create(B.getContext(), "entry", Fn));
        auto* AbiPtr = Fn->getArg(0);
        auto* ActPtr = Fn->getArg(1);
        HB.CreateStore(Fn->getArg(7),
                       HB.CreateInBoundsGEP(HB.getInt8Ty(), ActPtr,
                                            HB.getInt64(offsetof(FeatherNativeActivation, EncodedInst))));
        auto* Callee = HB.CreateLoad(
            P, HB.CreateInBoundsGEP(HB.getInt8Ty(), AbiPtr, HB.getInt64(offsetof(FeatherRuntimeAbi, WorkerOp))));
        auto* Sig = llvm::FunctionType::get(U64, {P, U32, U32, P, P, U32}, false);
        HB.CreateRet(HB.CreateCall(
            Sig, Callee, {ActPtr, Fn->getArg(2), Fn->getArg(3), Fn->getArg(4), Fn->getArg(5), Fn->getArg(6)}));
        return Fn;
    }

    llvm::Function* GetCallAnyStub()
    {
        auto* M = Entry.getParent();
        if (auto* Existing = M->getFunction("__feather.call_any_slow"))
            return Existing;
        auto* P = B.getPtrTy();
        auto* U64 = B.getInt64Ty();
        auto* U32 = B.getInt32Ty();
        auto* Fn = llvm::Function::Create(
            llvm::FunctionType::get(U64, {P, P, U32, U32, P, U32, U32, U64}, false),
            llvm::GlobalValue::InternalLinkage, "__feather.call_any_slow", M);
        Fn->setCallingConv(llvm::CallingConv::Fast);
        Fn->addFnAttr(llvm::Attribute::NoInline);
        Fn->addFnAttr(llvm::Attribute::Cold);
        IR HB(llvm::BasicBlock::Create(B.getContext(), "entry", Fn));
        auto* AbiPtr = Fn->getArg(0);
        auto* ActPtr = Fn->getArg(1);
        HB.CreateStore(Fn->getArg(7),
                       HB.CreateInBoundsGEP(HB.getInt8Ty(), ActPtr,
                                            HB.getInt64(offsetof(FeatherNativeActivation, EncodedInst))));
        auto* Callee = HB.CreateLoad(
            P, HB.CreateInBoundsGEP(HB.getInt8Ty(), AbiPtr, HB.getInt64(offsetof(FeatherRuntimeAbi, CallAny))));
        auto* Sig = llvm::FunctionType::get(U64, {P, U32, U32, P, U32, U32}, false);
        HB.CreateRet(HB.CreateCall(
            Sig, Callee, {ActPtr, Fn->getArg(2), Fn->getArg(3), Fn->getArg(4), Fn->getArg(5), Fn->getArg(6)}));
        return Fn;
    }

    llvm::Function* GetWarmShapeStub()
    {
        auto* M = Entry.getParent();
        if (auto* Existing = M->getFunction("__feather.warm_shape_slow"))
            return Existing;
        auto* P = B.getPtrTy();
        auto* U64 = B.getInt64Ty();
        auto* U32 = B.getInt32Ty();
        auto* Fn = llvm::Function::Create(
            llvm::FunctionType::get(U32, {P, P, U32, U32, U64, U64}, false),
            llvm::GlobalValue::InternalLinkage, "__feather.warm_shape_slow", M);
        Fn->setCallingConv(llvm::CallingConv::Fast);
        Fn->addFnAttr(llvm::Attribute::NoInline);
        Fn->addFnAttr(llvm::Attribute::Cold);
        IR HB(llvm::BasicBlock::Create(B.getContext(), "entry", Fn));
        auto* AbiPtr = Fn->getArg(0);
        auto* ActPtr = Fn->getArg(1);
        HB.CreateStore(Fn->getArg(5),
                       HB.CreateInBoundsGEP(HB.getInt8Ty(), ActPtr,
                                            HB.getInt64(offsetof(FeatherNativeActivation, EncodedInst))));
        auto* Callee = HB.CreateLoad(
            P, HB.CreateInBoundsGEP(HB.getInt8Ty(), AbiPtr, HB.getInt64(offsetof(FeatherRuntimeAbi, WarmShapeCache))));
        auto* Sig = llvm::FunctionType::get(U32, {P, U32, U32, U64}, false);
        HB.CreateRet(HB.CreateCall(Sig, Callee, {ActPtr, Fn->getArg(2), Fn->getArg(3), Fn->getArg(4)}));
        return Fn;
    }

    V* CallWarmShape(const IrNode& N, V* Receiver)
    {
        auto Call = B.CreateCall(GetWarmShapeStub(),
                                 {Arg(0), Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), Receiver,
                                  B.getInt64(std::bit_cast<uint64_t>(InstructionOf(F, N)))});
        Call->setCallingConv(llvm::CallingConv::Fast);
        return Call;
    }

    V* WorkerOperationWithState(const IrNode& N, StateId RootState, std::span<const ValueId> Inputs)
    {
        for (unsigned J = 0; J < Inputs.size(); ++J)
            B.CreateStore(Box(Inputs[J]), Cell(Operands, J));
        auto Parent = N.Roots.empty() ? PushStateRoots(RootState) : PushRoots(N);
        auto P = B.getPtrTy();
        auto Call = B.CreateCall(
            GetWorkerOpStub(),
            {Arg(0), Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), llvm::ConstantPointerNull::get(P),
             Inputs.empty() ? llvm::ConstantPointerNull::get(P) : Operands, B.getInt32(unsigned(N.Elements)),
             B.getInt64(std::bit_cast<uint64_t>(InstructionOf(F, N)))});
        Call->setCallingConv(llvm::CallingConv::Fast);
        PopRoots(Parent);
        CheckNativeResult(N, Call);
        return Call;
    }

    V* WorkerOperation(const IrNode& N, std::span<const ValueId> Inputs, V* Environment = nullptr)
    {
        for (unsigned J = 0; J < Inputs.size(); ++J)
            B.CreateStore(Box(Inputs[J]), Cell(Operands, J));
        auto Parent = PushRoots(N);
        auto P = B.getPtrTy();
        auto Call = B.CreateCall(
            GetWorkerOpStub(),
            {Arg(0), Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc),
             Environment ? Environment : llvm::ConstantPointerNull::get(P),
             Inputs.empty() ? llvm::ConstantPointerNull::get(P) : Operands, B.getInt32(unsigned(N.Elements)),
             B.getInt64(std::bit_cast<uint64_t>(InstructionOf(F, N)))});
        Call->setCallingConv(llvm::CallingConv::Fast);
        PopRoots(Parent);
        CheckNativeResult(N, Call);
        return Call;
    }
    enum class StepPath
    {
        Ordinary,
        ColdFallback
    };

    // 慢路径回退：优先走 WorkerOp 辅助接口，否则发布完整帧状态并调用 StepState 执行单步字节码
    V* Step(const IrNode& N, StepPath Path = StepPath::Ordinary)
    {
        const auto& S = F.States.at(N.State);
        const auto& I = InstructionOf(F, N);
        const auto Opcode = I.Code;
        if (UsesWorkerOp(Opcode))
        {
            auto Env = Opcode == Op::BindFactory && !F.Owner->IsClosedType(I.Bx) ? HiddenEnvironment(N) : nullptr;
            return WorkerOperation(N, N.Inputs, Env);
        }
        if (Opcode == Op::SetField)
        {
            std::array<ValueId, 2> Args{N.Inputs[0], N.Inputs[1]};
            if (N.Op == K::RuntimeOp)
                std::swap(Args[0], Args[1]);
            return WorkerOperation(N, Args);
        }
        // Publishing a tail caller may replace its physical frame. Transfer ownership
        // to dispatch before executing any operation that needs that frame.
        if (Fast || HasInlineTailCaller(F, N.State))
        {
            B.CreateBr(ExitBlock(N.State));
            B.SetInsertPoint(NewBlock());
            return N.Type == Repr::Void ? nullptr : llvm::PoisonValue::get(Type(N.Type));
        }
        unsigned Frames = Publish(N.State);
        PackRoots(N.Roots);
        auto W = Helper(offsetof(FeatherRuntimeAbi, StepState), B.getPtrTy(),
                        {Arg(4), B.getInt32(N.Pc), Scratch, B.getInt32(static_cast<unsigned>(N.Roots.size())),
                         B.getInt32(0), Next});
        if (Path != StepPath::Ordinary)
            W->addFnAttr(llvm::Attribute::Cold);
        Continue(B.CreateIsNotNull(W), Transfer);
        V* Result = nullptr;
        if (N.Type != Repr::Void)
        {
            Result = N.Type == Repr::Bool ? B.CreateICmpNE(Load(Next, B.getInt32Ty()), B.getInt32(N.Pc + 1))
                                          : Load(Cell(W, I.A), B.getInt64Ty());
            auto Capture = [&](unsigned Slot)
            {
                Projections[{static_cast<ValueId>(&N - F.Nodes.data()), Slot}] = Load(Cell(W, Slot), B.getInt64Ty());
            };
            if (I.Code == Op::CallForeign && I.Flags)
            {
                auto S = Foreign::ParseSignature(F.Owner->Constants[I.BC.B].Text);
                for (unsigned J = 0; J < S.Params.size(); ++J)
                    if (S.Params[J].ByRef)
                        Capture(I.A + 1 + J);
            }
            if (Bytecode::Describe(I.Code).A == Bytecode::Role::PairDestination)
                Capture(I.A + 1u);
        }
        if (Frames)
            W = Helper(offsetof(FeatherRuntimeAbi, ReleaseInline), B.getPtrTy(), {Arg(4), B.getInt32(Frames)});
        B.CreateStore(W, Window);
        return Result;
    }

    V* Stack(llvm::Type* T, unsigned Count = 1)
    {
        IR::InsertPointGuard Save(B);
        B.SetInsertPoint(&Entry.getEntryBlock(), Entry.getEntryBlock().begin());
        return B.CreateAlloca(T, B.getInt32(Count));
    }

    V* ReturnFits(unsigned Function, ValueId Input, V* Bits, bool TypedWorker = false)
    {
        if (ProvenReturn(F, Function, Input))
            return B.getTrue();
        V* Ok = B.CreateICmpULT(Bits, B.getInt64(VmValue::RaisedTag));
        const auto& Name = BodyOf(F, Function).ReturnType;
        if (Name.empty() || Name == "dynamic")
            return Ok;
        auto Range = PrimitiveRange(Name);
        auto Fits = Range.Limit ? B.CreateICmpULT(B.CreateSub(Bits, B.getInt64(Range.First)),
                                                  B.getInt64(Range.Limit - Range.First))
                                : B.getFalse();
        if (TypedWorker)
            return Fits;
        auto Check = At(Sites(Function), offsetof(SiteView, CheckReturn), B.getInt8Ty());
        return B.CreateAnd(Ok, B.CreateOr(B.CreateIsNull(Check), Fits));
    }

    void GuardOpenObject(V* Bits, Block* Miss)
    {
        auto Done = NewBlock(), Check = NewBlock();
        B.CreateCondBr(B.CreateICmpEQ(Bits, B.getInt64(VmValue::NullTag)), Done, Check);
        B.SetInsertPoint(Check);
        Continue(Tagged(Bits, VmValue::ScriptTag), Miss);
        B.CreateCondBr(B.CreateIsNull(Field(Bits, Layout::InstanceType, B.getPtrTy())), Done, Miss);
        B.SetInsertPoint(Done);
    }

    void CheckCallArguments(const IrNode& N, Block* CustomMiss = nullptr)
    {
        const auto& Target = BodyOf(F, N.Target);
        auto Args = CallArguments(F, N);
        for (unsigned J : ArgumentChecks(F, N))
        {
            auto Bits = Box(Args[J]);
            auto Miss = CustomMiss ? CustomMiss : ExitBlock(N.State);
            const auto& Type = Target.ParameterTypes[J];
            if (IsOpenObjectContract(*F.Owner, Type))
                GuardOpenObject(Bits, Miss);
            else
                Continue(ParameterFits(B, DirectContext, *F.Owner, N.Target, J, Bits, Box(Args.front()),
                                       Target.CaptureCount ? Object(Box(N.Inputs.front())) : nullptr),
                         Miss);
        }
    }

    // 在可能触发 GC 的调用前后，将当前帧的活跃根值链表节点（FeatherRootSpan）压栈与弹出
    V* PushRoots(const IrNode& N)
    {
        if (N.Roots.empty())
            return nullptr;
        PackRoots(N.Roots);
        auto Head = Addr(Arg(4), offsetof(FeatherNativeActivation, Roots));
        auto Parent = Load(Head, B.getPtrTy(), RuntimeTag);
        B.CreateStore(Parent, Addr(RootRecord, offsetof(FeatherRootSpan, Parent)));
        B.CreateStore(Scratch, Addr(RootRecord, offsetof(FeatherRootSpan, Values)));
        B.CreateStore(B.getInt32(unsigned(N.Roots.size())), Addr(RootRecord, offsetof(FeatherRootSpan, Count)));
        Store(RootRecord, Head, RuntimeTag);
        return Parent;
    }

    void PopRoots(V* Parent)
    {
        if (Parent)
            Store(Parent, Addr(Arg(4), offsetof(FeatherNativeActivation, Roots)), RuntimeTag);
    }

    // 显式原生错误分发：若当前物理帧存在匹配异常处理器则直接写回寄存器并跳至 Landing 块，否则冒泡至外层。
    void DispatchNativeError(BlockId BlockIndex, ValueId Site)
    {
        if (Fast)
        {
            ReturnDirect();
            return;
        }
        const auto& ExcList = F.Blocks[BlockIndex].Exceptions;
        auto It = std::ranges::find(ExcList, Site, &ExceptionEdge::Site);
        if (It != ExcList.end())
        {
            auto Chain = FrameChain(F, It->State);
            const auto& Outer = *Chain.front();
            auto PendingAddr = Addr(Arg(4), offsetof(FeatherNativeActivation, PendingError));
            auto ErrBits = Load(PendingAddr, B.getInt64Ty(), RuntimeTag);
            Store(B.getInt64(0), PendingAddr, RuntimeTag);
            V* Base = Registers();
            RecoveredValues Recovered;
            Spill(Base, Outer, Recovered);
            const auto& Body = BodyOf(F, F.Function);
            unsigned ClearStart = Body.LocalCount;
            for (auto H = Body.Handlers.rbegin(); H != Body.Handlers.rend(); ++H)
            {
                if (Outer.Pc >= H->Start && Outer.Pc < H->End)
                {
                    ClearStart = Body.LocalCount + H->LiveTemporaries;
                    break;
                }
            }
            for (unsigned R = ClearStart; R < Body.MaxRegisters; ++R)
                B.CreateStore(B.getInt64(VmValue::NullTag), Cell(Base, R));
            B.CreateStore(ErrBits, Cell(Base, Outer.CatchRegister));
            B.CreateBr(Blocks[It->Landing]);
            return;
        }
        B.CreateRet(B.getInt32(FEATHER_NATIVE_ERROR_EXIT));
    }

    // 通用原生调用：将窗口打包到 Operands 后调用 FeatherRuntimeAbi::CallAny，并按原生错误/回退/成功三路分发。
    V* EmitCallAny(const IrNode& N, std::span<V* const> WindowValues, bool Method)
    {
        auto U64 = B.getInt64Ty();
        const auto Count = unsigned(WindowValues.size());
        for (unsigned J = 0; J < Count; ++J)
            B.CreateStore(WindowValues[J], Cell(Operands, J));
        auto Parent = PushRoots(N);
        if (Fast)
            Store(Depth(), Addr(Arg(4), offsetof(FeatherNativeActivation, DepthBudget)), RuntimeTag);
        auto Bits = B.CreateCall(
            GetCallAnyStub(),
            {Arg(0), Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), Operands, B.getInt32(Count),
             B.getInt32(Method), B.getInt64(std::bit_cast<uint64_t>(InstructionOf(F, N)))});
        Bits->setCallingConv(llvm::CallingConv::Fast);
        PopRoots(Parent);
        auto CheckFallback = NewBlock("call.check"), ErrBlock = NewBlock("call.error"), OkBlock = NewBlock("call.ok");
        B.CreateCondBr(B.CreateICmpEQ(Bits, B.getInt64(FEATHER_NATIVE_ERROR)), ErrBlock, CheckFallback, ColdWeights());
        B.SetInsertPoint(ErrBlock);
        DispatchNativeError(CurrentBlock, CurrentNode);
        B.SetInsertPoint(CheckFallback);
        B.CreateCondBr(B.CreateICmpEQ(Bits, B.getInt64(UINT64_MAX)), ExitBlock(N.State), OkBlock, ColdWeights());
        B.SetInsertPoint(OkBlock);
        return Bits;
    }

    // 发射原生尾调用蹦床：在 !Fast 帧内直接通过 PrepareTailCall 替换帧或完成 CallAny，零解释器回退。
    V* EmitTailCall(const IrNode& N, std::span<V* const> WindowValues, bool Method)
    {
        if (Fast)
            return EmitCallAny(N, WindowValues, Method);
        const auto Count = unsigned(WindowValues.size());
        for (unsigned J = 0; J < Count; ++J)
            B.CreateStore(WindowValues[J], Cell(Operands, J));
        SetEncodedInst(InstructionOf(F, N));
        auto Parent = PushRoots(N);
        auto Status = Helper(offsetof(FeatherRuntimeAbi, PrepareTailCall), B.getInt32Ty(),
                             {Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), Operands, B.getInt32(Count),
                              B.getInt32(Method)});
        PopRoots(Parent);
        const auto& ExcList = F.Blocks[CurrentBlock].Exceptions;
        if (std::ranges::find(ExcList, CurrentNode, &ExceptionEdge::Site) != ExcList.end())
        {
            auto ErrBlock = NewBlock("tail.error"), OutBlock = NewBlock("tail.out");
            B.CreateCondBr(B.CreateICmpEQ(Status, B.getInt32(FEATHER_NATIVE_ERROR_EXIT)), ErrBlock, OutBlock,
                           ColdWeights());
            B.SetInsertPoint(ErrBlock);
            DispatchNativeError(CurrentBlock, CurrentNode);
            B.SetInsertPoint(OutBlock);
        }
        B.CreateRet(Status);
        B.SetInsertPoint(NewBlock("tail.dead"));
        return llvm::PoisonValue::get(B.getInt64Ty());
    }

    // 发射直接函数调用与尾递归自调用循环（尾递归复用当前帧并回跳至基本块 0）
    V* Direct(const IrNode& N)
    {
        const auto& Target = BodyOf(F, N.Target);
        const auto& CallI = InstructionOf(F, N);
        auto BuildWindow = [&]()
        {
            std::vector<V*> WindowValues;
            if (CallI.Code == Op::CallDirect || CallI.Code == Op::CallVirtual)
            {
                WindowValues.reserve(1 + N.Inputs.size());
                WindowValues.push_back(Load(Cell(Arg(5), N.Target), B.getInt64Ty(), ImmutableTag));
                for (auto ValId : N.Inputs)
                    WindowValues.push_back(Box(ValId));
            }
            else
            {
                WindowValues.reserve(N.Inputs.size());
                for (auto ValId : N.Inputs)
                    WindowValues.push_back(Box(ValId));
            }
            return WindowValues;
        };
        if (CanReuseTailFrame(F, N))
        {
            auto Active = Arg(4);
            auto Reuse = Fast ? B.CreateZExt(B.CreateIsNull(HiddenEnvironment(N)), B.getInt32Ty())
                              : At(Active, offsetof(FeatherNativeActivation, TailReusable), B.getInt32Ty());
            auto Simple = At(Arg(1), offsetof(SiteView, SimpleArity), B.getInt8Ty());
            auto TailFallback = Fast ? ExitBlock(N.State) : NewBlock("selftail.fallback");
            Continue(B.CreateAnd(B.CreateIsNotNull(Reuse), B.CreateIsNotNull(Simple)), TailFallback);
            if (!Fast)
            {
                IR::InsertPointGuard Save(B);
                B.SetInsertPoint(TailFallback);
                auto Win = BuildWindow();
                EmitTailCall(N, Win, CallI.Code == Op::CallMethod);
                B.CreateUnreachable();
            }
            EmitPoll(N.State, &N);
            if (Fast)
            {
                for (unsigned J = 0; J < N.Inputs.size(); ++J)
                    Actuals[J]->addIncoming(UnboxScalar(B, Box(N.Inputs[J]), Actuals[J]->getType()),
                                            B.GetInsertBlock());
            }
            else
            {
                auto W = Registers();
                for (unsigned J = 0; J < N.Inputs.size(); ++J)
                    B.CreateStore(Values[N.Inputs[J]], Cell(W, J));
            }
            IncomingPc->addIncoming(B.getInt32(0), B.GetInsertBlock());
            B.CreateBr(Blocks[0]);
            B.SetInsertPoint(NewBlock());
            return llvm::PoisonValue::get(B.getInt64Ty());
        }
        if (!DirectEntries[N.Target] || !CanCallDirect(F, N))
        {
            auto WindowValues = BuildWindow();
            if (CallI.Flags & Instruction::Tail)
                return EmitTailCall(N, WindowValues, CallI.Code == Op::CallMethod);
            return EmitCallAny(N, WindowValues, CallI.Code == Op::CallMethod);
        }
        auto Actual = CallArguments(F, N);
        const bool IsTail = (CallI.Flags & Instruction::Tail) != 0;
        auto IsLeafFunction = [](const FunctionPrototype& Proto)
        {
            for (const auto& Inst : Proto.Code)
                if (Inst.Code == Op::Call || Inst.Code == Op::CallMethod || Inst.Code == Op::CallGlobal ||
                    Inst.Code == Op::CallVirtual || Inst.Code == Op::CallDirect || Inst.Code == Op::CallForeign ||
                    Inst.Code == Op::CallScalar)
                    return false;
            return true;
        };
        const bool Leaf = !ModuleMayCollect[N.Target] && IsLeafFunction(Target);
        const bool NeedArgChecks = !ArgumentChecks(F, N).empty();
        const bool HasArgFallback = !IsTail && (!Leaf || NeedArgChecks);
        Block* ArgFallback = HasArgFallback ? NewBlock("direct.arg.fallback") : nullptr;
        CheckCallArguments(N, ArgFallback);
        V* ChildBudget = Leaf ? B.getInt32(1) : WorkerBudget(N, ArgFallback, ModuleMayCollect[N.Target]);
        std::vector<V*> Args{DirectContext, ChildBudget};
        auto Worker = DirectEntries[N.Target];
        for (auto ValId : Actual)
            Args.push_back(UnboxScalar(B, Box(ValId), Worker->getArg(unsigned(Args.size()))->getType()));
        if (Worker->arg_size() == 3u + Target.ParameterCount)
        {
            auto Callable = Target.CaptureCount ? Box(N.Inputs.front())
                                                : Load(Cell(Arg(5), N.Target), B.getInt64Ty(), ImmutableTag);
            Args.push_back(Object(Callable));
        }
        auto Parent = ModuleMayCollect[N.Target] ? PushRoots(N) : nullptr;
        auto Call = B.CreateCall(Worker, Args);
        Call->setCallingConv(llvm::CallingConv::Fast);
        PopRoots(Parent);
        V* FastResult = FinishDirect(N, Call);
        if (!HasArgFallback)
            return FastResult;
        auto Done = NewBlock("direct.done");
        auto FastFrom = B.GetInsertBlock();
        B.CreateBr(Done);
        B.SetInsertPoint(ArgFallback);
        auto WindowValues = BuildWindow();
        auto FallbackResult = EmitCallAny(N, WindowValues, CallI.Code == Op::CallMethod);
        auto FallbackFrom = B.GetInsertBlock();
        B.CreateBr(Done);
        B.SetInsertPoint(Done);
        auto Phi = B.CreatePHI(B.getInt64Ty(), 2, "direct.res");
        Phi->addIncoming(FastResult, FastFrom);
        Phi->addIncoming(FallbackResult, FallbackFrom);
        return Phi;
    }

    V* WorkerBudget(const IrNode& N, Block* Fallback = nullptr, bool MayCollect = true)
    {
        auto Cost = CallDepth(F, N.State);
        if (MayCollect)
            EmitPoll(N.State, &N);
        auto Budget = Depth();
        Continue(B.CreateICmpUGE(Budget, B.getInt32(Cost + MaxInlineDepth)), Fallback ? Fallback : ExitBlock(N.State));
        return B.CreateSub(Budget, B.getInt32(Cost));
    }

    V* FinishDirect(const IrNode& N, V* Call)
    {
        auto Slow = NewBlock(), ErrBlock = NewBlock("direct.error"), Done = NewBlock();
        const bool Typed = Call->getType()->isStructTy();
        auto Failed = Typed ? B.CreateNot(B.CreateExtractValue(Call, 1)) : B.CreateICmpEQ(Call, B.getInt64(UINT64_MAX));
        B.CreateCondBr(Failed, Slow, Done, ColdWeights());
        B.SetInsertPoint(Slow);
        auto Pending = Load(Addr(Arg(4), offsetof(FeatherNativeActivation, PendingError)), B.getInt64Ty(), RuntimeTag);
        if (!KeepBytecode)
        {
            B.CreateCondBr(B.CreateICmpNE(Pending, B.getInt64(0)), ErrBlock, ExitBlock(N.State));
            B.SetInsertPoint(ErrBlock);
            DispatchNativeError(CurrentBlock, CurrentNode);
        }
        else
        {
            auto Deopt = NewBlock("direct.deopt");
            B.CreateCondBr(B.CreateICmpNE(Pending, B.getInt64(0)), ErrBlock, Deopt);
            B.SetInsertPoint(ErrBlock);
            DispatchNativeError(CurrentBlock, CurrentNode);
            B.SetInsertPoint(Deopt);
            if (Fast)
                SaveFrames(N.State);
            else
            {
                Publish(N.State);
                B.CreateRet(Helper(offsetof(FeatherRuntimeAbi, ResumeDirect), B.getInt32Ty(), {Arg(4), B.getInt32(N.Pc)}));
            }
        }
        B.SetInsertPoint(Done);
        return Typed ? ScalarBits(B, B.CreateExtractValue(Call, 0)) : Call;
    }

    // 通过 CallableEntry 快速路径调用脚本可调用对象（含跨模块导入上下文切换与按需 GC 根发布）
    V* CallScriptValue(const IrNode& N, V* Callable, unsigned First, Block* Native)
    {
        auto P = B.getPtrTy();
        auto U64 = B.getInt64Ty();
        Continue(Tagged(Callable, VmValue::NativeTag), Native);
        auto Binding = Field(Callable, Layout::CallableSites, P);
        Continue(B.CreateIsNotNull(Binding), Native);
        auto EntryPoint = At(Binding, offsetof(SiteView, CallableEntry), P);
        auto Count = unsigned(N.Inputs.size()) - First;
        auto Functions = At(Binding, offsetof(SiteView, Functions), P);
        auto Arity = B.CreateICmpEQ(At(Binding, offsetof(SiteView, ParameterCount), B.getInt32Ty()), B.getInt32(Count));
        const bool Import = IsBoundImport(F, N);
        auto Valid = B.CreateAnd(Arity, B.CreateIsNotNull(EntryPoint));
        if (!Import)
            Valid = B.CreateAnd(Valid, B.CreateICmpEQ(Functions, At(Arg(1), offsetof(SiteView, Functions), P)));
        Continue(Valid, Native);
        auto Context = DirectContext;
        auto Budget = WorkerBudget(N, Native);
        if (Import)
        {
            auto Constants = At(Binding, offsetof(SiteView, Constants), P);
            Context = Stack(U64, sizeof(FeatherDirectContext) / 8);
            Store(Arg(0), Addr(Context, offsetof(FeatherDirectContext, Abi)), RuntimeTag);
            Store(Functions, Addr(Context, offsetof(FeatherDirectContext, Functions)), RuntimeTag);
            Store(Constants, Addr(Context, offsetof(FeatherDirectContext, Constants)), RuntimeTag);
            Store(Arg(3), Addr(Context, offsetof(FeatherDirectContext, CollectFlag)), RuntimeTag);
            Store(Arg(4), Addr(Context, offsetof(FeatherDirectContext, Activation)), RuntimeTag);
            Store(Constants, Addr(Arg(4), offsetof(FeatherNativeActivation, Constants)), RuntimeTag);
        }
        auto Proof = ProvenCallSignature(F, N);
        std::vector<V*> Args{Context, Budget, Object(Callable), B.getInt32(Proof)};
        for (unsigned J = First; J < N.Inputs.size(); ++J)
            Args.push_back(Box(N.Inputs[J]));
        std::vector<llvm::Type*> Types;
        for (auto Arg : Args)
            Types.push_back(Arg->getType());
        auto Signature = llvm::FunctionType::get(U64, Types, false);
        auto Invoke = [&]()
        {
            auto Call = B.CreateCall(Signature, EntryPoint, Args);
            Call->setCallingConv(llvm::CallingConv::Fast);
            return Call;
        };
        V* Bits;
        if (N.Roots.empty())
        {
            Bits = Invoke();
        }
        else
        {
            auto Leaf = NewBlock("call.leaf"), Rooted = NewBlock("call.rooted"), Returned = NewBlock();
            B.CreateCondBr(B.CreateIsNull(At(Binding, offsetof(SiteView, MayCollect), B.getInt8Ty())), Leaf, Rooted);
            B.SetInsertPoint(Leaf);
            auto LeafResult = Invoke();
            B.CreateBr(Returned);
            B.SetInsertPoint(Rooted);
            auto Parent = PushRoots(N);
            auto RootedResult = Invoke();
            PopRoots(Parent);
            B.CreateBr(Returned);
            B.SetInsertPoint(Returned);
            auto Phi = B.CreatePHI(U64, 2);
            Phi->addIncoming(LeafResult, Leaf);
            Phi->addIncoming(RootedResult, Rooted);
            Bits = Phi;
        }
        if (Import)
            Store(Arg(5), Addr(Arg(4), offsetof(FeatherNativeActivation, Constants)), RuntimeTag);
        Continue(B.CreateICmpNE(Bits, B.getInt64(ArgumentMiss)), Native);
        return FinishDirect(N, Bits);
    }

    V* DynamicCall(const IrNode& N, bool Method)
    {
        auto U64 = B.getInt64Ty();
        auto Slow = NewBlock("native.call"), Done = NewBlock("call.done");
        auto Result = llvm::PHINode::Create(U64, Method ? 3 : 2, "result", Done);
        auto Join = [&](V* Bits)
        {
            Result->addIncoming(Bits, B.GetInsertBlock());
            B.CreateBr(Done);
        };
        if (Method)
        {
            auto FieldCall = NewBlock("call.field"), ReceiverCall = NewBlock("call.method");
            B.CreateCondBr(B.CreateICmpEQ(Box(N.Inputs[0]), B.getInt64(VmValue::NullTag)), FieldCall, ReceiverCall);
            B.SetInsertPoint(FieldCall);
            Join(CallScriptValue(N, Box(N.Inputs[1]), 2, Slow));
            B.SetInsertPoint(ReceiverCall);
        }
        Join(CallScriptValue(N, Box(N.Inputs[0]), 1, Slow));
        B.SetInsertPoint(Slow);
        std::vector<V*> WindowValues;
        WindowValues.reserve(N.Inputs.size());
        for (auto V : N.Inputs)
            WindowValues.push_back(Box(V));
        if (!Fast && F.States[N.State].Caller == NoId && (InstructionOf(F, N).Flags & Instruction::Tail))
        {
            EmitTailCall(N, WindowValues, Method);
            B.CreateUnreachable();
        }
        else
            Join(EmitCallAny(N, WindowValues, Method));
        B.SetInsertPoint(Done);
        return Result;
    }

    V* NativeMember(const IrNode& N, V* Receiver, V* Second)
    {
        auto Parent = PushRoots(N);
        auto Bits = Helper(offsetof(FeatherRuntimeAbi, TryNativeMember), B.getInt64Ty(),
                           {Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), Receiver, Second});
        PopRoots(Parent);
        Continue(B.CreateICmpNE(Bits, B.getInt64(UINT64_MAX)), ExitBlock(N.State));
        return Bits;
    }

    V* CachedMethod(const IrNode& N, V* Key, Block* MissBlock)
    {
        auto P = B.getPtrTy();
        auto Cache = Addr(At(Sites(N.Function), offsetof(SiteView, Methods), P), N.Pc * sizeof(MethodSite));
        auto Hit = NewBlock();
        auto Target = llvm::PHINode::Create(P, PicEntries, "method", Hit);
        for (unsigned J = 0; J < PicEntries; ++J)
        {
            auto E = Addr(Cache, J * sizeof(MethodEntry));
            Target->addIncoming(E, B.GetInsertBlock());
            auto Miss = J + 1 == PicEntries ? MissBlock : NewBlock();
            B.CreateCondBr(B.CreateICmpEQ(Key, At(E, offsetof(MethodEntry, Receiver), P)), Hit, Miss);
            B.SetInsertPoint(Miss);
        }
        B.SetInsertPoint(Hit);
        return At(Target, offsetof(MethodEntry, Target), B.getInt64Ty());
    }

    V* DirectCallWorker(const IrNode& N, unsigned TargetId, V* Expected, Block* Fallback = nullptr)
    {
        auto Worker = DirectEntries[TargetId];
        std::vector<V*> Args{DirectContext, WorkerBudget(N, Fallback, ModuleMayCollect[TargetId])};
        for (auto Id : N.Inputs)
            Args.push_back(UnboxScalar(B, Box(Id), Worker->getArg(unsigned(Args.size()))->getType()));
        if (Worker->arg_size() == 3u + N.Inputs.size())
            Args.push_back(Object(Expected));
        auto Parent = ModuleMayCollect[TargetId] ? PushRoots(N) : nullptr;
        auto Call = B.CreateCall(Worker, Args);
        Call->setCallingConv(llvm::CallingConv::Fast);
        PopRoots(Parent);
        return FinishDirect(N, Call);
    }

    V* Virtual(const IrNode& N)
    {
        const auto& I = InstructionOf(F, N);
        const auto& Ref = F.Owner->MethodRefs[I.BC.B];
        const auto Slot = F.Owner->MethodSlot(I.BC.B);
        const bool IsInterface = F.Owner->Classes[Ref.Owner].Interface;
        auto P = B.getPtrTy();
        auto U64 = B.getInt64Ty(), I32 = B.getInt32Ty();
        auto Slow = NewBlock("virtual.slow");
        auto Self = Box(N.Inputs.front());
        Continue(Tagged(Self, VmValue::ScriptTag), Slow);
        auto Shape = Field(Self, Layout::Shape, P);
        Continue(B.CreateIsNotNull(Shape), Slow);

        V* Target = nullptr;
        if (!IsInterface)
        {
            // 单继承类虚调用：直接按静态槽位从冻结 VTable[Slot] O(1) 取目标。
            auto VTable = Load(Addr(Shape, Layout::ShapeVTable), P, ImmutableTag);
            Continue(B.CreateIsNotNull(VTable), Slow);
            auto VTableSize = Load(Addr(Shape, Layout::ShapeVTableSize), I32, ImmutableTag);
            Continue(B.CreateICmpULT(B.getInt32(Slot), VTableSize), Slow);
            Target = Load(Addr(VTable, Slot * sizeof(VmValue)), U64, ImmutableTag);
        }
        else
        {
            // 接口调用：在原生码内扫描 ObjectShape 扁平 itable，超多态时仍 0 次 C++ 往返。
            auto Lookup = NewBlock("virtual.lookup"), Resolved = NewBlock("virtual.resolved");
            auto IfaceArr = At(Sites(N.Function), offsetof(SiteView, MethodInterfaces), P);
            auto ExpectedIface = Load(Addr(IfaceArr, I.BC.B * sizeof(void*)), P, ImmutableTag);
            auto CheckCount = NewBlock("itable.check");
            B.CreateCondBr(B.CreateIsNotNull(ExpectedIface), CheckCount, Lookup);

            B.SetInsertPoint(CheckCount);
            auto Count = Load(Addr(Shape, Layout::ShapeInterfaceCount), I32, ImmutableTag);
            auto Entries = Load(Addr(Shape, Layout::ShapeInterfaces), P, ImmutableTag);
            auto LoopHead = NewBlock("itable.loop"), LoopNext = NewBlock("itable.next"),
                 Found = NewBlock("itable.found");
            auto CheckFrom = B.GetInsertBlock();
            B.CreateCondBr(B.CreateICmpNE(Count, B.getInt32(0)), LoopHead, Lookup);

            B.SetInsertPoint(LoopHead);
            auto Idx = B.CreatePHI(I32, 2, "itable.i");
            Idx->addIncoming(B.getInt32(0), CheckFrom);
            auto Offset = B.CreateMul(B.CreateZExt(Idx, U64), B.getInt64(Layout::ITableStride));
            auto Entry = B.CreateGEP(B.getInt8Ty(), Entries, Offset);
            auto EntryIface = Load(Addr(Entry, Layout::ITableInterface), P, ImmutableTag);
            B.CreateCondBr(B.CreateICmpEQ(EntryIface, ExpectedIface), Found, LoopNext);

            B.SetInsertPoint(LoopNext);
            auto NextIdx = B.CreateAdd(Idx, B.getInt32(1));
            Idx->addIncoming(NextIdx, LoopNext);
            B.CreateCondBr(B.CreateICmpULT(NextIdx, Count), LoopHead, Lookup);

            B.SetInsertPoint(Found);
            auto Methods = Load(Addr(Entry, Layout::ITableMethods), P, ImmutableTag);
            auto ITableTarget = Load(Addr(Methods, Slot * sizeof(VmValue)), U64, ImmutableTag);
            auto FoundFrom = B.GetInsertBlock();
            B.CreateBr(Resolved);

            B.SetInsertPoint(Lookup);
            SetEncodedInst(I);
            auto LookedUp = Helper(offsetof(FeatherRuntimeAbi, LookupVirtual), U64,
                                   {Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), Self});
            Continue(B.CreateICmpNE(LookedUp, B.getInt64(UINT64_MAX)), Slow);
            auto LookupFrom = B.GetInsertBlock();
            B.CreateBr(Resolved);

            B.SetInsertPoint(Resolved);
            auto Phi = B.CreatePHI(U64, 2, "virtual.target");
            Phi->addIncoming(ITableTarget, FoundFrom);
            Phi->addIncoming(LookedUp, LookupFrom);
            Target = Phi;
        }

        std::vector<unsigned> Candidates;
        for (unsigned TargetId : PredictMethodTargets(*F.Owner, Ref.Owner, Ref.Name, PicEntries))
        {
            if (TargetId >= DirectEntries.size() || !DirectEntries[TargetId])
                continue;
            const auto& Body = BodyOf(F, TargetId);
            if (Body.CaptureCount || Body.ParameterCount != N.Inputs.size() || Body.Code.size() > 32)
                continue;
            if (!(I.Flags & Instruction::ArgumentsProven) && Body.NeedsParameterCheck())
                continue;
            Candidates.push_back(TargetId);
        }

        auto Done = NewBlock();
        auto CallFallback = NewBlock("virtual.callany");
        auto Result = llvm::PHINode::Create(B.getInt64Ty(), unsigned(Candidates.size()) + 3, "virtual.result", Done);
        for (unsigned TargetId : Candidates)
        {
            auto Expected = Load(Cell(Arg(5), TargetId), B.getInt64Ty(), ImmutableTag);
            auto Match = NewBlock("virtual.direct"), Next = NewBlock("virtual.next");
            B.CreateCondBr(B.CreateICmpEQ(Target, Expected), Match, Next);
            B.SetInsertPoint(Match);
            auto Bits = DirectCallWorker(N, TargetId, Expected, CallFallback);
            Result->addIncoming(Bits, B.GetInsertBlock());
            B.CreateBr(Done);
            B.SetInsertPoint(Next);
        }
        auto Bits = CallScriptValue(N, Target, 0, CallFallback);
        Result->addIncoming(Bits, B.GetInsertBlock());
        B.CreateBr(Done);
        B.SetInsertPoint(CallFallback);
        {
            std::vector<V*> WindowValues;
            WindowValues.reserve(1 + N.Inputs.size());
            WindowValues.push_back(Target);
            for (auto ValId : N.Inputs)
                WindowValues.push_back(Box(ValId));
            if (!Fast && F.States[N.State].Caller == NoId && (I.Flags & Instruction::Tail))
            {
                EmitTailCall(N, WindowValues, false);
                B.CreateUnreachable();
            }
            else
            {
                auto AnyBits = EmitCallAny(N, WindowValues, false);
                Result->addIncoming(AnyBits, B.GetInsertBlock());
                B.CreateBr(Done);
            }
        }
        B.SetInsertPoint(Slow);
        {
            for (unsigned J = 0; J < N.Inputs.size(); ++J)
                B.CreateStore(Box(N.Inputs[J]), Cell(Operands, J));
            SetEncodedInst(I);
            auto Parent = PushRoots(N);
            auto Fallback = Helper(offsetof(FeatherRuntimeAbi, CallVirtualSlow), U64,
                                   {Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), Operands,
                                    B.getInt32(unsigned(N.Inputs.size()))});
            PopRoots(Parent);
            CheckNativeResult(N, Fallback);
            Result->addIncoming(Fallback, B.GetInsertBlock());
            B.CreateBr(Done);
        }
        B.SetInsertPoint(Done);
        return Result;
    }

    V* BoxedEqual(const IrNode& N, V* L, V* R)
    {
        auto Left = F.Nodes[N.Inputs[0]].Fact.Tag, Right = F.Nodes[N.Inputs[1]].Fact.Tag;
        auto Valid = [&](V* S)
        {
            return B.CreateICmpULT(S, B.getInt64(VmValue::RaisedTag));
        };
        // A literal null is already checked. The other operand may carry a pending error.
        const bool NullL = F.Nodes[N.Inputs[0]].Op == K::Null, NullR = F.Nodes[N.Inputs[1]].Op == K::Null;
        if (NullL || NullR)
        {
            if (!Bytecode::PlainValue(NullL ? Right : Left))
                Continue(Valid(NullL ? R : L), ExitBlock(N.State));
            return B.CreateICmpEQ(L, R);
        }

        bool StringL = Left == Bytecode::Kind::String, StringR = Right == Bytecode::Kind::String;
        if (!StringL && !StringR)
        {
            auto Numbers = B.CreateAnd(B.CreateICmpULT(L, B.getInt64(VmValue::NullTag)),
                                       B.CreateICmpULT(R, B.getInt64(VmValue::NullTag)));
            auto Booleans = B.CreateAnd(Tagged(L, VmValue::BoolTag), Tagged(R, VmValue::BoolTag));
            auto Identity = [&](V* Bits)
            {
                return B.CreateOr(Tagged(Bits, VmValue::ScriptTag), B.CreateICmpEQ(Bits, B.getInt64(VmValue::NullTag)));
            };
            auto Objects = B.CreateAnd(Identity(L), Identity(R));
            auto FastPath = NewBlock("eq.fast"), SlowPath = NewBlock("eq.slow"), Done = NewBlock("eq.done");
            B.CreateCondBr(B.CreateOr(Numbers, B.CreateOr(Booleans, Objects)), FastPath, SlowPath,
                           llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
            B.SetInsertPoint(FastPath);
            // Emit integer identity first to preserve the x64 boxed-bool hot-loop schedule.
            auto SameBits = B.CreateICmpEQ(L, R);
            auto Floating = B.CreateFCmpOEQ(B.CreateBitCast(L, B.getDoubleTy()), B.CreateBitCast(R, B.getDoubleTy()));
            auto FastResult = B.CreateSelect(Numbers, Floating, SameBits);
            B.CreateBr(Done);
            B.SetInsertPoint(SlowPath);
            auto SlowStatus = Helper(offsetof(FeatherRuntimeAbi, EqualValues), B.getInt32Ty(), {L, R});
            Continue(B.CreateICmpNE(SlowStatus, B.getInt32(UINT32_MAX)), ExitBlock(N.State));
            auto SlowFrom = B.GetInsertBlock();
            auto SlowResult = B.CreateICmpNE(SlowStatus, B.getInt32(0));
            B.CreateBr(Done);
            B.SetInsertPoint(Done);
            auto Result = B.CreatePHI(B.getInt1Ty(), 2, "eq");
            Result->addIncoming(FastResult, FastPath);
            Result->addIncoming(SlowResult, SlowFrom);
            return Result;
        }
        auto Done = NewBlock(), Distinct = NewBlock(), Bytes = NewBlock();
        auto Result = llvm::PHINode::Create(B.getInt1Ty(), 3, "", Done);
        V* LS = StringL ? B.getTrue() : Tagged(L, VmValue::StringTag);
        V* RS = StringR ? B.getTrue() : Tagged(R, VmValue::StringTag);
        if (!Bytecode::PlainValue(Left))
            Continue(Valid(L), ExitBlock(N.State));
        if (!Bytecode::PlainValue(Right))
            Continue(Valid(R), ExitBlock(N.State));
        auto Same = B.CreateICmpEQ(L, R);
        Result->addIncoming(Same, B.GetInsertBlock());
        B.CreateCondBr(B.CreateAnd(B.CreateAnd(LS, RS), B.CreateNot(Same)), Distinct, Done);
        B.SetInsertPoint(Distinct);
        auto SameField = [&](int Offset)
        {
            auto Field = [&](V* S)
            {
                return Load(ObjectField(S, Offset), B.getInt64Ty(), ImmutableTag);
            };
            return B.CreateICmpEQ(Field(L), Field(R));
        };
        Result->addIncoming(B.getFalse(), Distinct);
        B.CreateCondBr(SameField(Layout::StringLength), Bytes, Done);
        B.SetInsertPoint(Bytes);
        auto Match = Helper(offsetof(FeatherRuntimeAbi, EqualStringBytes), B.getInt32Ty(), {L, R});
        Result->addIncoming(B.CreateIsNotNull(Match), Bytes);
        B.CreateBr(Done);
        B.SetInsertPoint(Done);
        return Result;
    }

    V* ConvertibleInteger(V* X)
    {
        auto F64 = B.getDoubleTy();
        return B.CreateAnd(B.CreateFCmpOGT(X, llvm::ConstantFP::get(F64, -0x1p63)),
                           B.CreateFCmpOLT(X, llvm::ConstantFP::get(F64, 0x1p63)));
    }

    V* IntegerBits(V* X)
    {
        auto FastPath = NewBlock(), Slow = NewBlock(), Done = NewBlock();
        B.CreateCondBr(ConvertibleInteger(X), FastPath, Slow);
        B.SetInsertPoint(FastPath);
        auto Bits = B.CreateTrunc(B.CreateFPToSI(X, B.getInt64Ty()), B.getInt32Ty());
        B.CreateBr(Done);
        B.SetInsertPoint(Slow);
        auto Wrapped =
            Helper(offsetof(FeatherRuntimeAbi, IntegerBits), B.getInt32Ty(), {B.CreateBitCast(X, B.getInt64Ty())});
        B.CreateBr(Done);
        B.SetInsertPoint(Done);
        auto Result = B.CreatePHI(B.getInt32Ty(), 2);
        Result->addIncoming(Bits, FastPath);
        Result->addIncoming(Wrapped, Slow);
        return B.CreateZExt(Result, B.getInt64Ty());
    }

    V* Remainder(V* X, V* Y)
    {
        auto U64 = B.getInt64Ty();
        auto F64 = B.getDoubleTy();
        auto Convert = NewBlock(), Integers = NewBlock(), Slow = NewBlock(), Done = NewBlock();
        B.CreateCondBr(B.CreateAnd(ConvertibleInteger(X), ConvertibleInteger(Y)), Convert, Slow);
        B.SetInsertPoint(Convert);
        auto L = B.CreateFPToSI(X, U64), R = B.CreateFPToSI(Y, U64);
        auto Exact =
            B.CreateAnd(B.CreateFCmpOEQ(X, B.CreateSIToFP(L, F64)), B.CreateFCmpOEQ(Y, B.CreateSIToFP(R, F64)));
        B.CreateCondBr(B.CreateAnd(Exact, B.CreateIsNotNull(R)), Integers, Slow);
        B.SetInsertPoint(Integers);
        auto Rem = B.CreateSRem(L, R);
        auto Sign = B.CreateAnd(B.CreateBitCast(X, U64), B.getInt64(UINT64_C(1) << 63));
        auto Value = B.CreateSelect(B.CreateIsNull(Rem), B.CreateBitCast(Sign, F64), B.CreateSIToFP(Rem, F64));
        B.CreateBr(Done);
        B.SetInsertPoint(Slow);
        auto General = B.CreateBitCast(
            Helper(offsetof(FeatherRuntimeAbi, Remainder), U64, {B.CreateBitCast(X, U64), B.CreateBitCast(Y, U64)}),
            F64);
        B.CreateBr(Done);
        B.SetInsertPoint(Done);
        auto Result = B.CreatePHI(F64, 2);
        Result->addIncoming(Value, Integers);
        Result->addIncoming(General, Slow);
        return Result;
    }

    // 发射直接 C ABI 外部函数（FFI）调用：参数解箱/校验、SysV 窄整数扩展属性、嵌套深度维护及结果/ByRef 装箱
    V* ForeignCall(const IrNode& N)
    {
        using namespace Foreign;
        const auto& I = InstructionOf(F, N);
        auto S = ParseSignature(F.Owner->Constants[N.Key].Text);
        auto P = B.getPtrTy();
        auto U64 = B.getInt64Ty();
        auto EmitSlow = [&]() -> V*
        {
            const unsigned ArgCount = unsigned(S.Params.size());
            for (unsigned J = 0; J < ArgCount; ++J)
                B.CreateStore(Box(N.Inputs[J]), Cell(Operands, J));
            SetEncodedInst(I);
            auto Parent = PushRoots(N);
            auto Bits = Helper(offsetof(FeatherRuntimeAbi, CallForeignSlow), U64,
                               {Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc),
                                ArgCount ? Operands : llvm::ConstantPointerNull::get(P), B.getInt32(ArgCount)});
            PopRoots(Parent);
            CheckNativeResult(N, Bits);
            return Bits;
        };
        if (!S.Direct(I.Flags))
        {
            auto Bits = EmitSlow();
            if (I.Flags)
                for (unsigned J = 0; J < S.Params.size(); ++J)
                    if (S.Params[J].ByRef)
                        Projections[{ValueId(&N - F.Nodes.data()), I.A + 1 + J}] = Load(Cell(Operands, J), U64);
            return Bits;
        }
        auto Slow = NewBlock("ffi.slow"), Done = NewBlock("ffi.done");
        auto Guard = [&](V* Ok)
        {
            Continue(Ok, Slow);
        };
        auto Double = B.getDoubleTy();
        auto CType = [&](Kind K) -> llvm::Type*
        {
            if (K == Kind::Void)
                return B.getVoidTy();
            if (K == Kind::Ptr || K == Kind::Utf8)
                return P;
            if (Floating(K))
                return K == Kind::F32 ? B.getFloatTy() : Double;
            return B.getIntNTy(Width(K));
        };
        auto Site = Addr(At(Sites(N.Function), offsetof(SiteView, Foreign), P), sizeof(ForeignSite) * N.Key);
        auto EntryPoint = Values.at(N.Inputs.back());
        Guard(B.CreateIsNotNull(EntryPoint));
        std::vector<V*> Args, Cells;
        std::vector<llvm::Type*> Types;
        for (unsigned J = 0; J < S.Params.size(); ++J)
        {
            auto K = S.Params[J].Base;
            const auto& ArgNode = F.Nodes[N.Inputs[J]];
            V* Bits = Values.at(N.Inputs[J]);
            V* Raw;
            if (ArgNode.Type == Repr::I64)
                Raw = B.CreateTruncOrBitCast(Bits, CType(K));
            else if (K == Kind::Ptr || K == Kind::Utf8)
            {
                auto Null = B.GetInsertBlock(), Check = NewBlock(), Done = NewBlock();
                B.CreateCondBr(B.CreateICmpEQ(Bits, B.getInt64(VmValue::NullTag)), Done, Check);
                B.SetInsertPoint(Check);
                V* Address;
                if (K == Kind::Utf8)
                {
                    Guard(Tagged(Bits, VmValue::StringTag));
                    Guard(B.CreateICmpEQ(Field(Bits, Layout::StringNul, B.getInt8Ty()),
                                         B.getInt8(uint8_t(VmString::NulState::Absent))));
                    Address = Load(ObjectField(Bits, Layout::StringData), P, ImmutableTag);
                }
                else
                {
                    Guard(Tagged(Bits, VmValue::NativeTag));
                    Guard(B.CreateICmpEQ(Field(Bits, Layout::NativeMemoryKind, B.getInt8Ty()),
                                         B.getInt8(unsigned(VmNativeBox::MemoryKind::ForeignPointer))));
                    auto Slot = Field(Bits, Layout::NativeMemory, P);
                    Address = B.CreateLoad(P, Slot);
                }
                auto Valid = B.GetInsertBlock();
                B.CreateBr(Done);
                B.SetInsertPoint(Done);
                auto Result = B.CreatePHI(P, 2);
                Result->addIncoming(llvm::ConstantPointerNull::get(P), Null);
                Result->addIncoming(Address, Valid);
                Raw = Result;
            }
            else
            {
                if (ArgNode.Fact.Tag != Bytecode::Kind::Number)
                    Guard(B.CreateICmpULT(Bits, B.getInt64(VmValue::NullTag)));
                auto X = B.CreateBitCast(Bits, Double);
                if (K == Kind::F64)
                    Raw = X;
                else if (K == Kind::F32)
                {
                    auto Abs = B.CreateAnd(Bits, B.getInt64(INT64_MAX));
                    Guard(B.CreateOr(B.CreateICmpULE(Abs, B.getInt64(std::bit_cast<uint64_t>(
                                                              double(std::numeric_limits<float>::max())))),
                                     B.CreateICmpUGE(Abs, B.getInt64(UINT64_C(0x7ff0000000000000)))));
                    Raw = B.CreateFPTrunc(X, B.getFloatTy());
                }
                else
                {
                    auto [Low, High] = IntegerBounds(K);
                    Guard(B.CreateAnd(B.CreateFCmpOGE(X, llvm::ConstantFP::get(Double, double(Low))),
                                      B.CreateFCmpOLE(X, llvm::ConstantFP::get(Double, double(High)))));
                    Raw = B.CreateFPToSI(X, U64);
                    Guard(B.CreateFCmpOEQ(X, B.CreateSIToFP(Raw, Double)));
                    Raw = B.CreateTruncOrBitCast(Raw, CType(K));
                }
            }
            V* Cell = nullptr;
            if (S.Params[J].ByRef)
            {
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
        for (unsigned J = 0; J < S.Params.size(); ++J)
        {
            auto& P = S.Params[J];
            if (!P.ByRef && Width(P.Base) < 32)
                Raw->addParamAttr(J, Unsigned(P.Base) ? llvm::Attribute::ZExt : llvm::Attribute::SExt);
        }
        if (Width(S.Result) < 32)
            Raw->addRetAttr(Unsigned(S.Result) ? llvm::Attribute::ZExt : llvm::Attribute::SExt);
#endif
        auto BoxC = [&](Kind K, unsigned Position, V* X, V* Previous) -> V*
        {
            if (K == Kind::Void)
                return B.getInt64(VmValue::NullTag);
            if (K == Kind::Ptr || K == Kind::Word || (!Position && K == Kind::U8))
            {
                auto Binding = At(Site, offsetof(ForeignSite, Binding), P);
                return Helper(offsetof(FeatherRuntimeAbi, ForeignResult), U64,
                              {Binding, B.getInt32(Position),
                               K == Kind::Ptr ? B.CreatePtrToInt(X, U64) : B.CreateZExtOrBitCast(X, U64), Previous});
            }
            if (K == Kind::U8)
                return B.CreateOr(B.CreateZExt(X, U64), B.getInt64(VmValue::ByteTag));
            if (K == Kind::F32)
                X = B.CreateFPExt(X, Double);
            else if (K != Kind::F64)
                return B.CreateBitCast(Unsigned(K) ? B.CreateUIToFP(X, Double) : B.CreateSIToFP(X, Double), U64);
            // Canonicalize the native floating-point result before exposing its tagged bits.
            return B.CreateBitCast(B.CreateSelect(B.CreateFCmpUNO(X, X), llvm::ConstantFP::getNaN(Double), X), U64);
        };
        std::vector<std::pair<unsigned, V*>> FastByRef;
        for (unsigned J = 0; J < Cells.size(); ++J)
            if (Cells[J])
                FastByRef.emplace_back(J, BoxC(S.Params[J].Base, J + 1, B.CreateLoad(CType(S.Params[J].Base), Cells[J]),
                                               Values[N.Inputs[J]]));
        auto FastResult = BoxC(S.Result, 0, Raw, B.getInt64(VmValue::NullTag));
        auto FastFrom = B.GetInsertBlock();
        B.CreateBr(Done);
        B.SetInsertPoint(Slow);
        auto SlowResult = EmitSlow();
        std::vector<V*> SlowByRef;
        SlowByRef.reserve(FastByRef.size());
        for (auto [J, _] : FastByRef)
            SlowByRef.push_back(Load(Cell(Operands, J), U64));
        auto SlowFrom = B.GetInsertBlock();
        B.CreateBr(Done);
        B.SetInsertPoint(Done);
        auto ResultPhi = B.CreatePHI(U64, 2, "ffi.res");
        ResultPhi->addIncoming(FastResult, FastFrom);
        ResultPhi->addIncoming(SlowResult, SlowFrom);
        for (size_t KIdx = 0; KIdx < FastByRef.size(); ++KIdx)
        {
            auto Phi = B.CreatePHI(U64, 2, "ffi.ref");
            Phi->addIncoming(FastByRef[KIdx].second, FastFrom);
            Phi->addIncoming(SlowByRef[KIdx], SlowFrom);
            Projections[{ValueId(&N - F.Nodes.data()), I.A + 1 + FastByRef[KIdx].first}] = Phi;
        }
        return ResultPhi;
    }

    V* IsArray(V* Bits)
    {
        auto State = Field(Bits, Layout::State, B.getInt8Ty());
        return B.CreateIsNotNull(B.CreateAnd(State, B.getInt8(ScriptIndexed)));
    }

    V* MatchesArray(V* Bits, uint8_t Mask)
    {
        auto Source = B.GetInsertBlock();
        auto Object = NewBlock(), Done = NewBlock();
        B.CreateCondBr(Tagged(Bits, VmValue::ScriptTag), Object, Done);
        B.SetInsertPoint(Object);
        V* Matches = IsArray(Bits);
        if (Mask)
            Matches =
                B.CreateAnd(Matches, B.CreateICmpEQ(Field(Bits, Layout::ElementMask, B.getInt8Ty()), B.getInt8(Mask)));
        B.CreateBr(Done);
        B.SetInsertPoint(Done);
        auto Result = B.CreatePHI(B.getInt1Ty(), 2);
        Result->addIncoming(B.getFalse(), Source);
        Result->addIncoming(Matches, Object);
        return Result;
    }

    // 外提 DeoptFree 数值字段读取慢路径为模块内 readonly noinline cold 辅助函数：
    // 返回 {double 值, i64 状态码}（0=成功，1=类型错误，>=RaisedTag=待抛出的异常位模式），
    // 保证冷路径汇合回热路径时对 LLVM 表现为纯只读，不破坏缓存字段/对象头的寄存器驻留。
    llvm::Function* GetReadNumFieldSlowHelper()
    {
        auto* M = Entry.getParent();
        if (auto* Existing = M->getFunction("__feather.read_num_field_slow"))
            return Existing;
        auto* P = B.getPtrTy();
        auto* U64 = B.getInt64Ty();
        auto* U8 = B.getInt8Ty();
        auto* F64 = B.getDoubleTy();
        auto* RetTy = llvm::StructType::get(B.getContext(), {F64, U64});
        auto* Fn = llvm::Function::Create(llvm::FunctionType::get(RetTy, {P, P}, false),
                                          llvm::GlobalValue::InternalLinkage, "__feather.read_num_field_slow", M);
        Fn->setCallingConv(llvm::CallingConv::Fast);
        Fn->setDoesNotThrow();
        Fn->setOnlyReadsMemory();
        Fn->addFnAttr(llvm::Attribute::NoInline);
        Fn->addFnAttr(llvm::Attribute::Cold);
        auto* EntryBB = llvm::BasicBlock::Create(B.getContext(), "entry", Fn);
        auto* F64BB = llvm::BasicBlock::Create(B.getContext(), "kind.f64", Fn);
        auto* ByteBB = llvm::BasicBlock::Create(B.getContext(), "kind.byte", Fn);
        auto* BoxedBB = llvm::BasicBlock::Create(B.getContext(), "kind.boxed", Fn);
        auto* CheckByteBB = llvm::BasicBlock::Create(B.getContext(), "boxed.byte", Fn);
        auto* CheckRaisedBB = llvm::BasicBlock::Create(B.getContext(), "boxed.raised", Fn);
        auto* BadTypeBB = llvm::BasicBlock::Create(B.getContext(), "bad.type", Fn);
        IR HB(EntryBB);
        auto* AddrPtr = Fn->getArg(0);
        auto* SitePtr = Fn->getArg(1);
        auto MakeRet = [&](V* Val, V* Status)
        {
            V* Pair = HB.CreateInsertValue(llvm::PoisonValue::get(RetTy), Val, 0);
            Pair = HB.CreateInsertValue(Pair, Status, 1);
            HB.CreateRet(Pair);
        };
        auto* Kind = HB.CreateLoad(U8, HB.CreateInBoundsGEP(U8, SitePtr, HB.getInt64(offsetof(ShapeSite, FieldKind))));
        auto* Sw = HB.CreateSwitch(Kind, BoxedBB, 3);
        Sw->addCase(HB.getInt8(uint8_t(StorageKind::Float64)), F64BB);
        Sw->addCase(HB.getInt8(uint8_t(StorageKind::Byte8)), ByteBB);
        Sw->addCase(HB.getInt8(uint8_t(StorageKind::Bool8)), BadTypeBB);

        HB.SetInsertPoint(F64BB);
        MakeRet(HB.CreateLoad(F64, AddrPtr), HB.getInt64(0));

        HB.SetInsertPoint(ByteBB);
        MakeRet(HB.CreateUIToFP(HB.CreateLoad(U8, AddrPtr), F64), HB.getInt64(0));

        HB.SetInsertPoint(BoxedBB);
        auto* Bits = HB.CreateLoad(U64, AddrPtr);
        auto* IsNumBB = llvm::BasicBlock::Create(B.getContext(), "boxed.num", Fn);
        HB.CreateCondBr(HB.CreateICmpULT(Bits, HB.getInt64(VmValue::NullTag)), IsNumBB, CheckByteBB);

        HB.SetInsertPoint(IsNumBB);
        MakeRet(HB.CreateBitCast(Bits, F64), HB.getInt64(0));

        HB.SetInsertPoint(CheckByteBB);
        auto* IsByteBB = llvm::BasicBlock::Create(B.getContext(), "boxed.isbyte", Fn);
        HB.CreateCondBr(HB.CreateICmpEQ(HB.CreateLShr(Bits, 48), HB.getInt64(VmValue::ByteTag >> 48)), IsByteBB,
                        CheckRaisedBB);

        HB.SetInsertPoint(IsByteBB);
        MakeRet(HB.CreateSIToFP(HB.CreateAnd(Bits, HB.getInt64(255)), F64), HB.getInt64(0));

        HB.SetInsertPoint(CheckRaisedBB);
        auto* RaisedBB = llvm::BasicBlock::Create(B.getContext(), "boxed.israised", Fn);
        HB.CreateCondBr(HB.CreateICmpUGE(Bits, HB.getInt64(VmValue::RaisedTag)), RaisedBB, BadTypeBB);

        HB.SetInsertPoint(RaisedBB);
        MakeRet(llvm::ConstantFP::get(F64, 0.0), Bits);

        HB.SetInsertPoint(BadTypeBB);
        MakeRet(llvm::ConstantFP::get(F64, 0.0), HB.getInt64(1));
        return Fn;
    }

    // 将单条 SSA IR 节点翻译为对应的 LLVM IR 值
    llvm::Function* GetAllocInstanceHelper()
    {
        auto* M = Entry.getParent();
        if (auto* Existing = M->getFunction("__feather.alloc.instance"))
            return Existing;
        auto* P = B.getPtrTy();
        auto* U64 = B.getInt64Ty();
        auto* U32 = B.getInt32Ty();
        auto* U8 = B.getInt8Ty();
        auto* Fn = llvm::Function::Create(llvm::FunctionType::get(U64, {P, P}, false),
                                          llvm::GlobalValue::InternalLinkage, "__feather.alloc.instance", M);
        Fn->setCallingConv(llvm::CallingConv::Fast);
        Fn->setDoesNotThrow();
        Fn->addFnAttr("no-builtin-memcpy");
        auto* EntryBB = llvm::BasicBlock::Create(B.getContext(), "entry", Fn);
        auto* CheckBumpBB = llvm::BasicBlock::Create(B.getContext(), "check.bump", Fn);
        auto* InitBB = llvm::BasicBlock::Create(B.getContext(), "init", Fn);
        auto* CopyBB = llvm::BasicBlock::Create(B.getContext(), "copy", Fn);
        auto* DoneBB = llvm::BasicBlock::Create(B.getContext(), "done", Fn);
        auto* MissBB = llvm::BasicBlock::Create(B.getContext(), "miss", Fn);
        IR HB(EntryBB);
        auto HotW = llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1);
        auto* VmPtr = Fn->getArg(0);
        auto* SitePtr = Fn->getArg(1);
        auto PtrAt = [&](V* Base, int Offset) { return HB.CreateInBoundsGEP(U8, Base, HB.getInt64(Offset)); };

        auto* AllocBytes32 = HB.CreateLoad(U32, PtrAt(SitePtr, int(offsetof(AllocationSite, AllocBytes))));
        HB.CreateCondBr(HB.CreateICmpNE(AllocBytes32, HB.getInt32(0)), CheckBumpBB, MissBB, HotW);

        HB.SetInsertPoint(CheckBumpBB);
        auto* CursorPtr = PtrAt(VmPtr, Layout::VmNurseryCursor);
        auto* Blk = HB.CreateLoad(P, CursorPtr);
        auto* NextCursor = HB.CreateGEP(U8, Blk, HB.CreateZExt(AllocBytes32, U64));
        auto* FastLimit = HB.CreateLoad(P, PtrAt(VmPtr, Layout::VmNurseryFastLimit));
        HB.CreateCondBr(HB.CreateICmpULE(NextCursor, FastLimit), InitBB, MissBB, HotW);

        HB.SetInsertPoint(InitBB);
        HB.CreateStore(NextCursor, CursorPtr);
        auto* AllocCountPtr = PtrAt(VmPtr, Layout::VmNurseryAllocated);
        HB.CreateStore(HB.CreateAdd(HB.CreateLoad(U64, AllocCountPtr), HB.getInt64(1)), AllocCountPtr);
        auto* TotalPtr = PtrAt(VmPtr, Layout::VmTotalAllocated);
        auto* Id = HB.CreateLoad(U64, TotalPtr);
        HB.CreateStore(HB.CreateAdd(Id, HB.getInt64(1)), TotalPtr);

        HB.CreateStore(HB.CreateLoad(P, PtrAt(VmPtr, Layout::VmVptr)), Blk);
        HB.CreateStore(VmPtr, PtrAt(Blk, Layout::OwnerVm));
        HB.CreateStore(Id, PtrAt(Blk, Layout::AllocationId));
        HB.CreateStore(HB.CreateLoad(P, PtrAt(SitePtr, int(offsetof(AllocationSite, Type)))),
                       PtrAt(Blk, Layout::InstanceType));
        HB.CreateStore(HB.CreateLoad(P, PtrAt(SitePtr, int(offsetof(AllocationSite, Shape)))),
                       PtrAt(Blk, Layout::Shape));
        HB.CreateStore(llvm::ConstantPointerNull::get(P), PtrAt(Blk, Layout::RememberedNext));
        HB.CreateStore(HB.getInt32(0), PtrAt(Blk, Layout::ExternalCapacity));
        HB.CreateStore(HB.getInt8(ScriptInBlock), PtrAt(Blk, Layout::State));
        HB.CreateStore(HB.getInt8(0), PtrAt(Blk, Layout::Age));
        HB.CreateStore(HB.getInt8(0), PtrAt(Blk, Layout::ElementMask));

        auto* DefBytes = HB.CreateLoad(U32, PtrAt(SitePtr, int(offsetof(AllocationSite, DefaultBytes))));
        auto* Words = HB.CreateZExt(HB.CreateLShr(DefBytes, HB.getInt32(3)), U64);
        auto* Defs = HB.CreateLoad(P, PtrAt(SitePtr, int(offsetof(AllocationSite, Defaults))));
        auto* Dst = PtrAt(Blk, Layout::InlineFields);
        HB.CreateCondBr(HB.CreateICmpNE(Words, HB.getInt64(0)), CopyBB, DoneBB);

        HB.SetInsertPoint(CopyBB);
        auto* Idx = HB.CreatePHI(U64, 2);
        Idx->addIncoming(HB.getInt64(0), InitBB);
        auto* Val = HB.CreateLoad(U64, HB.CreateInBoundsGEP(U64, Defs, Idx));
        HB.CreateStore(Val, HB.CreateInBoundsGEP(U64, Dst, Idx));
        auto* NextIdx = HB.CreateAdd(Idx, HB.getInt64(1), "", true, true);
        Idx->addIncoming(NextIdx, CopyBB);
        HB.CreateCondBr(HB.CreateICmpULT(NextIdx, Words), CopyBB, DoneBB);

        HB.SetInsertPoint(DoneBB);
        HB.CreateRet(HB.CreateOr(HB.CreatePtrToInt(Blk, U64), HB.getInt64(VmValue::ScriptTag)));

        HB.SetInsertPoint(MissBB);
        HB.CreateRet(HB.getInt64(UINT64_MAX));
        return Fn;
    }

    llvm::Function* GetAllocArrayHelper()
    {
        auto* M = Entry.getParent();
        if (auto* Existing = M->getFunction("__feather.alloc.array"))
            return Existing;
        auto* P = B.getPtrTy();
        auto* U64 = B.getInt64Ty();
        auto* U8 = B.getInt8Ty();
        auto* Fn = llvm::Function::Create(llvm::FunctionType::get(U64, {P, P, U8, U8, U8, U64}, false),
                                          llvm::GlobalValue::InternalLinkage, "__feather.alloc.array", M);
        Fn->setCallingConv(llvm::CallingConv::Fast);
        Fn->setDoesNotThrow();
        Fn->addFnAttr("no-builtin-memcpy");
        auto* EntryBB = llvm::BasicBlock::Create(B.getContext(), "entry", Fn);
        auto* CheckBumpBB = llvm::BasicBlock::Create(B.getContext(), "check.bump", Fn);
        auto* InitBB = llvm::BasicBlock::Create(B.getContext(), "init", Fn);
        auto* MissBB = llvm::BasicBlock::Create(B.getContext(), "miss", Fn);
        IR HB(EntryBB);
        auto HotW = llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1);
        auto* VmPtr = Fn->getArg(0);
        auto* GuardPtr = Fn->getArg(1);
        auto* KindVal = Fn->getArg(2);
        auto* StoreMaskVal = Fn->getArg(3);
        auto* ElemMaskVal = Fn->getArg(4);
        auto* CapVal = Fn->getArg(5);
        auto PtrAt = [&](V* Base, int Offset) { return HB.CreateInBoundsGEP(U8, Base, HB.getInt64(Offset)); };

        auto* App = HB.CreateLoad(P, PtrAt(GuardPtr, int(offsetof(TypeGuard, ArrayApplication))));
        HB.CreateCondBr(HB.CreateIsNotNull(App), CheckBumpBB, MissBB, HotW);

        HB.SetInsertPoint(CheckBumpBB);
        auto* CursorPtr = PtrAt(VmPtr, Layout::VmNurseryCursor);
        auto* Blk = HB.CreateLoad(P, CursorPtr);
        auto* NextCursor = HB.CreateGEP(U8, Blk, HB.getInt64(Layout::ArrayAllocBytes));
        auto* FastLimit = HB.CreateLoad(P, PtrAt(VmPtr, Layout::VmNurseryFastLimit));
        HB.CreateCondBr(HB.CreateICmpULE(NextCursor, FastLimit), InitBB, MissBB, HotW);

        HB.SetInsertPoint(InitBB);
        HB.CreateStore(NextCursor, CursorPtr);
        auto* AllocCountPtr = PtrAt(VmPtr, Layout::VmNurseryAllocated);
        HB.CreateStore(HB.CreateAdd(HB.CreateLoad(U64, AllocCountPtr), HB.getInt64(1)), AllocCountPtr);
        auto* TotalPtr = PtrAt(VmPtr, Layout::VmTotalAllocated);
        auto* Id = HB.CreateLoad(U64, TotalPtr);
        HB.CreateStore(HB.CreateAdd(Id, HB.getInt64(1)), TotalPtr);

        HB.CreateStore(HB.CreateLoad(P, PtrAt(VmPtr, Layout::VmVptr)), Blk);
        HB.CreateStore(VmPtr, PtrAt(Blk, Layout::OwnerVm));
        HB.CreateStore(Id, PtrAt(Blk, Layout::AllocationId));
        HB.CreateStore(App, PtrAt(Blk, Layout::InstanceType));
        HB.CreateStore(llvm::ConstantPointerNull::get(P), PtrAt(Blk, Layout::Shape));
        HB.CreateStore(llvm::ConstantPointerNull::get(P), PtrAt(Blk, Layout::RememberedNext));
        HB.CreateStore(HB.getInt32(0), PtrAt(Blk, Layout::ExternalCapacity));
        HB.CreateStore(HB.getInt8(ScriptIndexed | ScriptInBlock), PtrAt(Blk, Layout::State));
        HB.CreateStore(HB.getInt8(0), PtrAt(Blk, Layout::Age));
        HB.CreateStore(ElemMaskVal, PtrAt(Blk, Layout::ElementMask));

        HB.CreateStore(PtrAt(Blk, Layout::ArrayInline), PtrAt(Blk, Layout::Data));
        HB.CreateStore(HB.getInt64(0), PtrAt(Blk, Layout::Count));
        HB.CreateStore(CapVal, PtrAt(Blk, Layout::Capacity));
        HB.CreateStore(KindVal, PtrAt(Blk, Layout::Kind));
        HB.CreateStore(StoreMaskVal, PtrAt(Blk, Layout::StoreMask));

        HB.CreateRet(HB.CreateOr(HB.CreatePtrToInt(Blk, U64), HB.getInt64(VmValue::ScriptTag)));

        HB.SetInsertPoint(MissBB);
        HB.CreateRet(HB.getInt64(UINT64_MAX));
        return Fn;
    }

    V* Emit(const IrNode& N)
    {
        const auto& I = InstructionOf(F, N);
        auto L = N.Inputs.empty() ? nullptr : Values.at(N.Inputs[0]);
        auto R = N.Inputs.size() < 2 ? nullptr : Values.at(N.Inputs[1]);
        auto P = B.getPtrTy();
        auto U64 = B.getInt64Ty();
        auto Guard = [&](V* Ok)
        {
            Continue(Ok, ExitBlock(N.State));
        };
        auto Key = static_cast<unsigned>(N.Key);
        switch (N.Op)
        {
        case K::EntryAt:
            return B.CreateICmpEQ(IncomingPc, B.getInt32(Key));
        case K::EntrySlot:
            return Load(Cell(Registers(), Key), U64);
        case K::Parameter:
            if (Fast)
            {
                auto Captures = BodyOf(F, F.Function).CaptureCount;
                if (Key < Captures)
                {
                    auto Data = Load(Addr(Environment(), Layout::Captures), P, ImmutableTag);
                    return Load(Cell(Data, Key), U64, ImmutableTag);
                }
                return ScalarBits(B, Actuals[Key - Captures]);
            }
            [[fallthrough]];
        case K::HomeLoad:
        case K::CatchSlot:
            return Load(Cell(Registers(), Key), U64);
        case K::Projection:
            if (!Projections.contains({N.Inputs.front(), Key}) &&
                (Fast || HasInlineTailCaller(F, F.Nodes[N.Inputs.front()].State)))
                return llvm::PoisonValue::get(Type(N.Type));
            return Projections.at({N.Inputs.front(), Key});
        case K::HomeStore:
            B.CreateStore(L, Cell(Registers(), Key));
            return nullptr;
        case K::StringDefault:
        {
            auto Defaults = At(Sites(unsigned(N.Key >> 32)), offsetof(SiteView, StringDefaults), P);
            return Load(Cell(Defaults, Key), U64, ImmutableTag);
        }
        case K::Constant:
            if (N.Type == Repr::F64)
                return llvm::ConstantFP::get(B.getDoubleTy(), std::bit_cast<double>(N.Key));
            if (N.Type == Repr::Bool)
                return B.getInt1(N.Key != 0);
            if (N.Type == Repr::I64)
                return B.getInt64(N.Key);
            return Load(Cell(Arg(5), Key), U64, ImmutableTag);
        case K::Absent:
        case K::Null:
            return B.getInt64(VmValue::NullTag);
        case K::InlineArgument:
            return L;
        case K::InlineLeave:
            return nullptr;
        case K::CheckValue:
            if (CanDispatchError(CurrentBlock, CurrentNode, N))
            {
                auto Ok = NewBlock(), Err = NewBlock("val.err");
                B.CreateCondBr(B.CreateICmpULT(L, B.getInt64(VmValue::RaisedTag)), Ok, Err,
                               llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                B.SetInsertPoint(Err);
                Helper(offsetof(FeatherRuntimeAbi, PrepareThrow), U64,
                       {Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), L});
                DispatchNativeError(CurrentBlock, CurrentNode);
                B.SetInsertPoint(Ok);
            }
            else
                Guard(B.CreateICmpULT(L, B.getInt64(VmValue::RaisedTag)));
            return L;
        case K::CheckReturn:
            Guard(ReturnFits(N.Function, N.Inputs[0], L));
            return L;
        case K::GuardNumber:
            if (I.Code == Op::MinAssign)
            {
                Guard(B.CreateICmpULT(L, B.getInt64(VmValue::NullTag)));
                return L;
            }
            {
                auto FastNum = B.CreateICmpULT(L, B.getInt64(VmValue::NullTag));
                auto Slow = NewBlock("num.byte"), Done = NewBlock("num.done");
                auto FastFrom = B.GetInsertBlock();
                B.CreateCondBr(FastNum, Done, Slow, llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                B.SetInsertPoint(Slow);
                Continue(Tagged(L, VmValue::ByteTag), ActiveIndexSlow ? ActiveIndexSlow : ExitBlock(N.State));
                auto ByteVal = B.CreateAnd(L, B.getInt64(255));
                auto AsNum = B.CreateBitCast(B.CreateSIToFP(ByteVal, B.getDoubleTy()), U64);
                auto SlowFrom = B.GetInsertBlock();
                B.CreateBr(Done);
                B.SetInsertPoint(Done);
                auto Phi = B.CreatePHI(U64, 2, "num");
                Phi->addIncoming(L, FastFrom);
                Phi->addIncoming(AsNum, SlowFrom);
                return Phi;
            }
        case K::GuardNonNull:
            GuardOrRaise(N, B.CreateICmpNE(L, B.getInt64(VmValue::NullTag)), FEATHER_ERR_NULL_MEMBER);
            return L;
        case K::GuardType:
        {
            const auto& T = F.Owner->Types[N.Key];
            bool Open = !F.Owner->IsClosedType(static_cast<TypeId>(Key));
            V* Hidden = Open ? HiddenEnvironment(N) : llvm::ConstantPointerNull::get(P);
            auto CastFail = [&](Block* Slow, Block* Done, V* FastVal, Block* FastFrom) -> V*
            {
                B.SetInsertPoint(Slow);
                SetEncodedInst(I);
                auto Converted = Helper(offsetof(FeatherRuntimeAbi, CastSlow), U64,
                                        {Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), FastVal, Hidden,
                                         R ? R : B.getInt64(VmValue::NullTag)});
                CheckNativeResult(N, Converted);
                auto SlowFrom = B.GetInsertBlock();
                B.CreateBr(Done);
                B.SetInsertPoint(Done);
                auto Phi = B.CreatePHI(U64, 2, "cast.val");
                Phi->addIncoming(FastVal, FastFrom);
                Phi->addIncoming(Converted, SlowFrom);
                return Phi;
            };
            if (T.Kind == TypeKind::DeclRef && IsOpenObjectContract(*F.Owner, T.Name))
            {
                auto Slow = NewBlock("cast.open.slow"), Done = NewBlock("cast.open.done");
                GuardOpenObject(L, Slow);
                auto FastFrom = B.GetInsertBlock();
                B.CreateBr(Done);
                return CastFail(Slow, Done, L, FastFrom);
            }
            if (auto Mask = ArrayContractMask(*F.Owner, T))
            {
                auto Slow = NewBlock("cast.arr.slow"), Done = NewBlock("cast.arr.done");
                auto Cond = B.CreateOr(B.CreateICmpEQ(L, B.getInt64(VmValue::NullTag)), MatchesArray(L, *Mask));
                auto FastFrom = B.GetInsertBlock();
                B.CreateCondBr(Cond, Done, Slow,
                               llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                return CastFail(Slow, Done, L, FastFrom);
            }
            auto Range = T.IsScalarContract() ? PrimitiveRange(T.Name) : BoxedTypeRange{};
            if (!Range.Limit)
            {
                auto Site = Addr(At(Sites(N.Function), offsetof(SiteView, Types), P), Key * sizeof(TypeGuard));
                auto Slow = NewBlock(), Script = NewBlock(), Other = NewBlock(), Callable = NewBlock(),
                     Done = NewBlock(), CastBlock = NewBlock("cast.slow");
                auto Result = llvm::PHINode::Create(U64, 6, "cast.type", Done);
                auto FastHit = [&](V* Cond, Block* Next)
                {
                    Result->addIncoming(L, B.GetInsertBlock());
                    B.CreateCondBr(Cond, Done, Next);
                };
                const bool OpenArrayParam =
                    Open && T.Kind == TypeKind::Apply && T.Children.size() == 2 &&
                    F.Owner->Types[T.Children[1]].Kind == TypeKind::TypeParam &&
                    (F.Owner->Types[T.Children[0]].Kind == TypeKind::DeclRef ||
                     F.Owner->Types[T.Children[0]].Kind == TypeKind::Primitive) &&
                    F.Owner->Types[T.Children[0]].Name == "Array" &&
                    std::ranges::find(F.Owner->Classes, "Array", &ClassLayout::Name) == F.Owner->Classes.end() &&
                    std::ranges::find(F.Owner->Enums, "Array", &EnumLayout::Name) == F.Owner->Enums.end();
                if (Open)
                {
                    if (OpenArrayParam)
                    {
                        auto Fallback = NewBlock("array.guard.fallback");
                        auto Start = B.GetInsertBlock();
                        V* Env = Hidden;
                        if (R)
                        {
                            auto RecvCheck = NewBlock(), RecvType = NewBlock(), HaveEnv = NewBlock();
                            B.CreateCondBr(B.CreateIsNotNull(Hidden), HaveEnv, RecvCheck);
                            B.SetInsertPoint(RecvCheck);
                            B.CreateCondBr(Tagged(R, VmValue::ScriptTag), RecvType, Fallback);
                            B.SetInsertPoint(RecvType);
                            auto RT = Field(R, Layout::InstanceType, P);
                            B.CreateBr(HaveEnv);
                            B.SetInsertPoint(HaveEnv);
                            auto Phi = B.CreatePHI(P, 2);
                            Phi->addIncoming(Hidden, Start);
                            Phi->addIncoming(RT, RecvType);
                            Env = Phi;
                        }
                        auto ParamIdx = F.Owner->Types[T.Children[1]].Parameter;
                        auto ParamOwner = At(Site, Layout::GuardParamOwner, P);
                        auto CheckEnv = NewBlock(), CheckBase = NewBlock(), CheckVal = NewBlock();
                        B.CreateCondBr(B.CreateAnd(B.CreateIsNotNull(Env), B.CreateIsNotNull(ParamOwner)), CheckEnv,
                                       Fallback);
                        B.SetInsertPoint(CheckEnv);
                        auto EnvCount = Load(Addr(Env, Layout::TypeChildCount), B.getInt32Ty(), ImmutableTag);
                        B.CreateCondBr(B.CreateICmpUGT(EnvCount, B.getInt32(1u + ParamIdx)), CheckBase, Fallback);
                        B.SetInsertPoint(CheckBase);
                        auto EnvChildren = Load(Addr(Env, Layout::TypeChildData), P, ImmutableTag);
                        auto EnvBase = Load(EnvChildren, P, ImmutableTag);
                        B.CreateCondBr(B.CreateICmpEQ(EnvBase, ParamOwner), CheckVal, Fallback);
                        B.SetInsertPoint(CheckVal);
                        auto CheckElem = NewBlock();
                        B.CreateCondBr(B.CreateAnd(Tagged(L, VmValue::ScriptTag), IsArray(L)), CheckElem, Slow);
                        B.SetInsertPoint(CheckElem);
                        auto ArrType = Field(L, Layout::InstanceType, P);
                        auto ArrChildren = Load(Addr(ArrType, Layout::TypeChildData), P, ImmutableTag);
                        auto ArrElem = Load(Addr(ArrChildren, sizeof(void*)), P, ImmutableTag);
                        auto WantElem = Load(Addr(EnvChildren, (1u + ParamIdx) * sizeof(void*)), P, ImmutableTag);
                        FastHit(B.CreateICmpEQ(ArrElem, WantElem), Slow);
                        B.SetInsertPoint(Fallback);
                    }
                    ProbeEnvironment(B, Site, Hidden, R, Slow);
                }
                auto Expected = At(Site, offsetof(TypeGuard, Expected), P);
                B.CreateCondBr(Tagged(L, VmValue::ScriptTag), Script, Other);
                B.SetInsertPoint(Script);
                auto Actual = Field(L, Layout::InstanceType, P);
                auto Fits = B.CreateOr(B.CreateICmpEQ(Actual, Expected),
                                       B.CreateICmpEQ(Actual, At(Site, offsetof(TypeGuard, AcceptedInstance), P)));
                FastHit(B.CreateAnd(B.CreateIsNotNull(Actual), Fits), Slow);
                B.SetInsertPoint(Other);
                if (T.Kind == TypeKind::TypeParam)
                {
                    auto First = At(Site, Layout::ScalarFirst, U64);
                    auto Limit = At(Site, Layout::ScalarLimit, U64);
                    auto Object = NewBlock();
                    FastHit(B.CreateICmpULT(B.CreateSub(L, First), B.CreateSub(Limit, First)), Object);
                    B.SetInsertPoint(Object);
                }
                B.CreateCondBr(Tagged(L, VmValue::NativeTag), Callable, Slow);
                B.SetInsertPoint(Callable);
                auto Signature = Field(L, Layout::VerifiedSignature, P);
                FastHit(B.CreateAnd(B.CreateIsNotNull(Expected), B.CreateICmpEQ(Signature, Expected)), Slow);
                B.SetInsertPoint(Slow);
                auto Hit = Helper(offsetof(FeatherRuntimeAbi, MatchType), B.getInt32Ty(),
                                  {Site, L, Hidden, R ? R : B.getInt64(VmValue::NullTag)});
                FastHit(B.CreateIsNotNull(Hit), CastBlock);
                B.SetInsertPoint(CastBlock);
                SetEncodedInst(I);
                auto Converted = Helper(offsetof(FeatherRuntimeAbi, CastSlow), U64,
                                        {Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), L, Hidden,
                                         R ? R : B.getInt64(VmValue::NullTag)});
                CheckNativeResult(N, Converted);
                Result->addIncoming(Converted, B.GetInsertBlock());
                B.CreateBr(Done);
                B.SetInsertPoint(Done);
                return Result;
            }
            auto Slow = NewBlock("cast.prim.slow"), Done = NewBlock("cast.prim.done");
            auto FastFrom = B.GetInsertBlock();
            B.CreateCondBr(B.CreateICmpULT(B.CreateSub(L, B.getInt64(Range.First)),
                                           B.getInt64(Range.Limit - Range.First)),
                           Done, Slow, llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
            return CastFail(Slow, Done, L, FastFrom);
        }
        case K::Unbox:
            if (N.Type == Repr::F64)
                return B.CreateBitCast(L, B.getDoubleTy());
            if (N.Type == Repr::Bool)
                return B.CreateTrunc(L, B.getInt1Ty());
            return B.CreateAnd(L, B.getInt64(255));
        case K::Box:
            return Box(N.Inputs[0]);
        case K::F64MinAssign:
            return B.CreateSelect(B.CreateFCmpOLT(R, L), R, L);
        case K::F64Neg:
            return B.CreateFNeg(L);
        case K::F64Bin:
            switch (static_cast<Op>(Key))
            {
            case Op::Add:
                return B.CreateFAdd(L, R);
            case Op::Sub:
                return B.CreateFSub(L, R);
            case Op::Mul:
                return B.CreateFMul(L, R);
            case Op::Div:
            {
                auto Zero = NewBlock("div.zero"), Normal = NewBlock("div.ok"), Done = NewBlock("div.done");
                B.CreateCondBr(B.CreateFCmpOEQ(R, llvm::ConstantFP::get(B.getDoubleTy(), 0.0)), Zero, Normal,
                               ColdWeights());
                B.SetInsertPoint(Normal);
                auto Quot = B.CreateFDiv(L, R);
                B.CreateBr(Done);
                B.SetInsertPoint(Zero);
                auto NanOrZero = B.CreateOr(B.CreateFCmpOEQ(L, llvm::ConstantFP::get(B.getDoubleTy(), 0.0)),
                                            B.CreateFCmpUNO(L, L));
                auto Sign = B.CreateAnd(B.CreateXor(B.CreateBitCast(L, U64), B.CreateBitCast(R, U64)),
                                        B.getInt64(UINT64_C(1) << 63));
                auto Inf = B.CreateBitCast(B.CreateOr(Sign, B.getInt64(UINT64_C(0x7ff0000000000000))),
                                           B.getDoubleTy());
                auto ZeroRes = B.CreateSelect(NanOrZero, llvm::ConstantFP::getNaN(B.getDoubleTy()), Inf);
                B.CreateBr(Done);
                B.SetInsertPoint(Done);
                auto Phi = B.CreatePHI(B.getDoubleTy(), 2, "div");
                Phi->addIncoming(Quot, Normal);
                Phi->addIncoming(ZeroRes, Zero);
                return Phi;
            }
            case Op::Mod:
                return Remainder(L, R);
            default:
                throw std::logic_error("invalid floating-point operation");
            }
        case K::F64Cmp:
            switch (static_cast<Op>(Key))
            {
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
        case K::ToIntegerBits:
            return IntegerBits(L);
        case K::I64Bin:
            if (Key >= unsigned(Op::BitAnd) && Key <= unsigned(Op::ShiftRight))
            {
                auto A = B.CreateTrunc(L, B.getInt32Ty()), C = B.CreateTrunc(R, B.getInt32Ty());
                V* Bits;
                switch (Op(Key))
                {
                case Op::BitAnd:
                    Bits = B.CreateAnd(A, C);
                    break;
                case Op::BitOr:
                    Bits = B.CreateOr(A, C);
                    break;
                case Op::BitXor:
                    Bits = B.CreateXor(A, C);
                    break;
                case Op::ShiftLeft:
                    Bits = B.CreateShl(A, B.CreateAnd(C, 31));
                    break;
                default:
                    Bits = B.CreateAShr(A, B.CreateAnd(C, 31));
                    break;
                }
                return B.CreateSExt(Bits, U64);
            }
            switch (static_cast<Op>(Key))
            {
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
            switch (static_cast<Op>(Key))
            {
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
        case K::CounterStart:
        {
            auto Lower = F.Nodes[N.Inputs[1]].Key;
            if (F.DeoptFree && !N.Speculative)
            {
                auto Fail = NewBlock("cnt.fail"), Done = NewBlock("cnt.done");
                if (F.Nodes[N.Inputs[0]].Type == Repr::I64)
                {
                    auto Ok = B.CreateICmpULE(B.CreateSub(L, B.getInt64(Lower)), B.getInt64(N.Key - Lower));
                    auto OkFrom = B.GetInsertBlock();
                    B.CreateCondBr(Ok, Done, Fail, llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                    B.SetInsertPoint(Fail);
                    B.CreateBr(Done);
                    B.SetInsertPoint(Done);
                    auto Phi = B.CreatePHI(U64, 2, "cnt");
                    Phi->addIncoming(L, OkFrom);
                    Phi->addIncoming(B.getInt64(UINT64_MAX), Fail);
                    return Phi;
                }
                auto Bits = B.CreateBitCast(L, U64);
                V* InRange = B.CreateICmpULE(Bits, B.getInt64(std::bit_cast<uint64_t>(double(N.Key))));
                if (Lower)
                    InRange = B.CreateAnd(
                        B.CreateICmpUGE(Bits, B.getInt64(std::bit_cast<uint64_t>(double(Lower)))), InRange);
                auto CheckExact = NewBlock("cnt.exact");
                B.CreateCondBr(InRange, CheckExact, Fail,
                               llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                B.SetInsertPoint(CheckExact);
                auto Number = B.CreateBitCast(Bits, B.getDoubleTy());
                auto Index = B.CreateFPToSI(Number, U64);
                auto Exact = B.CreateFCmpOEQ(Number, B.CreateSIToFP(Index, B.getDoubleTy()));
                auto ExactFrom = B.GetInsertBlock();
                B.CreateCondBr(Exact, Done, Fail, llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                B.SetInsertPoint(Fail);
                B.CreateBr(Done);
                B.SetInsertPoint(Done);
                auto Phi = B.CreatePHI(U64, 2, "cnt");
                Phi->addIncoming(Index, ExactFrom);
                Phi->addIncoming(B.getInt64(UINT64_MAX), Fail);
                return Phi;
            }
            if (F.Nodes[N.Inputs[0]].Type == Repr::I64)
            {
                Guard(B.CreateICmpULE(B.CreateSub(L, B.getInt64(Lower)), B.getInt64(N.Key - Lower)));
                return L;
            }
            // Unsigned bit order rejects -0, negative values, NaNs and boxed tags.
            auto Bits = B.CreateBitCast(L, U64);
            if (Lower)
                Guard(B.CreateICmpUGE(Bits, B.getInt64(std::bit_cast<uint64_t>(double(Lower)))));
            Guard(B.CreateICmpULE(Bits, B.getInt64(std::bit_cast<uint64_t>(double(N.Key)))));
            auto Number = B.CreateBitCast(Bits, B.getDoubleTy());
            auto Index = B.CreateFPToSI(Number, U64);
            Guard(B.CreateFCmpOEQ(Number, B.CreateSIToFP(Index, B.getDoubleTy())));
            return Index;
        }
        case K::F64ToI64Checked:
        {
            auto ErrKind = I.Code == Op::ArrayGet || I.Code == Op::ArraySet       ? FEATHER_ERR_ARRAY_INDEX
                           : I.Code == Op::ByteBufferGet || I.Code == Op::ByteBufferSet
                               ? FEATHER_ERR_BUFFER_RANGE
                           : I.Code == Op::StringByteAt ? FEATHER_ERR_STRING_INDEX
                                                        : UINT32_MAX;
            auto HandleFail = [&](Block* FailBlock)
            {
                B.SetInsertPoint(FailBlock);
                if (ErrKind != UINT32_MAX)
                    EmitRaiseRuntimeError(N, ErrKind);
                else if (ActiveIndexSlow)
                    B.CreateBr(ActiveIndexSlow);
                else
                    B.CreateBr(ExitBlock(N.State));
            };
            auto FastPos = B.CreateICmpULT(B.CreateBitCast(L, U64), B.getInt64(std::bit_cast<uint64_t>(0x1p63)));
            auto CheckInt = NewBlock("idx.int"), NegZero = NewBlock("idx.neg0"), Fail = NewBlock("idx.fail"),
                 Done = NewBlock("idx.done");
            B.CreateCondBr(FastPos, CheckInt, NegZero, llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
            B.SetInsertPoint(CheckInt);
            auto Index = B.CreateFPToSI(L, U64);
            B.CreateCondBr(B.CreateFCmpOEQ(L, B.CreateSIToFP(Index, B.getDoubleTy())), Done, Fail,
                           llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
            B.SetInsertPoint(NegZero);
            B.CreateCondBr(B.CreateFCmpOEQ(L, llvm::ConstantFP::get(B.getDoubleTy(), 0.0)), Done, Fail, ColdWeights());
            HandleFail(Fail);
            B.SetInsertPoint(Done);
            auto Phi = B.CreatePHI(U64, 2, "idx");
            Phi->addIncoming(Index, CheckInt);
            Phi->addIncoming(B.getInt64(0), NegZero);
            return Phi;
        }
        case K::GuardBounds:
        {
            auto ErrKind = UINT32_MAX;
            if (I.Code == Op::ArrayGet || I.Code == Op::ArraySet)
                ErrKind = FEATHER_ERR_ARRAY_INDEX;
            else if (I.Code == Op::StringByteAt)
                ErrKind = FEATHER_ERR_STRING_INDEX;
            else if (I.Code == Op::ByteBufferGet || I.Code == Op::ByteBufferSet)
            {
                const auto& BoundNode = F.Nodes[N.Inputs[1]];
                ErrKind = (BoundNode.Op == K::Constant && BoundNode.Key == 256) ? FEATHER_ERR_BUFFER_RANGE
                                                                                : FEATHER_ERR_BUFFER_INDEX;
            }
            if (ErrKind != UINT32_MAX)
                GuardOrRaise(N, B.CreateICmpULT(L, R), ErrKind);
            else if (ActiveIndexSlow)
                Continue(B.CreateICmpULT(L, R), ActiveIndexSlow);
            else
                Guard(B.CreateICmpULT(L, R));
            return nullptr;
        }
        case K::IsType:
        {
            if (!Bytecode::PlainValue(F.Nodes[N.Inputs[0]].Fact.Tag))
                Guard(B.CreateICmpULT(L, B.getInt64(VmValue::RaisedTag)));
            const auto& T = F.Owner->Types[Key];
            if (auto Mask = ArrayContractMask(*F.Owner, T))
                return MatchesArray(L, *Mask);
            if (T.Kind == TypeKind::DeclRef && IsOpenObjectContract(*F.Owner, T.Name))
            {
                auto Script = NewBlock(), Done = NewBlock();
                auto Start = B.GetInsertBlock();
                B.CreateCondBr(Tagged(L, VmValue::ScriptTag), Script, Done);
                B.SetInsertPoint(Script);
                auto Plain = B.CreateAnd(B.CreateIsNull(Field(L, Layout::InstanceType, P)), B.CreateNot(IsArray(L)));
                B.CreateBr(Done);
                B.SetInsertPoint(Done);
                auto Result = B.CreatePHI(B.getInt1Ty(), 2);
                Result->addIncoming(B.getFalse(), Start);
                Result->addIncoming(Plain, Script);
                return Result;
            }
            if (T.IsScalarContract())
            {
                auto Range = PrimitiveRange(T.Name);
                if (Range.Limit)
                    return B.CreateICmpULT(B.CreateSub(L, B.getInt64(Range.First)),
                                           B.getInt64(Range.Limit - Range.First));
            }
            auto Site = Addr(At(Sites(N.Function), offsetof(SiteView, Types), P), Key * sizeof(TypeGuard));
            bool Open = !F.Owner->IsClosedType(static_cast<TypeId>(Key));
            V* Hidden = Open ? HiddenEnvironment(N) : llvm::ConstantPointerNull::get(P);
            auto Slow = NewBlock(), Done = NewBlock();
            auto Result = llvm::PHINode::Create(B.getInt1Ty(), 3, "is.type", Done);
            if (T.Kind != TypeKind::TypeParam)
            {
                auto NonNull = NewBlock();
                auto Start = B.GetInsertBlock();
                B.CreateCondBr(B.CreateICmpEQ(L, B.getInt64(VmValue::NullTag)), Done, NonNull);
                Result->addIncoming(B.getFalse(), Start);
                B.SetInsertPoint(NonNull);
            }
            if (Open)
                ProbeEnvironment(B, Site, Hidden, R, Slow);
            auto Script = NewBlock();
            B.CreateCondBr(Tagged(L, VmValue::ScriptTag), Script, Slow);
            B.SetInsertPoint(Script);
            auto Expected = At(Site, offsetof(TypeGuard, Expected), P);
            auto Actual = Field(L, Layout::InstanceType, P);
            auto Fits = B.CreateOr(B.CreateICmpEQ(Actual, Expected),
                                   B.CreateICmpEQ(Actual, At(Site, offsetof(TypeGuard, AcceptedInstance), P)));
            auto ScriptDone = B.GetInsertBlock();
            B.CreateCondBr(B.CreateAnd(B.CreateIsNotNull(Actual), Fits), Done, Slow);
            Result->addIncoming(B.getTrue(), ScriptDone);
            B.SetInsertPoint(Slow);
            auto Status = Helper(offsetof(FeatherRuntimeAbi, IsType), B.getInt32Ty(),
                                 {Site, L, Hidden, R ? R : B.getInt64(VmValue::NullTag)});
            Guard(B.CreateICmpNE(Status, B.getInt32(UINT32_MAX)));
            auto SlowDone = B.GetInsertBlock();
            auto Matched = B.CreateICmpNE(Status, B.getInt32(0));
            B.CreateBr(Done);
            Result->addIncoming(Matched, SlowDone);
            B.SetInsertPoint(Done);
            return Result;
        }
        case K::GuardString:
            Guard(Tagged(L, VmValue::StringTag));
            return L;
        case K::GuardBuffer:
            Guard(Tagged(L, VmValue::NativeTag));
            Guard(B.CreateICmpEQ(Field(L, Layout::NativeMemoryKind, B.getInt8Ty()),
                                 B.getInt8(unsigned(VmNativeBox::MemoryKind::Buffer))));
            return L;
        case K::LoadStringByte:
        {
            auto Data = Load(ObjectField(L, Layout::StringData), P, ImmutableTag);
            return B.CreateZExt(Load(B.CreateGEP(B.getInt8Ty(), Data, R), B.getInt8Ty(), StringBytesTag), U64);
        }
        case K::StringLength:
            return Load(ObjectField(L, Layout::StringLength), U64, ImmutableTag);
        case K::BufferLength:
        case K::LoadBufferByte:
        case K::StoreBufferByte:
        {
            auto View = Field(L, Layout::NativeMemory, P);
            if (N.Op == K::BufferLength)
                return Load(Addr(View, Layout::BufferSize), U64, ImmutableTag);
            auto Data = Load(Addr(View, Layout::BufferData), P, ImmutableTag);
            auto Address = B.CreateGEP(B.getInt8Ty(), Data, R);
            if (N.Op == K::LoadBufferByte)
                return B.CreateZExt(Load(Address, B.getInt8Ty(), BufferBytesTag), U64);
            auto FastStore = NewBlock("buf.fast"), SlowStore = NewBlock("buf.slow"), DoneStore = NewBlock("buf.done");
            B.CreateCondBr(B.CreateIsNotNull(Helper(offsetof(FeatherRuntimeAbi, CanStoreBufferByte), B.getInt32Ty(),
                                                    {L})),
                           FastStore, SlowStore, llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
            B.SetInsertPoint(FastStore);
            Store(B.CreateTrunc(Values[N.Inputs[2]], B.getInt8Ty()), Address, BufferBytesTag);
            B.CreateBr(DoneStore);
            B.SetInsertPoint(SlowStore);
            Helper(offsetof(FeatherRuntimeAbi, StoreBufferByteSlow), B.getVoidTy(), {L, R, Values[N.Inputs[2]]});
            B.CreateBr(DoneStore);
            B.SetInsertPoint(DoneStore);
            return nullptr;
        }
        case K::StringQuery:
        {
            auto Start = N.Inputs.size() == 3 ? Values[N.Inputs[2]] : B.getInt64(UINT64_MAX);
            auto Bits = Helper(offsetof(FeatherRuntimeAbi, StringQuery), U64, {B.getInt32(Key), L, R, Start});
            auto Slow = NewBlock("strq.slow"), Done = NewBlock("strq.done");
            auto FastFrom = B.GetInsertBlock();
            B.CreateCondBr(B.CreateICmpEQ(Bits, B.getInt64(UINT64_MAX)), Slow, Done, ColdWeights());
            B.SetInsertPoint(Slow);
            auto SlowBits = WorkerOperation(N, N.Inputs);
            auto SlowFrom = B.GetInsertBlock();
            B.CreateBr(Done);
            B.SetInsertPoint(Done);
            auto Phi = B.CreatePHI(U64, 2, "strq");
            Phi->addIncoming(Bits, FastFrom);
            Phi->addIncoming(SlowBits, SlowFrom);
            return Phi;
        }
        case K::StringSubstring:
        {
            bool HasLength = N.Inputs.size() == 3;
            auto Parent = PushRoots(N);
            auto Bits = Helper(offsetof(FeatherRuntimeAbi, Substring), U64,
                               {Arg(4), L, R, HasLength ? Values[N.Inputs[2]] : B.getInt64(0), B.getInt32(HasLength)});
            PopRoots(Parent);
            auto Slow = NewBlock("substr.slow"), Done = NewBlock("substr.done");
            auto FastFrom = B.GetInsertBlock();
            B.CreateCondBr(B.CreateICmpEQ(Bits, B.getInt64(UINT64_MAX)), Slow, Done, ColdWeights());
            B.SetInsertPoint(Slow);
            auto SlowBits = WorkerOperation(N, N.Inputs);
            auto SlowFrom = B.GetInsertBlock();
            B.CreateBr(Done);
            B.SetInsertPoint(Done);
            auto Phi = B.CreatePHI(U64, 2, "substr");
            Phi->addIncoming(Bits, FastFrom);
            Phi->addIncoming(SlowBits, SlowFrom);
            return Phi;
        }
        case K::TryConcat:
        case K::ConcatStrings:
        {
            auto Source = B.GetInsertBlock();
            Block* Done = nullptr;
            V* Hit = nullptr;
            if (N.Op == K::TryConcat)
            {
                Hit = Helper(offsetof(FeatherRuntimeAbi, TryConcat), U64, {Arg(4), L, R});
                Done = NewBlock();
                auto Allocate = NewBlock();
                B.CreateCondBr(B.CreateICmpNE(Hit, B.getInt64(UINT64_MAX)), Done, Allocate);
                B.SetInsertPoint(Allocate);
            }
            auto Count = unsigned(N.Inputs.size());
            for (unsigned J = 0; J < Count; ++J)
                B.CreateStore(Box(N.Inputs[J]), Cell(Operands, J));
            auto Parent = PushRoots(N);
            auto Bits = Helper(offsetof(FeatherRuntimeAbi, ConcatStrings), U64, {Arg(4), Operands, B.getInt32(Count)});
            PopRoots(Parent);
            Guard(B.CreateICmpNE(Bits, B.getInt64(UINT64_MAX)));
            if (!Done)
                return Bits;
            auto Allocated = B.GetInsertBlock();
            B.CreateBr(Done);
            B.SetInsertPoint(Done);
            auto Result = B.CreatePHI(U64, 2);
            Result->addIncoming(Hit, Source);
            Result->addIncoming(Bits, Allocated);
            return Result;
        }
        case K::LookupStringSlot:
        {
            return Helper(offsetof(FeatherRuntimeAbi, LookupStringSlot), P, {Arg(4), L, R});
        }
        case K::LoadDictionaryValue:
        {
            auto FastDict = NewBlock("dict.fast"), SlowDict = NewBlock("dict.slow"), DoneDict = NewBlock("dict.done");
            B.CreateCondBr(B.CreateIsNotNull(L), FastDict, SlowDict,
                           llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
            B.SetInsertPoint(FastDict);
            auto FastBits = Load(L, U64, ValueTag);
            Guard(B.CreateICmpULT(FastBits, B.getInt64(VmValue::RaisedTag)));
            auto FastFrom = B.GetInsertBlock();
            B.CreateBr(DoneDict);
            B.SetInsertPoint(SlowDict);
            const auto& LookupN = F.Nodes[N.Inputs[0]];
            std::array<ValueId, 2> WArgs{LookupN.Inputs[0], LookupN.Inputs[1]};
            auto SlowBits = WorkerOperationWithState(N, N.State, WArgs);
            auto SlowFrom = B.GetInsertBlock();
            B.CreateBr(DoneDict);
            B.SetInsertPoint(DoneDict);
            auto Phi = B.CreatePHI(U64, 2, "dict.res");
            Phi->addIncoming(FastBits, FastFrom);
            Phi->addIncoming(SlowBits, SlowFrom);
            return Phi;
        }
        case K::StoreDictionaryValue:
        {
            auto FastDict = NewBlock("dict.sfast"), SlowDict = NewBlock("dict.sslow"),
                 DoneDict = NewBlock("dict.sdone");
            B.CreateCondBr(B.CreateIsNotNull(L), FastDict, SlowDict,
                           llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
            B.SetInsertPoint(FastDict);
            if (!Bytecode::PlainValue(F.Nodes[N.Inputs[1]].Fact.Tag))
                Guard(B.CreateICmpULT(R, B.getInt64(VmValue::RaisedTag)));
            Store(R, L, ValueTag);
            B.CreateBr(DoneDict);
            B.SetInsertPoint(SlowDict);
            const auto& LookupN = F.Nodes[N.Inputs[0]];
            std::array<ValueId, 3> WArgs{N.Inputs[1], LookupN.Inputs[0], LookupN.Inputs[1]};
            WorkerOperationWithState(N, N.State, WArgs);
            B.CreateBr(DoneDict);
            B.SetInsertPoint(DoneDict);
            return nullptr;
        }
        case K::LoadArrayData:
            return Field(L, Layout::Data, P);
        case K::LoadArrayLen:
            return Field(L, Layout::Count, U64);
        case K::GuardAppendCapacity:
        {
            auto Size = Field(L, Layout::Count, U64);
            auto Full = NewBlock(), Ready = NewBlock();
            auto Capacity = Field(L, Layout::Capacity, U64);
            B.CreateCondBr(B.CreateICmpEQ(Size, Capacity), Full, Ready, ColdWeights());
            B.SetInsertPoint(Full);
            auto Parent = PushRoots(N);
            auto Ok = Helper(offsetof(FeatherRuntimeAbi, TryGrowArray), B.getInt32Ty(), {Arg(4), L});
            PopRoots(Parent);
            Guard(B.CreateIsNotNull(Ok));
            B.CreateBr(Ready);
            B.SetInsertPoint(Ready);
            return Size;
        }
        case K::ArrayAppend:
        case K::LoadArrayElem:
        case K::StoreArrayElem:
        {
            const bool Append = N.Op == K::ArrayAppend, Read = N.Op == K::LoadArrayElem;
            auto Index = Append ? R : Values[N.Inputs[2]];
            auto Data = Append ? Field(L, Layout::Data, P) : R;
            auto Access = [&](StorageKind Kind) -> V*
            {
                auto T = B.getIntNTy(8 * StorageWidth(Kind));
                auto Cell = B.CreateGEP(T, Data, Index);
                if (Read)
                    return ReadCell(Cell, Kind, N.Type, ArrayElemTag);
                WriteCell(Cell, Kind, Values[N.Inputs.back()], ArrayElemTag);
                return nullptr;
            };
            V* Result = nullptr;
            if (N.Elements == ArrayLayout::Runtime && !DynamicArrays.contains(L))
            {
                auto Kind = Field(L, Layout::Kind, B.getInt8Ty());
                Result = DispatchStorage(Kind, Read, Access);
            }
            else
                Result = Access(N.Elements == ArrayLayout::Runtime ? StorageKind::Boxed : N.Elements);
            if (Append)
                Store(B.CreateAdd(Index, B.getInt64(1)), ObjectField(L, Layout::Count), RuntimeTag);
            if (Read && (N.Effects & MayThrow))
                Guard(B.CreateICmpULT(Result, B.getInt64(VmValue::RaisedTag)));
            return Result;
        }
        case K::GuardShape:
        {
            if (DynamicArrays.contains(L) &&
                (I.Code == Op::GetIndex || I.Code == Op::GetIndexOffset || I.Code == Op::SetIndex))
                return L;
            Guard(Tagged(L, VmValue::ScriptTag));
            if (I.Code == Op::GetIndex || I.Code == Op::GetIndexOffset || I.Code == Op::SetIndex)
                Guard(IsArray(L));
            else
            {
                auto Shape = At(Cache(N), offsetof(ShapeSite, Shape), P);
                auto Match = B.CreateAnd(B.CreateIsNotNull(Shape), B.CreateICmpEQ(Shape, Field(L, Layout::Shape, P)));
                auto Warm = NewBlock("shape.warm"), Done = NewBlock("shape.ok");
                B.CreateCondBr(Match, Done, Warm, llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                B.SetInsertPoint(Warm);
                auto Ok = CallWarmShape(N, L);
                Guard(B.CreateIsNotNull(Ok));
                B.CreateBr(Done);
                B.SetInsertPoint(Done);
            }
            return L;
        }
        case K::CheckStore:
        {
            const bool FieldStore = I.Code == Op::SetField || I.Code == Op::StoreSlot;
            auto Fact = F.Nodes[N.Inputs[1]].Fact.Tag;
            auto Known = Bytecode::PrimitiveValueType(Fact);
            if (!FieldStore && (DynamicArrays.contains(L) || IsDynamicArray(*F.Owner, F.Nodes[N.Inputs[0]].Fact)) &&
                Bytecode::PlainValue(Fact))
                return nullptr;
            auto Slow = NewBlock(FieldStore ? "slot.check" : "arr.elem.check");
            auto Guard = [&](V* Ok)
            {
                Continue(Ok, Slow);
            };
            if (!Bytecode::PlainValue(Fact))
                Guard(B.CreateICmpULT(R, B.getInt64(VmValue::RaisedTag)));
            if (!FieldStore && (DynamicArrays.contains(L) || IsDynamicArray(*F.Owner, F.Nodes[N.Inputs[0]].Fact)))
            {
                IR::InsertPointGuard Save(B);
                B.SetInsertPoint(Slow);
                if (CanDispatchError(CurrentBlock, CurrentNode, N))
                {
                    Helper(offsetof(FeatherRuntimeAbi, PrepareThrow), U64,
                           {Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), R});
                    DispatchNativeError(CurrentBlock, CurrentNode);
                }
                else
                    B.CreateBr(ExitBlock(N.State));
                return nullptr;
            }
            auto Site = FieldStore ? Cache(I.Code == Op::StoreSlot ? N : F.Nodes[N.Inputs[0]]) : nullptr;
            if (I.Code == Op::StoreSlot)
            {
                auto Receiver = Field(L, Layout::Shape, P);
                Guard(B.CreateAnd(B.CreateIsNotNull(Receiver),
                                  B.CreateICmpEQ(Receiver, At(Site, offsetof(ShapeSite, Shape), P))));
            }
            auto Mask = FieldStore ? At(Site, offsetof(ShapeSite, AcceptedTypes), B.getInt8Ty())
                                   : Field(L, Layout::StoreMask, B.getInt8Ty());
            auto Done = NewBlock();
            {
                IR::InsertPointGuard Save(B);
                B.SetInsertPoint(Slow);
                if (I.Code == Op::StoreSlot)
                {
                    WorkerOperation(N, N.Inputs);
                    B.CreateBr(Done);
                }
                else if (I.Code == Op::SetField)
                {
                    auto GuardPc = F.Nodes[N.Inputs[0]].Pc;
                    SetEncodedInst(I);
                    auto Status = Helper(offsetof(FeatherRuntimeAbi, CheckFieldStoreSlow), U64,
                                         {Arg(4), B.getInt32(N.Function), B.getInt32(GuardPc), B.getInt32(N.Pc), L, R});
                    CheckNativeResult(N, Status);
                    B.CreateBr(Done);
                }
                else
                {
                    auto IsRaisedBlock = NewBlock("arr.raised"), BadElemBlock = NewBlock("arr.badelem");
                    B.CreateCondBr(B.CreateICmpUGE(R, B.getInt64(VmValue::RaisedTag)), IsRaisedBlock, BadElemBlock,
                                   ColdWeights());
                    B.SetInsertPoint(IsRaisedBlock);
                    if (CanDispatchError(CurrentBlock, CurrentNode, N))
                    {
                        Helper(offsetof(FeatherRuntimeAbi, PrepareThrow), U64,
                               {Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), R});
                        DispatchNativeError(CurrentBlock, CurrentNode);
                    }
                    else
                        B.CreateBr(ExitBlock(N.State));
                    B.SetInsertPoint(BadElemBlock);
                    EmitRaiseRuntimeError(N, FEATHER_ERR_ARRAY_ELEMENT);
                }
            }
            if (!FieldStore)
            {
                auto Checked = NewBlock(), Primitive = NewBlock();
                B.CreateCondBr(B.CreateIsNull(Mask), Checked, Primitive);
                B.SetInsertPoint(Checked);
                auto CallHelper = NewBlock("array.store.slow");
                if (!Known)
                {
                    auto ExactCheck = NewBlock("array.store.exact");
                    B.CreateCondBr(Tagged(R, VmValue::ScriptTag), ExactCheck, CallHelper);
                    B.SetInsertPoint(ExactCheck);
                    auto ArrType = Field(L, Layout::InstanceType, P);
                    auto ValType = Field(R, Layout::InstanceType, P);
                    auto ArrChildren = Load(Addr(ArrType, Layout::TypeChildData), P, ImmutableTag);
                    auto ElemType = Load(Addr(ArrChildren, sizeof(void*)), P, ImmutableTag);
                    B.CreateCondBr(B.CreateAnd(B.CreateIsNotNull(ValType), B.CreateICmpEQ(ValType, ElemType)), Done,
                                   CallHelper);
                }
                else
                    B.CreateBr(CallHelper);
                B.SetInsertPoint(CallHelper);
                Guard(B.CreateIsNotNull(
                    Helper(offsetof(FeatherRuntimeAbi, AcceptsArrayElement), B.getInt32Ty(), {Object(L), R})));
                B.CreateBr(Done);
                B.SetInsertPoint(Primitive);
            }
            if (Known)
            {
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
            Bit = B.CreateSelect(B.CreateICmpULT(R, B.getInt64(VmValue::NullTag)),
                                 B.getInt8(TypeBit(ValueType::Number)), Bit);
            auto Accepted = B.CreateIsNotNull(B.CreateAnd(Mask, Bit));
            if (FieldStore)
            {
                auto Typed = NewBlock();
                B.CreateCondBr(Accepted, Done, Typed);
                B.SetInsertPoint(Typed);
                Guard(Tagged(R, VmValue::ScriptTag));
                auto Type = At(Site, offsetof(ShapeSite, AcceptedInstance), P);
                Guard(B.CreateAnd(B.CreateIsNotNull(Type), B.CreateICmpEQ(Type, Field(R, Layout::InstanceType, P))));
            }
            else
                Guard(Accepted);
            B.CreateBr(Done);
            B.SetInsertPoint(Done);
            return nullptr;
        }
        case K::LoadSlot:
        case K::StoreSlot:
        case K::LoadDynField:
        case K::StoreDynField:
        {
            bool Dynamic = N.Op == K::LoadDynField || N.Op == K::StoreDynField;
            if (N.Op == K::LoadDynField && !N.Guarded)
            {
                auto Script = NewBlock(), Slow = NewBlock(), Done = NewBlock();
                auto Result = llvm::PHINode::Create(U64, 2, "member", Done);
                B.CreateCondBr(Tagged(L, VmValue::ScriptTag), Script, Slow);
                B.SetInsertPoint(Script);
                auto Site = Cache(N);
                auto Shape = Field(L, Layout::Shape, P);
                auto Hit = NewBlock();
                B.CreateCondBr(B.CreateAnd(B.CreateIsNotNull(Shape),
                                           B.CreateICmpEQ(Shape, At(Site, offsetof(ShapeSite, Shape), P))),
                               Hit, Slow);
                B.SetInsertPoint(Hit);
                auto Bits = CachedField(N, L, Site, FieldTag(F.Owner->Constants[Key].Text));
                Guard(B.CreateICmpULT(Bits, B.getInt64(VmValue::RaisedTag)));
                Result->addIncoming(Bits, B.GetInsertBlock());
                B.CreateBr(Done);
                B.SetInsertPoint(Slow);
                auto Parent = PushRoots(N);
                SetEncodedInst(I);
                auto SlowBits = Helper(offsetof(FeatherRuntimeAbi, GetMemberSlow), U64,
                                       {Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), L});
                PopRoots(Parent);
                CheckNativeResult(N, SlowBits);
                Result->addIncoming(SlowBits, B.GetInsertBlock());
                B.CreateBr(Done);
                B.SetInsertPoint(Done);
                return Result;
            }
            if (Dynamic && !N.Guarded)
                return Step(N);
            auto Tag = FieldTag(Dynamic ? F.Owner->Constants[Key].Text : F.Owner->FieldRefs[I.BC.C].Name);
            if (Dynamic)
            {
                auto Stored = N.Op == K::StoreDynField ? R : nullptr;
                auto Bits = CachedField(N, L, Cache(F.Nodes[N.Inputs[0]]), Tag, Stored);
                if (Stored)
                    return Stored;
                if (N.Type == Repr::F64)
                    return Bits;
                if (N.Effects & MayThrow)
                    Guard(B.CreateICmpULT(Bits, B.getInt64(VmValue::RaisedTag)));
                return Bits;
            }
            auto Field = F.Owner->FieldStorage(I.BC.C);
            V* A = Addr(Object(L), Layout::InlineFields);
            V* Locations = nullptr;
            if (Field.Kind == StorageKind::Runtime || Field.Offset == UINT32_MAX)
            {
                auto Shape = this->Field(L, Layout::Shape, P);
                Locations = Load(Addr(Shape, Layout::Locations), P, ImmutableTag);
            }
            if (Field.Offset == UINT32_MAX)
            {
                auto Offset = Load(Addr(Locations, Key * sizeof(FieldLocation) + offsetof(FieldLocation, Offset)),
                                   B.getInt32Ty(), ImmutableTag);
                A = B.CreateGEP(B.getInt8Ty(), A, B.CreateZExt(Offset, B.getInt64Ty()));
            }
            else
                A = Addr(A, Field.Offset);
            if (Field.Kind == StorageKind::Runtime)
            {
                auto Kind = Load(Addr(Locations, Key * sizeof(FieldLocation) + offsetof(FieldLocation, Kind)),
                                 B.getInt8Ty(), ImmutableTag);
                auto Bits = DispatchStorage(Kind, N.Op == K::LoadSlot,
                                            [&](StorageKind Actual) -> V*
                                            {
                                                if (N.Op == K::LoadSlot)
                                                    return ReadCell(A, Actual, N.Type, Tag);
                                                WriteCell(A, Actual, Values[N.Inputs.back()], Tag);
                                                return nullptr;
                                            });
                if (N.Effects & MayThrow)
                    Guard(B.CreateICmpULT(Bits, B.getInt64(VmValue::RaisedTag)));
                return Bits;
            }
            if (N.Op == K::StoreSlot)
            {
                auto Stored = Values[N.Inputs.back()];
                WriteCell(A, Field.Kind, Stored, Tag);
                return N.Type == Repr::Void ? nullptr : Stored;
            }
            auto Bits = ReadCell(A, Field.Kind, N.Type, Tag);
            if (N.Effects & MayThrow)
                Guard(B.CreateICmpULT(Bits, B.getInt64(VmValue::RaisedTag)));
            return Bits;
        }
        case K::WriteBarrier:
        {
            auto ValueTag = F.Nodes[N.Inputs[1]].Fact.Tag;
            if (Bytecode::PrimitiveValueType(ValueTag) && ValueTag != Bytecode::Kind::String)
                return nullptr;
            auto Done = NewBlock(), Remember = NewBlock();
            auto OldOwner = B.CreateICmpEQ(Field(L, Layout::Age, B.getInt8Ty()), B.getInt8(unsigned(ScriptAge::Old)));
            V* NeedsRemember = nullptr;
            if (ValueTag == Bytecode::Kind::NonNullClass || ValueTag == Bytecode::Kind::String)
            {
                NeedsRemember = OldOwner;
            }
            else
            {
                auto Shifted = B.CreateLShr(R, B.getInt64(48));
                auto IsTracked = B.CreateICmpULE(B.CreateSub(Shifted, B.getInt64(VmValue::ScriptTag >> 48)),
                                                 B.getInt64(1));
                NeedsRemember = B.CreateAnd(IsTracked, OldOwner);
            }
            B.CreateCondBr(NeedsRemember, Remember, Done, ColdWeights());
            B.SetInsertPoint(Remember);
            auto Head = Addr(Field(L, Layout::OwnerVm, P), Layout::RememberedHead);
            Store(Load(Head, P, RuntimeTag), ObjectField(L, Layout::RememberedNext), RuntimeTag);
            Store(Object(L), Head, RuntimeTag);
            Store(B.getInt8(unsigned(ScriptAge::Remembered)), ObjectField(L, Layout::Age), RuntimeTag);
            B.CreateBr(Done);
            B.SetInsertPoint(Done);
            return nullptr;
        }
        case K::SafepointPoll:
        {
            // Disabled for KnownClear loops (single-threaded VM cannot set CollectionPending here).
            // Remove this early return if async loop interruption is added later.
            if (KnownClear)
                return nullptr;
            auto Slow = NewBlock(), Done = NewBlock();
            auto Flag = B.CreateLoad(B.getInt8Ty(), Arg(3), true);
            Flag->setMetadata(llvm::LLVMContext::MD_tbaa, RuntimeTag);
            B.CreateCondBr(B.CreateIsNotNull(Flag), Slow, Done, ColdWeights());
            B.SetInsertPoint(Slow);
            if (!Fast || ModuleMayCollect[F.Function])
            {
                auto Parent = PushRoots(N);
                Helper(offsetof(FeatherRuntimeAbi, Poll), B.getInt32Ty(), {Arg(4)});
                PopRoots(Parent);
                B.CreateBr(Done);
            }
            else
                ExitState(N.State); // A replayable callback may have no activation.
            B.SetInsertPoint(Done);
            return nullptr;
        }
        case K::GuardClosure:
            Guard(Tagged(L, VmValue::NativeTag));
            Guard(B.CreateICmpEQ(Field(L, Layout::CallableSites, P), Sites(N.Target)));
            Guard(B.CreateIsNull(Field(L, Layout::ClosureEnvironment, P)));
            return L;
        case K::LoadCapture:
        {
            auto Data = Load(ObjectField(L, Layout::Captures), P, ImmutableTag);
            return Load(Cell(Data, Key), U64, ImmutableTag);
        }
        case K::GuardCallable:
        {
            auto Expected = Load(Cell(Arg(5), N.Target), U64, ImmutableTag);
            if (I.Code == Op::CallVirtual)
            {
                auto Cache = Addr(At(Sites(N.Function), offsetof(SiteView, Methods), P), N.Pc * sizeof(MethodSite));
                auto Shape = Field(L, Layout::Shape, P);
                auto Key = Load(Addr(Shape, Layout::MethodKey), P, ImmutableTag);
                auto Hit0 = B.CreateAnd(B.CreateICmpEQ(Key, At(Cache, offsetof(MethodEntry, Receiver), P)),
                                        B.CreateICmpEQ(Expected, At(Cache, offsetof(MethodEntry, Target), U64)));
                auto Slow = NewBlock("guard.pic"), Lookup = NewBlock("guard.lookup"), Done = NewBlock();
                auto Hit0From = B.GetInsertBlock();
                B.CreateCondBr(Hit0, Done, Slow, llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                B.SetInsertPoint(Slow);
                V* Hit = B.getFalse();
                for (unsigned J = 1; J < PicEntries; ++J)
                {
                    auto E = Addr(Cache, J * sizeof(MethodEntry));
                    Hit = B.CreateOr(Hit,
                                     B.CreateAnd(B.CreateICmpEQ(Key, At(E, offsetof(MethodEntry, Receiver), P)),
                                                 B.CreateICmpEQ(Expected, At(E, offsetof(MethodEntry, Target), U64))));
                }
                auto SlowFrom = B.GetInsertBlock();
                B.CreateCondBr(Hit, Done, Lookup);
                B.SetInsertPoint(Lookup);
                auto LookedUp = Helper(offsetof(FeatherRuntimeAbi, LookupVirtual), U64,
                                       {Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), L});
                auto Matched = B.CreateICmpEQ(LookedUp, Expected);
                if (N.Type == Repr::Bool)
                {
                    auto LookupFrom = B.GetInsertBlock();
                    B.CreateBr(Done);
                    B.SetInsertPoint(Done);
                    auto Phi = B.CreatePHI(B.getInt1Ty(), 3, "guard.callable");
                    Phi->addIncoming(B.getTrue(), Hit0From);
                    Phi->addIncoming(B.getTrue(), SlowFrom);
                    Phi->addIncoming(Matched, LookupFrom);
                    return Phi;
                }
                B.CreateCondBr(Matched, Done, ExitBlock(N.State));
                B.SetInsertPoint(Done);
            }
            else
            {
                Guard(B.CreateICmpEQ(L, Expected));
                if (I.Code == Op::CallMethod)
                    Guard(Tagged(Values[N.Inputs[1]], VmValue::ScriptTag));
            }
            return nullptr;
        }
        case K::GuardAllocation:
            EmitPoll(N.State, &N);
            return nullptr;
        case K::InlineEnter:
        {
            unsigned Depth = CallDepth(F, N.State);
            if (ModuleMayCollect[N.Target])
                EmitPoll(N.State, &N);
            if (!Fast)
                Continue(B.CreateICmpUGE(this->Depth(), B.getInt32(Depth)), ExitBlock(N.State));
            if (CanDispatchError(CurrentBlock, CurrentNode, N))
            {
                const auto& Target = BodyOf(F, N.Target);
                auto Args = CallArguments(F, N);
                for (unsigned J : ArgumentChecks(F, N))
                {
                    auto Bits = Box(Args[J]);
                    auto Err = NewBlock("inline.param.err"), Ok = NewBlock("inline.param.ok");
                    const auto& Type = Target.ParameterTypes[J];
                    if (IsOpenObjectContract(*F.Owner, Type))
                    {
                        GuardOpenObject(Bits, Err);
                        B.CreateBr(Ok);
                    }
                    else
                    {
                        auto Fits = ParameterFits(B, DirectContext, *F.Owner, N.Target, J, Bits, Box(Args.front()),
                                                  Target.CaptureCount ? Object(Box(N.Inputs.front())) : nullptr);
                        B.CreateCondBr(Fits, Ok, Err, llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                    }
                    B.SetInsertPoint(Err);
                    auto Closure = Target.CaptureCount ? Object(Box(N.Inputs.front()))
                                                       : llvm::ConstantPointerNull::get(P);
                    Helper(offsetof(FeatherRuntimeAbi, RaiseParamError), B.getVoidTy(),
                           {Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), B.getInt32(N.Target), B.getInt32(J),
                            Box(Args.front()), Closure});
                    DispatchNativeError(CurrentBlock, CurrentNode);
                    B.SetInsertPoint(Ok);
                }
            }
            else
                CheckCallArguments(N);
            return nullptr;
        }
        case K::LoadImport:
        {
            auto Imports = At(Sites(N.Function), offsetof(SiteView, Imports), P);
            auto Target = At(Imports, N.Key * sizeof(VmValue), U64);
            GuardOrRaise(N, B.CreateICmpNE(Target, B.getInt64(VmValue::NullTag)), FEATHER_ERR_IMPORT_UNINIT);
            return Target;
        }
        case K::LoadExport:
        {
            auto SitesBase = At(Sites(N.Function), offsetof(SiteView, ExportSites), P);
            auto Site = Addr(SitesBase, sizeof(ExportSite) * N.Pc);
            auto FastHit = NewBlock("export.fast"), Slow = NewBlock("export.slow"), Done = NewBlock("export.done");
            auto Hit = B.CreateAnd(Tagged(L, VmValue::NativeTag),
                                   B.CreateICmpEQ(L, At(Site, offsetof(ExportSite, Namespace), U64)));
            B.CreateCondBr(Hit, FastHit, Slow, llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
            B.SetInsertPoint(FastHit);
            auto FastBits = At(Site, offsetof(ExportSite, Callable), U64);
            B.CreateBr(Done);
            B.SetInsertPoint(Slow);
            auto Parent = PushRoots(N);
            SetEncodedInst(I);
            auto SlowBits = Helper(offsetof(FeatherRuntimeAbi, ResolveExportSlow), U64,
                                   {Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), L,
                                    B.getInt32(FindScalarSigForExport(N.Function, N.Pc))});
            PopRoots(Parent);
            CheckNativeResult(N, SlowBits);
            auto SlowFrom = B.GetInsertBlock();
            B.CreateBr(Done);
            B.SetInsertPoint(Done);
            auto Result = B.CreatePHI(U64, 2, "export");
            Result->addIncoming(FastBits, FastHit);
            Result->addIncoming(SlowBits, SlowFrom);
            return Result;
        }
        case K::GuardBool:
            Guard(Tagged(L, VmValue::BoolTag));
            return L;
        case K::ResolveScalar:
        {
            auto SitesBase = At(Sites(N.Function), offsetof(SiteView, ExportSites), P);
            auto Site = Addr(SitesBase, sizeof(ExportSite) * Key);
            return At(Site, offsetof(ExportSite, FastEntry), P);
        }
        case K::CallScalar:
        {
            const bool Bound = F.Nodes[N.Inputs[0]].Type == Repr::Ptr;
            auto FastPath = NewBlock("scalar.fast"), SlowPath = NewBlock("scalar.slow"),
                 Done = NewBlock("scalar.done");
            llvm::Type* ResultTy = N.Type == Repr::Bool ? B.getInt1Ty() : B.getDoubleTy();
            V* EntryPoint = nullptr;
            if (Bound)
            {
                EntryPoint = L;
                B.CreateCondBr(B.CreateAnd(ClearFlag(), B.CreateIsNotNull(L)), FastPath, SlowPath,
                               llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
            }
            else
            {
                auto CheckTarget = NewBlock("scalar.target"), CheckSig = NewBlock("scalar.sig");
                B.CreateCondBr(B.CreateAnd(ClearFlag(), B.CreateAnd(B.CreateICmpEQ(L, B.getInt64(VmValue::NullTag)),
                                                                    Tagged(R, VmValue::NativeTag))),
                               CheckTarget, SlowPath, llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                B.SetInsertPoint(CheckTarget);
                auto Target = Field(R, Layout::FastNative, P);
                B.CreateCondBr(B.CreateIsNotNull(Target), CheckSig, SlowPath,
                               llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                B.SetInsertPoint(CheckSig);
                EntryPoint = At(Target, offsetof(FastNativeTarget, Entry), P);
                B.CreateCondBr(B.CreateICmpEQ(At(Target, offsetof(FastNativeTarget, Signature), B.getInt16Ty()),
                                              B.getInt16(I.BC.B)),
                               FastPath, SlowPath, llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
            }
            B.SetInsertPoint(FastPath);
            std::vector<V*> Args;
            std::vector<llvm::Type*> Types;
            for (size_t J = Bound ? 1 : 2; J < N.Inputs.size(); ++J)
            {
                auto ArgVal = Values[N.Inputs[J]];
                Args.push_back(ArgVal);
                Types.push_back(ArgVal->getType());
            }
            auto Depth = At(Sites(N.Function), offsetof(SiteView, NativeDepth), P);
            auto Before = B.CreateLoad(B.getInt32Ty(), Depth);
            B.CreateStore(B.CreateAdd(Before, B.getInt32(1)), Depth);
            auto Call = B.CreateCall(llvm::FunctionType::get(ResultTy, Types, false), EntryPoint, Args);
            Call->setDoesNotThrow();
            if (ResultTy->isIntegerTy(1))
                Call->addRetAttr(llvm::Attribute::ZExt);
            for (unsigned J = 0; J < Types.size(); ++J)
                if (Types[J]->isIntegerTy(1))
                    Call->addParamAttr(J, llvm::Attribute::ZExt);
            B.CreateStore(Before, Depth);
            auto FastFrom = B.GetInsertBlock();
            B.CreateBr(Done);

            B.SetInsertPoint(SlowPath);
            std::vector<V*> WindowValues;
            if (Bound)
            {
                const auto ExportPc = static_cast<uint32_t>(F.Nodes[N.Inputs[0]].Key);
                const auto AliasConst = static_cast<uint32_t>(F.Nodes[N.Inputs[0]].Binding);
                auto SitesBase = At(Sites(N.Function), offsetof(SiteView, ExportSites), P);
                auto Site = Addr(SitesBase, sizeof(ExportSite) * ExportPc);
                auto Ns = At(Site, offsetof(ExportSite, Namespace), U64);
                auto CachedExport = NewBlock("scalar.export.cached"), ColdExport = NewBlock("scalar.export.cold"),
                     ReadyExport = NewBlock("scalar.export.ready");
                B.CreateCondBr(B.CreateICmpNE(Ns, B.getInt64(VmValue::NullTag)), CachedExport, ColdExport,
                               llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                B.SetInsertPoint(CachedExport);
                auto CachedCallee = At(Site, offsetof(ExportSite, Callable), U64);
                B.CreateBr(ReadyExport);
                B.SetInsertPoint(ColdExport);
                auto LoadedNs = Helper(offsetof(FeatherRuntimeAbi, LoadGlobalSlow), U64,
                                       {Arg(4), B.getInt32(N.Function), B.getInt32(ExportPc), B.getInt32(AliasConst)});
                CheckNativeResult(N, LoadedNs);
                auto ParentCold = PushRoots(N);
                SetEncodedInst(BodyOf(F, N.Function).Code[ExportPc]);
                auto ColdCallee = Helper(offsetof(FeatherRuntimeAbi, ResolveExportSlow), U64,
                                         {Arg(4), B.getInt32(N.Function), B.getInt32(ExportPc), LoadedNs,
                                          B.getInt32(I.BC.B)});
                PopRoots(ParentCold);
                CheckNativeResult(N, ColdCallee);
                auto ColdFrom = B.GetInsertBlock();
                B.CreateBr(ReadyExport);
                B.SetInsertPoint(ReadyExport);
                auto CalleePhi = B.CreatePHI(U64, 2, "scalar.callee");
                CalleePhi->addIncoming(CachedCallee, CachedExport);
                CalleePhi->addIncoming(ColdCallee, ColdFrom);
                WindowValues.reserve(1 + N.Inputs.size());
                WindowValues.push_back(B.getInt64(VmValue::NullTag));
                WindowValues.push_back(CalleePhi);
                for (size_t J = 1; J < N.Inputs.size(); ++J)
                    WindowValues.push_back(Box(N.Inputs[J]));
            }
            else
            {
                WindowValues.reserve(N.Inputs.size());
                WindowValues.push_back(L);
                WindowValues.push_back(R);
                for (size_t J = 2; J < N.Inputs.size(); ++J)
                    WindowValues.push_back(Box(N.Inputs[J]));
            }
            auto SlowBits = EmitCallAny(N, WindowValues, true);
            V* SlowVal = nullptr;
            if (N.Type == Repr::Bool)
            {
                Continue(Tagged(SlowBits, VmValue::BoolTag), ExitBlock(N.State));
                SlowVal = B.CreateTrunc(SlowBits, B.getInt1Ty());
            }
            else
            {
                Continue(B.CreateICmpULT(SlowBits, B.getInt64(VmValue::NullTag)), ExitBlock(N.State));
                SlowVal = B.CreateBitCast(SlowBits, B.getDoubleTy());
            }
            auto SlowFrom = B.GetInsertBlock();
            B.CreateBr(Done);

            B.SetInsertPoint(Done);
            auto Phi = B.CreatePHI(ResultTy, 2, "scalar.res");
            Phi->addIncoming(Call, FastFrom);
            Phi->addIncoming(SlowVal, SlowFrom);
            return Phi;
        }
        case K::ResolveForeign:
        {
            auto Site = Addr(At(Sites(N.Function), offsetof(SiteView, Foreign), P), sizeof(ForeignSite) * N.Key);
            return At(Site, offsetof(ForeignSite, Entry), P);
        }
        case K::CallForeign:
            return ForeignCall(N);
        case K::LoadGlobal:
        {
            auto Slot = Load(Cell(At(Sites(N.Function), offsetof(SiteView, Globals), P), N.Pc), P, RuntimeTag);
            auto FastHit = NewBlock(), Slow = NewBlock(), Done = NewBlock();
            B.CreateCondBr(B.CreateIsNull(Slot), Slow, FastHit, ColdWeights());
            B.SetInsertPoint(FastHit);
            auto FastBits = Load(Slot, U64, ValueTag);
            Guard(B.CreateICmpULT(FastBits, B.getInt64(VmValue::RaisedTag)));
            auto FastEnd = B.GetInsertBlock();
            B.CreateBr(Done);
            B.SetInsertPoint(Slow);
            auto SlowBits = Helper(offsetof(FeatherRuntimeAbi, LoadGlobalSlow), U64,
                                   {Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), B.getInt32(Key)});
            CheckNativeResult(N, SlowBits);
            auto SlowEnd = B.GetInsertBlock();
            B.CreateBr(Done);
            B.SetInsertPoint(Done);
            auto Result = B.CreatePHI(U64, 2, "global");
            Result->addIncoming(FastBits, FastEnd);
            Result->addIncoming(SlowBits, SlowEnd);
            return Result;
        }
        case K::RuntimeOp:
        {
            if (I.Code == Op::IsBuiltinBuffer)
            {
                auto Check = NewBlock("isbuf.check"), Done = NewBlock("isbuf.done");
                auto Start = B.GetInsertBlock();
                B.CreateCondBr(Tagged(L, VmValue::NativeTag), Check, Done);
                B.SetInsertPoint(Check);
                auto Match = B.CreateICmpEQ(Field(L, Layout::NativeMemoryKind, B.getInt8Ty()),
                                            B.getInt8(unsigned(VmNativeBox::MemoryKind::Buffer)));
                B.CreateBr(Done);
                B.SetInsertPoint(Done);
                auto Phi = B.CreatePHI(B.getInt1Ty(), 2, "isbuf");
                Phi->addIncoming(B.getFalse(), Start);
                Phi->addIncoming(Match, Check);
                return B.CreateOr(B.CreateZExt(Phi, U64), B.getInt64(VmValue::BoolTag));
            }
            if (I.Code == Op::Negate && N.Type == Repr::Boxed && N.Inputs.size() == 1)
            {
                auto LB = Box(N.Inputs[0]);
                auto FastBB = NewBlock("neg.fast"), SlowBB = NewBlock("neg.slow"), DoneBB = NewBlock("neg.done");
                B.CreateCondBr(B.CreateICmpULT(LB, B.getInt64(VmValue::NullTag)), FastBB, SlowBB,
                               llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                B.SetInsertPoint(FastBB);
                auto FastBits = BoxDouble(B.CreateFNeg(B.CreateBitCast(LB, B.getDoubleTy())));
                auto FastFrom = B.GetInsertBlock();
                B.CreateBr(DoneBB);
                B.SetInsertPoint(SlowBB);
                auto SlowBits = WorkerOperation(N, N.Inputs);
                auto SlowFrom = B.GetInsertBlock();
                B.CreateBr(DoneBB);
                B.SetInsertPoint(DoneBB);
                auto Phi = B.CreatePHI(U64, 2, "neg");
                Phi->addIncoming(FastBits, FastFrom);
                Phi->addIncoming(SlowBits, SlowFrom);
                return Phi;
            }
            if (N.Type == Repr::Boxed && N.Inputs.size() == 2 &&
                (I.Code == Op::Add || I.Code == Op::Sub || I.Code == Op::Mul || I.Code == Op::Div ||
                 I.Code == Op::AddConst || I.Code == Op::SubConst || I.Code == Op::MulConst ||
                 I.Code == Op::Less || I.Code == Op::LessEqual))
            {
                auto LB = Box(N.Inputs[0]), RB = Box(N.Inputs[1]);
                const bool PreferString =
                    I.Code == Op::Add && (F.Nodes[N.Inputs[0]].Fact.Tag == Bytecode::Kind::String ||
                                          F.Nodes[N.Inputs[1]].Fact.Tag == Bytecode::Kind::String);
                if (PreferString)
                {
                    auto BothStr = B.CreateAnd(Tagged(LB, VmValue::StringTag), Tagged(RB, VmValue::StringTag));
                    auto StrBB = NewBlock("add.str"), SlowBB = NewBlock("arith.slow"), DoneBB = NewBlock("arith.done");
                    B.CreateCondBr(BothStr, StrBB, SlowBB,
                                   llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                    B.SetInsertPoint(StrBB);
                    auto Hit = Helper(offsetof(FeatherRuntimeAbi, TryConcat), U64, {Arg(4), LB, RB});
                    auto StrFrom = B.GetInsertBlock();
                    B.CreateCondBr(B.CreateICmpNE(Hit, B.getInt64(UINT64_MAX)), DoneBB, SlowBB,
                                   llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                    B.SetInsertPoint(SlowBB);
                    auto SlowBits = WorkerOperation(N, N.Inputs);
                    auto SlowFrom = B.GetInsertBlock();
                    B.CreateBr(DoneBB);
                    B.SetInsertPoint(DoneBB);
                    auto Phi = B.CreatePHI(U64, 2, "add.str.res");
                    Phi->addIncoming(Hit, StrFrom);
                    Phi->addIncoming(SlowBits, SlowFrom);
                    return Phi;
                }
                auto BothNum = B.CreateAnd(B.CreateICmpULT(LB, B.getInt64(VmValue::NullTag)),
                                           B.CreateICmpULT(RB, B.getInt64(VmValue::NullTag)));
                auto FastBB = NewBlock("arith.fast"), SlowBB = NewBlock("arith.slow"),
                     DoneBB = NewBlock("arith.done");
                Block* StrCheckBB = I.Code == Op::Add ? NewBlock("add.str.check") : nullptr;
                B.CreateCondBr(BothNum, FastBB, StrCheckBB ? StrCheckBB : SlowBB,
                               llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                B.SetInsertPoint(FastBB);
                auto LD = B.CreateBitCast(LB, B.getDoubleTy()), RD = B.CreateBitCast(RB, B.getDoubleTy());
                if (I.Code == Op::Div)
                {
                    auto DivOkBB = NewBlock("div.ok");
                    B.CreateCondBr(B.CreateFCmpONE(RD, llvm::ConstantFP::get(B.getDoubleTy(), 0.0)), DivOkBB, SlowBB,
                                   llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                    B.SetInsertPoint(DivOkBB);
                }
                V* FastBits = nullptr;
                switch (I.Code)
                {
                case Op::Add:
                case Op::AddConst:
                    FastBits = BoxDouble(B.CreateFAdd(LD, RD));
                    break;
                case Op::Sub:
                case Op::SubConst:
                    FastBits = BoxDouble(B.CreateFSub(LD, RD));
                    break;
                case Op::Mul:
                case Op::MulConst:
                    FastBits = BoxDouble(B.CreateFMul(LD, RD));
                    break;
                case Op::Div:
                    FastBits = BoxDouble(B.CreateFDiv(LD, RD));
                    break;
                case Op::Less:
                    FastBits = B.CreateOr(B.CreateZExt(B.CreateFCmpOLT(LD, RD), U64), B.getInt64(VmValue::BoolTag));
                    break;
                case Op::LessEqual:
                    FastBits = B.CreateOr(B.CreateZExt(B.CreateFCmpOLE(LD, RD), U64), B.getInt64(VmValue::BoolTag));
                    break;
                default:
                    throw std::logic_error("unexpected numeric opcode");
                }
                auto FastFrom = B.GetInsertBlock();
                B.CreateBr(DoneBB);
                V* StrHit = nullptr;
                Block* StrFrom = nullptr;
                if (StrCheckBB)
                {
                    B.SetInsertPoint(StrCheckBB);
                    auto BothStr = B.CreateAnd(Tagged(LB, VmValue::StringTag), Tagged(RB, VmValue::StringTag));
                    auto StrBB = NewBlock("add.str");
                    B.CreateCondBr(BothStr, StrBB, SlowBB);
                    B.SetInsertPoint(StrBB);
                    StrHit = Helper(offsetof(FeatherRuntimeAbi, TryConcat), U64, {Arg(4), LB, RB});
                    StrFrom = B.GetInsertBlock();
                    B.CreateCondBr(B.CreateICmpNE(StrHit, B.getInt64(UINT64_MAX)), DoneBB, SlowBB,
                                   llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                }
                B.SetInsertPoint(SlowBB);
                auto SlowBits = WorkerOperation(N, N.Inputs);
                auto SlowFrom = B.GetInsertBlock();
                B.CreateBr(DoneBB);
                B.SetInsertPoint(DoneBB);
                auto Phi = B.CreatePHI(U64, StrCheckBB ? 3 : 2, "arith");
                Phi->addIncoming(FastBits, FastFrom);
                if (StrCheckBB)
                    Phi->addIncoming(StrHit, StrFrom);
                Phi->addIncoming(SlowBits, SlowFrom);
                return Phi;
            }
            if (N.IsLeafArrayCall())
            {
                auto Input = [&](unsigned J) -> V*
                {
                    return J < N.Inputs.size() ? Box(N.Inputs[J]) : B.getInt64(UINT64_MAX);
                };
                auto Bits = Helper(offsetof(FeatherRuntimeAbi, ArrayOp), U64,
                                   {B.getInt32(I.BC.C), Input(0), Input(1), Input(2)});
                auto Slow = NewBlock("arrayop.slow"), Done = NewBlock("arrayop.done");
                auto FastFrom = B.GetInsertBlock();
                B.CreateCondBr(B.CreateICmpEQ(Bits, B.getInt64(UINT64_MAX)), Slow, Done, ColdWeights());
                B.SetInsertPoint(Slow);
                auto SlowBits = WorkerOperation(N, N.Inputs);
                auto SlowFrom = B.GetInsertBlock();
                B.CreateBr(Done);
                B.SetInsertPoint(Done);
                auto Phi = B.CreatePHI(U64, 2, "arrayop");
                Phi->addIncoming(Bits, FastFrom);
                Phi->addIncoming(SlowBits, SlowFrom);
                return Phi;
            }
            if (N.VirtualClosure != NoId)
            {
                auto Slot = Stack(U64);
                ClosureCells.emplace(N.VirtualClosure, Slot);
                B.CreateStore(B.getInt64(VmValue::NullTag), Slot);
                if (I.Code == Op::BindFactory)
                {
                    const auto& Literal = F.Nodes[LiteralDefinition(F, N.VirtualClosure)];
                    auto Target = InstructionOf(F, Literal).BC.B;
                    auto Env = F.Owner->IsClosedType(I.Bx) ? llvm::ConstantPointerNull::get(P) : HiddenEnvironment(N);
                    SetEncodedInst(I);
                    auto Model = Helper(offsetof(FeatherRuntimeAbi, ClosurePrototype), U64,
                                        {Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), B.getInt32(Target), Env,
                                         R ? R : B.getInt64(VmValue::NullTag)});
                    Guard(B.CreateICmpNE(Model, B.getInt64(UINT64_MAX)));
                    return Model;
                }
                return Load(Cell(Arg(5), I.BC.B), U64, ImmutableTag);
            }
            if (I.Code == Op::BranchEqual || I.Code == Op::BranchNotEqual || I.Code == Op::NotEqual ||
                I.Code == Op::Equal)
            {
                V* Eq = BoxedEqual(N, L, R);
                if (I.Code == Op::BranchNotEqual || I.Code == Op::NotEqual)
                    Eq = B.CreateNot(Eq);
                if (N.Type != Repr::Bool)
                    return B.CreateOr(B.CreateZExt(Eq, U64), B.getInt64(VmValue::BoolTag));
                return I.Flags & Instruction::Invert ? B.CreateNot(Eq) : Eq;
            }
            if (I.Code == Op::ResolveMethod)
            {
                auto Script = NewBlock(), Slow = NewBlock(), Done = NewBlock();
                auto Head = llvm::PHINode::Create(U64, 2, "callable", Done);
                auto Self = llvm::PHINode::Create(U64, 2, "receiver", Done);
                B.CreateCondBr(Tagged(L, VmValue::ScriptTag), Script, Slow);
                B.SetInsertPoint(Script);
                auto Shape = Field(L, Layout::Shape, P);
                auto HasShape = B.CreateIsNotNull(Shape);
                auto ScriptCheck = NewBlock();
                B.CreateCondBr(B.CreateOr(HasShape, IsArray(L)), ScriptCheck, Slow);
                B.SetInsertPoint(ScriptCheck);
                auto View = Sites(N.Function);
                auto Shaped = NewBlock(), Array = NewBlock(), Ready = NewBlock();
                auto Key = llvm::PHINode::Create(P, 2, "method.key", Ready);
                B.CreateCondBr(HasShape, Shaped, Array);
                B.SetInsertPoint(Shaped);
                Key->addIncoming(Load(Addr(Shape, Layout::MethodKey), P, ImmutableTag), B.GetInsertBlock());
                B.CreateBr(Ready);
                B.SetInsertPoint(Array);
                Key->addIncoming(At(View, offsetof(SiteView, ArrayReceiver), P), B.GetInsertBlock());
                B.CreateBr(Ready);
                B.SetInsertPoint(Ready);
                auto Target = CachedMethod(N, Key, Slow);
                Head->addIncoming(Target, B.GetInsertBlock());
                Self->addIncoming(L, B.GetInsertBlock());
                B.CreateBr(Done);
                B.SetInsertPoint(Slow);
                auto Second = Stack(U64);
                auto Parent = PushRoots(N);
                SetEncodedInst(I);
                auto Bits = Helper(offsetof(FeatherRuntimeAbi, ResolveMethodSlow), U64,
                                   {Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), L, Second});
                PopRoots(Parent);
                CheckNativeResult(N, Bits);
                Head->addIncoming(Bits, B.GetInsertBlock());
                Self->addIncoming(Load(Second, U64), B.GetInsertBlock());
                B.CreateBr(Done);
                B.SetInsertPoint(Done);
                Projections[{static_cast<ValueId>(&N - F.Nodes.data()), I.A + 1u}] = Self;
                return Head;
            }
            if (I.Code == Op::JumpIfTrue || I.Code == Op::JumpIfFalse)
            {
                auto Tag = F.Nodes[N.Inputs[0]].Fact.Tag;
                if (!Bytecode::PlainValue(Tag))
                    Guard(B.CreateICmpULT(L, B.getInt64(VmValue::RaisedTag)));
                V* Truth = nullptr;
                if (Tag == Bytecode::Kind::String)
                {
                    Truth =
                        B.CreateICmpNE(Load(ObjectField(L, Layout::StringLength), U64, ImmutableTag), B.getInt64(0));
                }
                else if (Bytecode::PlainValue(Tag))
                {
                    Truth = B.CreateAnd(B.CreateICmpNE(B.CreateAnd(L, B.getInt64(INT64_MAX)), B.getInt64(0)),
                                        B.CreateAnd(B.CreateICmpNE(L, B.getInt64(VmValue::NullTag)),
                                                    B.CreateAnd(B.CreateICmpNE(L, B.getInt64(VmValue::BoolTag)),
                                                                B.CreateICmpNE(L, B.getInt64(VmValue::ByteTag)))));
                }
                else
                {
                    auto IsStr = NewBlock("truth.str"), NotStr = NewBlock("truth.other"),
                         Done = NewBlock("truth.done");
                    B.CreateCondBr(Tagged(L, VmValue::StringTag), IsStr, NotStr, ColdWeights());
                    B.SetInsertPoint(IsStr);
                    auto StrTruth =
                        B.CreateICmpNE(Load(ObjectField(L, Layout::StringLength), U64, ImmutableTag), B.getInt64(0));
                    B.CreateBr(Done);
                    B.SetInsertPoint(NotStr);
                    auto OtherTruth =
                        B.CreateAnd(B.CreateICmpNE(B.CreateAnd(L, B.getInt64(INT64_MAX)), B.getInt64(0)),
                                    B.CreateAnd(B.CreateICmpNE(L, B.getInt64(VmValue::NullTag)),
                                                B.CreateAnd(B.CreateICmpNE(L, B.getInt64(VmValue::BoolTag)),
                                                            B.CreateICmpNE(L, B.getInt64(VmValue::ByteTag)))));
                    B.CreateBr(Done);
                    B.SetInsertPoint(Done);
                    auto Phi = B.CreatePHI(B.getInt1Ty(), 2, "truth");
                    Phi->addIncoming(StrTruth, IsStr);
                    Phi->addIncoming(OtherTruth, NotStr);
                    Truth = Phi;
                }
                return I.Code == Op::JumpIfTrue ? Truth : B.CreateNot(Truth);
            }
            return Step(N);
        }
        case K::CallDirect:
            return Direct(N);
        case K::CallVirtual:
            return Virtual(N);
        case K::NewArray:
        case K::NewInstance:
        {
            V* Bits;
            V* Env = nullptr;
            if (I.Code == Op::NewInstance)
            {
                auto* View = Sites(N.Function);
                auto* VmPtr = At(View, offsetof(SiteView, Machine), P);
                auto* AllocBase = At(View, offsetof(SiteView, Allocations), P);
                auto* Site = Addr(AllocBase, N.Pc * sizeof(AllocationSite));
                auto* Call = B.CreateCall(GetAllocInstanceHelper(), {VmPtr, Site});
                Call->setCallingConv(llvm::CallingConv::Fast);
                Bits = Call;
            }
            else if (I.Code == Op::NewArray && F.Owner->IsClosedType(I.Bx))
            {
                const auto& E = F.Owner->Types.at(I.Bx);
                StorageKind Knd = N.Elements != ArrayLayout::Runtime
                                      ? N.Elements
                                      : (E.Kind == TypeKind::Primitive ? PrimitiveStorage(E.Name) : StorageKind::Boxed);
                uint8_t ElemMask = 0;
                if (E.Kind == TypeKind::Dynamic)
                    ElemMask = UINT8_MAX;
                else if (E.Kind == TypeKind::Primitive)
                {
                    if (E.Name == "number")
                        ElemMask = TypeBit(ValueType::Number);
                    else if (E.Name == "bool")
                        ElemMask = TypeBit(ValueType::Bool);
                    else if (E.Name == "byte")
                        ElemMask = TypeBit(ValueType::Byte);
                    else if (E.Name == "string")
                        ElemMask = TypeBit(ValueType::String);
                    else if (E.Name == "null")
                        ElemMask = TypeBit(ValueType::Null);
                }
                uint8_t StoreMask = Knd == StorageKind::Float64 ? TypeBit(ValueType::Number)
                                    : Knd == StorageKind::Bool8 ? TypeBit(ValueType::Bool)
                                    : Knd == StorageKind::Byte8 ? TypeBit(ValueType::Byte)
                                                                : ElemMask;
                uint64_t Cap = (4u * sizeof(VmValue)) / StorageWidth(Knd);
                auto* View = Sites(N.Function);
                auto* VmPtr = At(View, offsetof(SiteView, Machine), P);
                auto* Guard = Addr(At(View, offsetof(SiteView, Types), P), I.Bx * sizeof(TypeGuard));
                auto* Call = B.CreateCall(GetAllocArrayHelper(),
                                          {VmPtr, Guard, B.getInt8(uint8_t(Knd)), B.getInt8(StoreMask),
                                           B.getInt8(ElemMask), B.getInt64(Cap)});
                Call->setCallingConv(llvm::CallingConv::Fast);
                Bits = Call;
            }
            else
            {
                Env = F.Owner->IsClosedType(I.Bx) ? llvm::ConstantPointerNull::get(P) : HiddenEnvironment(N);
                SetEncodedInst(I);
                Bits = Helper(offsetof(FeatherRuntimeAbi, TryNewTyped), U64,
                              {Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), Env,
                               L ? L : B.getInt64(VmValue::NullTag), B.getInt32(uint32_t(N.Elements))});
            }
            auto Hit = B.GetInsertBlock();
            auto Slow = NewBlock("allocation.slow"), Done = NewBlock();
            B.CreateCondBr(B.CreateICmpEQ(Bits, B.getInt64(UINT64_MAX)), Slow, Done, ColdWeights());
            B.SetInsertPoint(Slow);
            auto Allocated = WorkerOperation(N, N.Inputs, Env);
            auto From = B.GetInsertBlock();
            B.CreateBr(Done);
            B.SetInsertPoint(Done);
            auto Result = B.CreatePHI(U64, 2);
            Result->addIncoming(Bits, Hit);
            Result->addIncoming(Allocated, From);
            Bits = Result;
            if (I.Code == Op::NewArray && N.Elements == ArrayLayout::Runtime &&
                F.Owner->Types.at(N.Key).Kind == TypeKind::Dynamic)
                DynamicArrays.insert(Bits);
            return Bits;
        }
        case K::CallDynamic:
            return DynamicCall(N, I.Code == Op::CallMethod);
        default:
            throw std::logic_error("unexpected SSA node");
        }
    }

    // 发射函数完整 LLVM IR：初始化 TBAA 树与入口分发、按逆后序遍历基本块填充指令与 PHI 节点、按需释放堆状态缓冲区
    void Run()
    {
        llvm::MDBuilder MD(B.getContext());
        auto Root = MD.createTBAARoot("Feather");
        auto Tag = [&](llvm::StringRef Name)
        {
            auto T = MD.createTBAAScalarTypeNode(Name, Root);
            return MD.createTBAAStructTagNode(T, T, 0);
        };
        RuntimeTag = Tag("runtime");
        ImmutableTag = Tag("immutable");
        ArrayElemTag = Tag("array elements");
        BufferBytesTag = Tag("buffer bytes");
        StringBytesTag = Tag("string bytes");
        CellType = MD.createTBAAScalarTypeNode("value", Root);
        ValueTag = MD.createTBAAStructTagNode(CellType, CellType, 0);
        auto Start = NewBlock("entry");
        for (auto& Block : F.Blocks)
            Blocks.push_back(NewBlock());
        Cold.resize(F.States.size());
        Values.resize(F.Nodes.size());
        Transfer = NewBlock("transfer");
        B.SetInsertPoint(Transfer);
        if (Fast)
            ReturnDirect();
        else
            B.CreateRet(B.getInt32(FEATHER_NATIVE_TRANSFER));
        B.SetInsertPoint(Start);
        if (Fast)
        {
            DirectContext = Entry.getArg(0);
            auto P = B.getPtrTy();
            SavedArgs[0] = At(DirectContext, offsetof(FeatherDirectContext, Abi), P);
            auto Fn = At(DirectContext, offsetof(FeatherDirectContext, Functions), P);
            SavedArgs[1] = Load(Cell(Fn, F.Function), P, RuntimeTag);
            SavedArgs[2] = llvm::ConstantPointerNull::get(P);
            SavedArgs[3] = At(DirectContext, offsetof(FeatherDirectContext, CollectFlag), P);
            SavedArgs[4] = At(DirectContext, offsetof(FeatherDirectContext, Activation), P);
            SavedArgs[5] = At(DirectContext, offsetof(FeatherDirectContext, Constants), P);
            SavedArgs[6] = B.getInt32(0);
        }
        else
        {
            for (unsigned J = 0; J < 7; ++J)
                SavedArgs[J] = Entry.getArg(J);
            DirectContext = Stack(B.getInt64Ty(), sizeof(FeatherDirectContext) / 8);
            Store(Arg(0), Addr(DirectContext, offsetof(FeatherDirectContext, Abi)), RuntimeTag);
            Store(At(Arg(1), offsetof(SiteView, Functions), B.getPtrTy()),
                  Addr(DirectContext, offsetof(FeatherDirectContext, Functions)), RuntimeTag);
            Store(Arg(3), Addr(DirectContext, offsetof(FeatherDirectContext, CollectFlag)), RuntimeTag);
            Store(Arg(4), Addr(DirectContext, offsetof(FeatherDirectContext, Activation)), RuntimeTag);
            Store(Arg(5), Addr(DirectContext, offsetof(FeatherDirectContext, Constants)), RuntimeTag);
        }
        Window = B.CreateAlloca(B.getPtrTy());
        B.CreateStore(Arg(2), Window);
        unsigned Capacity = 1;
        unsigned MaxOperands = 0;
        for (auto& N : F.Nodes)
        {
            Capacity = std::max(Capacity, unsigned(N.Roots.size()));
            if (N.Op == K::RuntimeOp || N.Op == K::CheckStore || N.Op == K::StoreDynField || N.Op == K::NewInstance ||
                N.Op == K::NewArray || N.Op == K::ConcatStrings || N.Op == K::TryConcat || N.Op == K::CallDynamic ||
                N.Op == K::StringQuery || N.Op == K::StringSubstring)
                MaxOperands = std::max(MaxOperands, unsigned(N.Inputs.size()));
            if (N.Op == K::LookupStringSlot ||
                (N.Op == K::GuardShape &&
                 (InstructionOf(F, N).Code == Op::SetField || InstructionOf(F, N).Code == Op::GetField ||
                  InstructionOf(F, N).Code == Op::GetIndex || InstructionOf(F, N).Code == Op::GetIndexOffset ||
                  InstructionOf(F, N).Code == Op::SetIndex)))
            {
                MaxOperands = std::max(MaxOperands, 3u);
                if (N.State != NoId)
                    Capacity = std::max(Capacity, unsigned(F.States[N.State].Slots.size()));
            }
            if (N.Op == K::CallDirect || N.Op == K::CallVirtual || N.Op == K::CallForeign)
                MaxOperands = std::max(MaxOperands, 1u + unsigned(N.Inputs.size()));
            if (N.Op == K::CallScalar)
                MaxOperands = std::max(MaxOperands, 2u + unsigned(N.Inputs.size()));
        }
        RootRecord = Stack(B.getInt64Ty(), sizeof(FeatherRootSpan) / 8);
        std::vector<ValueId> UniqueRoots;
        for (StateId S = 0; S < F.States.size(); ++S)
        {
            UniqueRoots.clear();
            auto Count = [&](ValueId Id)
            {
                if (Id == NoId || F.Nodes[Id].Type != Repr::Boxed)
                    return;
                if (std::ranges::find(UniqueRoots, Id) == UniqueRoots.end())
                    UniqueRoots.push_back(Id);
            };
            for (StateId Cur = S; Cur != NoId; Cur = F.States[Cur].Caller)
            {
                const auto& State = F.States[Cur];
                for (const auto& Slot : State.Slots)
                    if (!Slot.Home)
                        Count(Slot.Value);
                for (auto ArgId : State.Arguments)
                    Count(ArgId);
            }
            Capacity = std::max(Capacity, unsigned(UniqueRoots.size()));
        }
        constexpr unsigned StackWords = 128;
        const unsigned Words = Capacity + MaxOperands;
        const bool HeapBuffer = Words > StackWords && (!Fast || MaxOperands);
        if (!HeapBuffer)
            Scratch = B.CreateAlloca(B.getInt64Ty(), B.getInt32(Words));
        else
        {
            Scratch = Helper(offsetof(FeatherRuntimeAbi, StateBuffer), B.getPtrTy(),
                             {Arg(4), llvm::ConstantPointerNull::get(B.getPtrTy()), B.getInt32(Words)});
            Continue(B.CreateIsNotNull(Scratch), Transfer);
            Start = B.GetInsertBlock();
        }
        Operands = MaxOperands ? Cell(Scratch, Capacity) : llvm::ConstantPointerNull::get(B.getPtrTy());
        Next = B.CreateAlloca(B.getInt32Ty());
        auto Resume = NewBlock("resume");
        auto Dispatch = B.CreateSwitch(Arg(6), Resume);
        Dispatch->addCase(B.getInt32(0), Blocks[0]);
        IncomingPc = llvm::PHINode::Create(B.getInt32Ty(), 1, "start.pc", Blocks[0]);
        IncomingPc->addIncoming(Arg(6), Start);
        if (Fast)
            for (unsigned J = 0; J < BodyOf(F, F.Function).ParameterCount; ++J)
            {
                auto Phi = llvm::PHINode::Create(Entry.getArg(2 + J)->getType(), 1, "argument", Blocks[0]);
                Phi->addIncoming(Entry.getArg(2 + J), Start);
                Actuals.push_back(Phi);
            }
        for (auto& N : F.Nodes)
            if (N.Op == K::EntryAt)
            {
                Dispatch->addCase(B.getInt32(static_cast<unsigned>(N.Key)), Blocks[0]);
                IncomingPc->addIncoming(Arg(6), Start);
            }
        B.SetInsertPoint(Resume);
        if (Fast)
            B.CreateUnreachable();
        else
            B.CreateRet(Arg(6));
        std::vector<unsigned> Order;
        std::vector<bool> Seen(Blocks.size());
        auto Visit = [&](auto& Self, unsigned Index) -> void
        {
            if (Seen[Index])
                return;
            Seen[Index] = true;
            for (auto& E : F.Blocks[Index].End.Edges)
                Self(Self, E.To);
            for (auto& E : F.Blocks[Index].Exceptions)
                Self(Self, E.Landing);
            Order.push_back(Index);
        };
        Visit(Visit, 0);
        std::ranges::reverse(Order);
        for (unsigned J : Order)
        {
            B.SetInsertPoint(Blocks[J]);
            for (auto V : F.Blocks[J].Params)
                Values[V] = B.CreatePHI(Type(F.Nodes[V].Type), static_cast<unsigned>(F.Blocks[J].Pred.size()));
        }
        std::vector<unsigned> UseCount(F.Nodes.size(), 0);
        for (const auto& Node : F.Nodes)
            for (auto In : Node.Inputs)
                if (In < UseCount.size())
                    ++UseCount[In];
        for (const auto& BInfo : F.Blocks)
        {
            if (BInfo.End.Input < UseCount.size())
                ++UseCount[BInfo.End.Input];
            for (const auto& E : BInfo.End.Edges)
                for (auto A : E.Args)
                    if (A < UseCount.size())
                        ++UseCount[A];
        }
        for (const auto& S : F.States)
        {
            for (const auto& Slot : S.Slots)
                if (Slot.Value < UseCount.size())
                    ++UseCount[Slot.Value];
            for (auto A : S.Arguments)
                if (A < UseCount.size())
                    ++UseCount[A];
        }
        std::vector<Block*> Tails(Blocks.size());
        for (unsigned J : Order)
        {
            CurrentBlock = J;
            auto& Block = F.Blocks[J];
            B.SetInsertPoint(Blocks[J]);
            for (size_t KIdx = 0; KIdx < Block.Code.size(); ++KIdx)
            {
                auto V = Block.Code[KIdx];
                CurrentNode = V;
                const auto& N = F.Nodes[V];
                if (N.Op == K::GuardAppendCapacity && KIdx + 1 < Block.Code.size())
                {
                    size_t EndIdx = KIdx;
                    ValueId AppendId = NoId;
                    for (size_t Scan = KIdx + 1; Scan < Block.Code.size(); ++Scan)
                    {
                        const auto& SNode = F.Nodes[Block.Code[Scan]];
                        if (SNode.Pc != N.Pc || SNode.Function != N.Function)
                            break;
                        if (SNode.Op == K::WriteBarrier)
                            EndIdx = Scan;
                        else if (SNode.Op == K::ArrayAppend)
                        {
                            AppendId = Block.Code[Scan];
                            EndIdx = Scan;
                            break;
                        }
                        else
                            break;
                    }
                    if (AppendId != NoId)
                    {
                        auto Self = Box(N.Inputs[0]);
                        auto Size = Field(Self, Layout::Count, B.getInt64Ty());
                        auto Capacity = Field(Self, Layout::Capacity, B.getInt64Ty());
                        auto Full = NewBlock("append.full"), Ready = NewBlock("append.ready"),
                             SlowGrow = NewBlock("append.slow"), DoneAppend = NewBlock("append.done");
                        B.CreateCondBr(B.CreateICmpEQ(Size, Capacity), Full, Ready, ColdWeights());
                        B.SetInsertPoint(Full);
                        auto ParentGrow = PushRoots(N);
                        auto Ok = Helper(offsetof(FeatherRuntimeAbi, TryGrowArray), B.getInt32Ty(), {Arg(4), Self});
                        PopRoots(ParentGrow);
                        B.CreateCondBr(B.CreateIsNotNull(Ok), Ready, SlowGrow,
                                       llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                        B.SetInsertPoint(Ready);
                        Values[V] = Size;
                        for (size_t Scan = KIdx + 1; Scan <= EndIdx; ++Scan)
                        {
                            auto Sid = Block.Code[Scan];
                            CurrentNode = Sid;
                            Values[Sid] = Emit(F.Nodes[Sid]);
                        }
                        B.CreateBr(DoneAppend);
                        B.SetInsertPoint(SlowGrow);
                        CurrentNode = V;
                        const auto& AppendN = F.Nodes[AppendId];
                        std::array<ValueId, 2> WArgs{N.Inputs[0], AppendN.Inputs.back()};
                        WorkerOperationWithState(N, N.State, WArgs);
                        B.CreateBr(DoneAppend);
                        B.SetInsertPoint(DoneAppend);
                        KIdx = EndIdx;
                        continue;
                    }
                }
                if (N.Op == K::GuardShape && InstructionOf(F, N).Code == Op::GetField && UseCount[V] == 1 &&
                    KIdx + 1 < Block.Code.size())
                {
                    auto NextV = Block.Code[KIdx + 1];
                    const auto& LoadN = F.Nodes[NextV];
                    if (LoadN.Op == K::LoadDynField && LoadN.Guarded && LoadN.Inputs[0] == V && LoadN.Pc == N.Pc &&
                        LoadN.Function == N.Function)
                    {
                        auto P = B.getPtrTy();
                        auto U64 = B.getInt64Ty();
                        auto Self = Box(N.Inputs[0]);
                        auto CheckShape = NewBlock("getfield.shape"), WarmBlock = NewBlock("getfield.warm"),
                             FastGet = NewBlock("getfield.fast"), SlowGet = NewBlock("getfield.slow"),
                             DoneGet = NewBlock("getfield.done");
                        B.CreateCondBr(Tagged(Self, VmValue::ScriptTag), CheckShape, SlowGet,
                                       llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                        B.SetInsertPoint(CheckShape);
                        auto Shape = At(Cache(N), offsetof(ShapeSite, Shape), P);
                        auto Match =
                            B.CreateAnd(B.CreateIsNotNull(Shape), B.CreateICmpEQ(Shape, Field(Self, Layout::Shape, P)));
                        B.CreateCondBr(Match, FastGet, WarmBlock,
                                       llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                        B.SetInsertPoint(WarmBlock);
                        auto Ok = CallWarmShape(N, Self);
                        B.CreateCondBr(B.CreateIsNotNull(Ok), FastGet, SlowGet,
                                       llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                        B.SetInsertPoint(FastGet);
                        Values[V] = Self;
                        CurrentNode = NextV;
                        auto FastVal = Emit(LoadN);
                        auto FastFrom = B.GetInsertBlock();
                        B.CreateBr(DoneGet);
                        B.SetInsertPoint(SlowGet);
                        CurrentNode = NextV;
                        auto Parent = PushStateRoots(N.State);
                        SetEncodedInst(InstructionOf(F, LoadN));
                        auto SlowBits = Helper(offsetof(FeatherRuntimeAbi, GetMemberSlow), U64,
                                               {Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), Self});
                        PopRoots(Parent);
                        CheckNativeResult(N, SlowBits);
                        llvm::Value* SlowVal = SlowBits;
                        if (LoadN.Type == Repr::F64)
                        {
                            Continue(B.CreateICmpULT(SlowBits, B.getInt64(VmValue::NullTag)), ExitBlock(N.State));
                            SlowVal = B.CreateBitCast(SlowBits, B.getDoubleTy());
                        }
                        auto SlowFrom = B.GetInsertBlock();
                        B.CreateBr(DoneGet);
                        B.SetInsertPoint(DoneGet);
                        auto Phi = B.CreatePHI(Type(LoadN.Type), 2, "getfield.res");
                        Phi->addIncoming(FastVal, FastFrom);
                        Phi->addIncoming(SlowVal, SlowFrom);
                        Values[NextV] = Phi;
                        ++KIdx;
                        continue;
                    }
                }
                if (N.Op == K::GuardShape &&
                    (InstructionOf(F, N).Code == Op::GetIndex || InstructionOf(F, N).Code == Op::GetIndexOffset ||
                     InstructionOf(F, N).Code == Op::SetIndex) &&
                    KIdx + 1 < Block.Code.size())
                {
                    const auto IdxOp = InstructionOf(F, N).Code;
                    size_t EndIdx = KIdx;
                    unsigned LocalUses = 0;
                    ValueId KeyId = NoId;
                    ValueId ValId = NoId;
                    ValueId ResultId = NoId;
                    bool ValidSeq = true;
                    for (size_t Scan = KIdx + 1; Scan < Block.Code.size(); ++Scan)
                    {
                        const auto Sid = Block.Code[Scan];
                        const auto& SNode = F.Nodes[Sid];
                        if (SNode.Pc != N.Pc || SNode.Function != N.Function)
                            break;
                        for (auto In : SNode.Inputs)
                            if (In == V)
                                ++LocalUses;
                        if (KeyId == NoId && (SNode.Op == K::GuardNumber || SNode.Op == K::Unbox))
                            KeyId = SNode.Inputs[0];
                        if (SNode.Op == K::LoadArrayElem)
                            ResultId = Sid;
                        else if (SNode.Op == K::Box && ResultId != NoId && SNode.Inputs[0] == ResultId)
                            ResultId = Sid;
                        else if (SNode.Op == K::CheckStore && IdxOp == Op::SetIndex)
                            ValId = SNode.Inputs[1];
                        else if (SNode.Op == K::StoreArrayElem && IdxOp == Op::SetIndex)
                        {
                            if (ValId == NoId)
                                ValId = SNode.Inputs[3];
                        }
                        else if (SNode.Op != K::GuardNumber && SNode.Op != K::Unbox && SNode.Op != K::ByteToF64 &&
                                 SNode.Op != K::Constant && SNode.Op != K::F64Bin && SNode.Op != K::F64ToI64Checked &&
                                 SNode.Op != K::LoadArrayLen && SNode.Op != K::GuardBounds &&
                                 SNode.Op != K::LoadArrayData && SNode.Op != K::WriteBarrier)
                        {
                            ValidSeq = false;
                            break;
                        }
                        EndIdx = Scan;
                    }
                    bool CanFuse = ValidSeq && LocalUses == UseCount[V] && KeyId != NoId &&
                                   (IdxOp == Op::SetIndex ? (ValId != NoId) : (ResultId != NoId));
                    if (CanFuse)
                    {
                        // Confirm no intermediate node in (KIdx..EndIdx] besides ResultId escapes the sequence.
                        for (size_t Scan = KIdx + 1; Scan <= EndIdx && CanFuse; ++Scan)
                        {
                            auto Sid = Block.Code[Scan];
                            if (Sid == ResultId)
                                continue;
                            unsigned Internal = 0;
                            for (size_t Check = Scan + 1; Check <= EndIdx; ++Check)
                                for (auto In : F.Nodes[Block.Code[Check]].Inputs)
                                    if (In == Sid)
                                        ++Internal;
                            if (Internal != UseCount[Sid])
                                CanFuse = false;
                        }
                    }
                    if (CanFuse)
                    {
                        auto U64 = B.getInt64Ty();
                        auto Self = Box(N.Inputs[0]);
                        auto CheckArr = NewBlock("idx.arr"), FastIdx = NewBlock("idx.fast"),
                             SlowIdx = NewBlock("idx.slow"), DoneIdx = NewBlock("idx.done");
                        B.CreateCondBr(Tagged(Self, VmValue::ScriptTag), CheckArr, SlowIdx,
                                       llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                        B.SetInsertPoint(CheckArr);
                        B.CreateCondBr(IsArray(Self), FastIdx, SlowIdx,
                                       llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                        B.SetInsertPoint(FastIdx);
                        Values[V] = Self;
                        ActiveIndexSlow = SlowIdx;
                        for (size_t Scan = KIdx + 1; Scan <= EndIdx; ++Scan)
                        {
                            auto Sid = Block.Code[Scan];
                            CurrentNode = Sid;
                            Values[Sid] = Emit(F.Nodes[Sid]);
                        }
                        ActiveIndexSlow = nullptr;
                        auto FastFrom = B.GetInsertBlock();
                        B.CreateBr(DoneIdx);
                        B.SetInsertPoint(SlowIdx);
                        CurrentNode = ResultId != NoId ? ResultId : Block.Code[EndIdx];
                        llvm::Value* SlowVal = nullptr;
                        if (IdxOp == Op::SetIndex)
                        {
                            std::array<ValueId, 3> WArgs{ValId, N.Inputs[0], KeyId};
                            SlowVal = WorkerOperationWithState(N, N.State, WArgs);
                        }
                        else
                        {
                            std::array<ValueId, 2> WArgs{N.Inputs[0], KeyId};
                            SlowVal = WorkerOperationWithState(N, N.State, WArgs);
                        }
                        auto SlowFrom = B.GetInsertBlock();
                        B.CreateBr(DoneIdx);
                        B.SetInsertPoint(DoneIdx);
                        if (ResultId != NoId)
                        {
                            auto Phi = B.CreatePHI(U64, 2, "idx.res");
                            Phi->addIncoming(Values[ResultId], FastFrom);
                            Phi->addIncoming(SlowVal, SlowFrom);
                            Values[ResultId] = Phi;
                        }
                        KIdx = EndIdx;
                        continue;
                    }
                }
                if (N.Op == K::GuardShape && InstructionOf(F, N).Code == Op::SetField && KIdx + 1 < Block.Code.size())
                {
                    size_t EndIdx = KIdx;
                    unsigned LocalUses = 0;
                    ValueId StoreId = NoId;
                    ValueId CheckId = NoId;
                    for (size_t Scan = KIdx + 1; Scan < Block.Code.size(); ++Scan)
                    {
                        const auto& SNode = F.Nodes[Block.Code[Scan]];
                        if (SNode.Pc != N.Pc || SNode.Function != N.Function)
                            break;
                        if (SNode.Op != K::CheckStore && SNode.Op != K::StoreDynField && SNode.Op != K::WriteBarrier)
                            break;
                        for (auto In : SNode.Inputs)
                            if (In == V)
                                ++LocalUses;
                        if (SNode.Op == K::CheckStore)
                            CheckId = Block.Code[Scan];
                        if (SNode.Op == K::StoreDynField)
                            StoreId = Block.Code[Scan];
                        EndIdx = Scan;
                    }
                    if (StoreId != NoId && LocalUses == UseCount[V])
                    {
                        auto P = B.getPtrTy();
                        auto U64 = B.getInt64Ty();
                        auto Self = Box(N.Inputs[0]);
                        auto CheckShape = NewBlock("setfield.shape"), WarmBlock = NewBlock("setfield.warm"),
                             FastSet = NewBlock("setfield.fast"), SlowSet = NewBlock("setfield.slow"),
                             DoneSet = NewBlock("setfield.done");
                        B.CreateCondBr(Tagged(Self, VmValue::ScriptTag), CheckShape, SlowSet,
                                       llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                        B.SetInsertPoint(CheckShape);
                        auto Shape = At(Cache(N), offsetof(ShapeSite, Shape), P);
                        auto Match =
                            B.CreateAnd(B.CreateIsNotNull(Shape), B.CreateICmpEQ(Shape, Field(Self, Layout::Shape, P)));
                        B.CreateCondBr(Match, FastSet, WarmBlock,
                                       llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                        B.SetInsertPoint(WarmBlock);
                        SetEncodedInst(InstructionOf(F, N));
                        auto Ok = Helper(offsetof(FeatherRuntimeAbi, WarmShapeCache), B.getInt32Ty(),
                                         {Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), Self});
                        B.CreateCondBr(B.CreateIsNotNull(Ok), FastSet, SlowSet,
                                       llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                        B.SetInsertPoint(FastSet);
                        Values[V] = Self;
                        llvm::Value* FastStoreVal = nullptr;
                        for (size_t Scan = KIdx + 1; Scan <= EndIdx; ++Scan)
                        {
                            auto Sid = Block.Code[Scan];
                            CurrentNode = Sid;
                            Values[Sid] = Emit(F.Nodes[Sid]);
                            if (Sid == StoreId)
                                FastStoreVal = Values[Sid];
                        }
                        auto FastFrom = B.GetInsertBlock();
                        B.CreateBr(DoneSet);
                        B.SetInsertPoint(SlowSet);
                        CurrentNode = CheckId != NoId ? CheckId : V;
                        const auto& StoreN = F.Nodes[StoreId];
                        std::array<ValueId, 2> WArgs{N.Inputs[0], StoreN.Inputs[1]};
                        auto SlowStoreVal = WorkerOperationWithState(N, N.State, WArgs);
                        auto SlowFrom = B.GetInsertBlock();
                        B.CreateBr(DoneSet);
                        B.SetInsertPoint(DoneSet);
                        if (StoreN.Type != Repr::Void)
                        {
                            auto Phi = B.CreatePHI(U64, 2, "setfield.res");
                            Phi->addIncoming(FastStoreVal, FastFrom);
                            Phi->addIncoming(SlowStoreVal, SlowFrom);
                            Values[StoreId] = Phi;
                        }
                        KIdx = EndIdx;
                        continue;
                    }
                }
                if (N.Op == K::GuardCallable && KIdx + 1 < Block.Code.size())
                {
                    auto NextV = Block.Code[KIdx + 1];
                    const auto& CallN = F.Nodes[NextV];
                    const auto& CallI = InstructionOf(F, CallN);
                    if (CallN.Op == K::CallDirect && CallN.Guarded && CallN.Pc == N.Pc &&
                        CallN.Function == N.Function && !(CallI.Flags & Instruction::Tail))
                    {
                        CurrentNode = NextV;
                        auto P = B.getPtrTy();
                        auto U64 = B.getInt64Ty();
                        auto L = Box(N.Inputs[0]);
                        auto Expected = Load(Cell(Arg(5), N.Target), U64, ImmutableTag);
                        auto HitBlock = NewBlock("guardcall.hit"), MissBlock = NewBlock("guardcall.miss"),
                             DoneBlock = NewBlock("guardcall.done");
                        if (CallI.Code == Op::CallVirtual)
                        {
                            auto ScriptCheck = NewBlock("guardcall.script");
                            B.CreateCondBr(Tagged(L, VmValue::ScriptTag), ScriptCheck, MissBlock,
                                           llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                            B.SetInsertPoint(ScriptCheck);
                            auto Shape = Field(L, Layout::Shape, P);
                            auto HaveShape = NewBlock("guardcall.shape");
                            B.CreateCondBr(B.CreateIsNotNull(Shape), HaveShape, MissBlock,
                                           llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                            B.SetInsertPoint(HaveShape);
                            const auto& Ref = F.Owner->MethodRefs[CallI.BC.B];
                            if (!F.Owner->Classes[Ref.Owner].Interface)
                            {
                                // 单继承类虚调用：直接 O(1) 读冻结 VTable[Slot] 并比对 Expected，跳过 PIC 与 LookupVirtual。
                                const auto Slot = F.Owner->MethodSlot(CallI.BC.B);
                                auto VTable = Load(Addr(Shape, Layout::ShapeVTable), P, ImmutableTag);
                                auto HasVt = NewBlock("guardcall.vt");
                                B.CreateCondBr(B.CreateIsNotNull(VTable), HasVt, MissBlock,
                                               llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                                B.SetInsertPoint(HasVt);
                                auto VTableSize = Load(Addr(Shape, Layout::ShapeVTableSize), B.getInt32Ty(), ImmutableTag);
                                auto InRange = NewBlock("guardcall.vtrange");
                                B.CreateCondBr(B.CreateICmpULT(B.getInt32(Slot), VTableSize), InRange, MissBlock,
                                               llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                                B.SetInsertPoint(InRange);
                                auto Actual = Load(Addr(VTable, Slot * sizeof(VmValue)), U64, ImmutableTag);
                                B.CreateCondBr(B.CreateICmpEQ(Actual, Expected), HitBlock, MissBlock,
                                               llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                            }
                            else
                            {
                                auto Cache = Addr(At(Sites(N.Function), offsetof(SiteView, Methods), P),
                                                  N.Pc * sizeof(MethodSite));
                                auto Key = Load(Addr(Shape, Layout::MethodKey), P, ImmutableTag);
                                auto Hit0 = B.CreateAnd(
                                    B.CreateICmpEQ(Key, At(Cache, offsetof(MethodEntry, Receiver), P)),
                                    B.CreateICmpEQ(Expected, At(Cache, offsetof(MethodEntry, Target), U64)));
                                auto SlowPic = NewBlock("guardcall.pic"), Lookup = NewBlock("guardcall.lookup");
                                B.CreateCondBr(Hit0, HitBlock, SlowPic,
                                               llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                                B.SetInsertPoint(SlowPic);
                                llvm::Value* Hit = B.getFalse();
                                for (unsigned EIdx = 1; EIdx < PicEntries; ++EIdx)
                                {
                                    auto E = Addr(Cache, EIdx * sizeof(MethodEntry));
                                    Hit = B.CreateOr(
                                        Hit,
                                        B.CreateAnd(B.CreateICmpEQ(Key, At(E, offsetof(MethodEntry, Receiver), P)),
                                                    B.CreateICmpEQ(Expected, At(E, offsetof(MethodEntry, Target), U64))));
                                }
                                B.CreateCondBr(Hit, HitBlock, Lookup);
                                B.SetInsertPoint(Lookup);
                                auto LookedUp = Helper(offsetof(FeatherRuntimeAbi, LookupVirtual), U64,
                                                       {Arg(4), B.getInt32(N.Function), B.getInt32(N.Pc), L});
                                B.CreateCondBr(B.CreateICmpEQ(LookedUp, Expected), HitBlock, MissBlock);
                            }
                        }
                        else
                        {
                            auto Match = B.CreateICmpEQ(L, Expected);
                            if (CallI.Code == Op::CallMethod)
                                Match = B.CreateAnd(Match, Tagged(Box(N.Inputs[1]), VmValue::ScriptTag));
                            B.CreateCondBr(Match, HitBlock, MissBlock,
                                           llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));
                        }
                        B.SetInsertPoint(HitBlock);
                        auto DirectRes = Direct(CallN);
                        auto HitFrom = B.GetInsertBlock();
                        B.CreateBr(DoneBlock);
                        B.SetInsertPoint(MissBlock);
                        auto MissRes = CallI.Code == Op::CallVirtual ? Virtual(CallN)
                                                                     : DynamicCall(CallN, CallI.Code == Op::CallMethod);
                        auto MissFrom = B.GetInsertBlock();
                        B.CreateBr(DoneBlock);
                        B.SetInsertPoint(DoneBlock);
                        auto Phi = B.CreatePHI(U64, 2, "guardcall.res");
                        Phi->addIncoming(DirectRes, HitFrom);
                        Phi->addIncoming(MissRes, MissFrom);
                        Values[NextV] = Phi;
                        auto NeedPostCallPoll = [&](const IrNode& CallNode) -> bool
                        {
                            if (CallNode.Committed == NoId)
                                return false;
                            if (CallNode.Op == K::CallDirect)
                                return ModuleMayCollect[CallNode.Target];
                            if (CallNode.Op == K::CallVirtual)
                            {
                                const auto& Ref = F.Owner->MethodRefs[InstructionOf(F, CallNode).BC.B];
                                auto Targets = PredictMethodTargets(*F.Owner, Ref.Owner, Ref.Name, PicEntries);
                                if (Targets.empty())
                                    return true;
                                return std::ranges::any_of(Targets, [&](unsigned T) { return ModuleMayCollect[T]; });
                            }
                            return true;
                        };
                        if (NeedPostCallPoll(CallN))
                            EmitPoll(CallN.Committed);
                        ++KIdx;
                        continue;
                    }
                }
                Values[V] = Emit(N);
                if (N.Committed != NoId)
                {
                    bool PollAfter = true;
                    if (N.Op == K::CallDirect)
                        PollAfter = ModuleMayCollect[N.Target];
                    else if (N.Op == K::CallVirtual)
                    {
                        const auto& Ref = F.Owner->MethodRefs[InstructionOf(F, N).BC.B];
                        auto Targets = PredictMethodTargets(*F.Owner, Ref.Owner, Ref.Name, PicEntries);
                        if (!Targets.empty())
                            PollAfter = std::ranges::any_of(Targets, [&](unsigned T) { return ModuleMayCollect[T]; });
                    }
                    if (PollAfter)
                        EmitPoll(N.Committed);
                }
            }
            CurrentNode = NoId;
            auto& T = Block.End;
            Tails[J] = B.GetInsertBlock();
            switch (T.Kind)
            {
            case Exit::Jump:
                B.CreateBr(Blocks[T.Edges[0].To]);
                break;
            case Exit::CondBranch:
                B.CreateCondBr(Values[T.Input], Blocks[T.Edges[1].To], Blocks[T.Edges[0].To]);
                break;
            case Exit::Return:
            {
                const auto& S = F.States[T.State];
                auto Bits = Box(T.Input);
                // Other non-home registers die at a successful return. Collection
                // and a failing return contract still need the full fault state.
                if (Fast)
                {
                    EmitPoll(T.State);
                    Continue(ReturnFits(S.Function, T.Input, Bits, Entry.getReturnType()->isStructTy()),
                             ExitBlock(T.State));
                    ReturnDirect(Bits);
                    break;
                }
                Continue(ReturnFits(S.Function, T.Input, Bits, false), ExitBlock(T.State));
                Store(Bits, Addr(Arg(4), offsetof(FeatherNativeActivation, ReturnValue)), RuntimeTag);
                B.CreateRet(B.getInt32(FEATHER_NATIVE_RETURN_EXIT));
                break;
            }
            case Exit::Throw:
            {
                const auto& S = F.States[T.State];
                Helper(offsetof(FeatherRuntimeAbi, PrepareThrow), B.getInt64Ty(),
                       {Arg(4), B.getInt32(S.Function), B.getInt32(S.Pc), Box(T.Input)});
                DispatchNativeError(J, NoId);
                break;
            }
            default:
                ExitState(T.State);
                break;
            }
        }
        for (unsigned J : Order)
            for (auto& E : F.Blocks[J].End.Edges)
                for (unsigned I = 0; I < E.Args.size(); ++I)
                    llvm::cast<llvm::PHINode>(Values[F.Blocks[E.To].Params[I]])
                        ->addIncoming(Values[E.Args[I]], Tails[J]);
        if (HeapBuffer)
        {
            auto Done = NewBlock("release");
            B.SetInsertPoint(Done);
            auto Result = B.CreatePHI(Entry.getReturnType(), 0);
            Helper(offsetof(FeatherRuntimeAbi, StateBuffer), B.getPtrTy(), {Arg(4), Scratch, B.getInt32(0)});
            B.CreateRet(Result);
            for (auto& Block : Entry)
            {
                auto Ret = llvm::dyn_cast<llvm::ReturnInst>(Block.getTerminator());
                if (!Ret || &Block == Done)
                    continue;
                Result->addIncoming(Ret->getReturnValue(), &Block);
                B.SetInsertPoint(Ret);
                B.CreateBr(Done);
                Ret->eraseFromParent();
            }
        }
    }
};

C* Data(llvm::Module& M, C* Init)
{
    auto G = new llvm::GlobalVariable(M, Init->getType(), true, Internal, Init);
    G->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    return G;
}

C* Array(llvm::Module& M, llvm::Type* Element, const std::vector<C*>& Values)
{
    return Data(M, llvm::ConstantArray::get(llvm::ArrayType::get(Element, Values.size()), Values));
}

using Graphs = std::vector<std::optional<FunctionIR>>;

// 模块级传递性 GC 摘要分析：计算每个直调 worker 在其静态调用图下是否可能触发 GC，用于决定是否省略根发布与轮询
std::vector<bool> CollectionSummary(const Graphs& Functions, const std::vector<llvm::Function*>& Workers)
{
    std::vector<bool> Collects(Functions.size());
    std::vector<std::vector<unsigned>> Callers(Functions.size());
    std::vector<unsigned> Pending;
    for (unsigned I = 0; I < Functions.size(); ++I)
    {
        if (!Workers[I])
            continue;
        // Polls may service GC in place only when this transitive summary
        // guarantees every caller published its roots before entering.
        Collects[I] = MayCollectOnDirectPath(*Functions[I]);
        for (const auto& N : Functions[I]->Nodes)
        {
            if (N.Op != K::CallDirect)
                continue;
            if (N.Target < Workers.size() && Workers[N.Target])
                Callers[N.Target].push_back(I);
            else
                Collects[I] = true;
        }
        if (Collects[I])
            Pending.push_back(I);
    }
    while (!Pending.empty())
    {
        auto Callee = Pending.back();
        Pending.pop_back();
        for (auto Caller : Callers[Callee])
        {
            if (Collects[Caller])
                continue;
            Collects[Caller] = true;
            Pending.push_back(Caller);
        }
    }
    return Collects;
}

// 为支持直调的函数声明 FastCC 类型化 worker（标量参数/返回值免装箱，返回 {Value, i1} 以编码反优化状态；
// 无闭包且无开放类型环境的函数省略尾随 Callable 指针以减少寄存器与栈槽占用）。
llvm::Function* CreateWorker(llvm::Module& M, IR& B, const FunctionPrototype& Body, bool HasEnv, const std::string& Name)
{
    std::vector<llvm::Type*> Args{B.getPtrTy(), B.getInt32Ty()};
    for (unsigned J = 0; J < Body.ParameterCount; ++J)
        Args.push_back(WorkerType(B, Body.ParameterTypes[J]));
    if (HasEnv)
        Args.push_back(B.getPtrTy());
    auto Result = WorkerType(B, Body.ReturnType);
    if (Result != B.getInt64Ty())
        Result = llvm::StructType::get(Result, B.getInt1Ty());
    auto Worker = llvm::Function::Create(llvm::FunctionType::get(Result, Args, false), Internal, Name + ".direct", M);
    Worker->setCallingConv(llvm::CallingConv::Fast);
    ContextAttributes(*Worker, sizeof(FeatherDirectContext));
    return Worker;
}

// 两种适配器均接收装箱参数：Callable 供动态调用点在进入类型化 worker 前校验契约；Callback 供已完成校验的 FFI
// 回调绑定使用。
enum class AdapterKind
{
    Callable,
    Callback
};

llvm::Function* BoxedAdapter(llvm::Function& Worker, IR& B, const Module& Owner, unsigned Function, AdapterKind Kind,
                             const std::string& Name)
{
    auto& Body = *Owner.Constants[Function].Function;
    const bool Callable = Kind == AdapterKind::Callable;
    auto U64 = B.getInt64Ty();
    std::vector<llvm::Type*> Types{B.getPtrTy(), B.getInt32Ty()};
    if (Callable)
        Types.insert(Types.end(), {B.getPtrTy(), B.getInt32Ty()});
    const unsigned First = unsigned(Types.size());
    Types.resize(First + Body.ParameterCount, U64);
    auto Adapter = llvm::Function::Create(llvm::FunctionType::get(U64, Types, false), Internal,
                                          Name + (Callable ? ".callable" : ".callback"), Worker.getParent());
    if (Callable)
        Adapter->setCallingConv(llvm::CallingConv::Fast);
    ContextAttributes(*Adapter, sizeof(FeatherDirectContext));
    B.SetInsertPoint(Block::Create(B.getContext(), "entry", Adapter));
    std::vector<V*> Args{Adapter->getArg(0), Adapter->getArg(1)};
    if (Callable && Body.NeedsParameterCheck())
    {
        auto Miss = Block::Create(B.getContext(), "contract.miss", Adapter);
        auto Ready = Block::Create(B.getContext(), "ready", Adapter);
        auto Signature = EntrySignature(Owner, Body);
        auto Check = Block::Create(B.getContext(), "check", Adapter);
        V* Proven = B.CreateICmpEQ(Adapter->getArg(3), B.getInt32(BoundArguments));
        if (Signature)
            Proven = B.CreateOr(Proven, B.CreateICmpEQ(Adapter->getArg(3), B.getInt32(*Signature)));
        B.CreateCondBr(Proven, Ready, Check);
        B.SetInsertPoint(Check);
        for (unsigned J = 0; J < Body.ParameterCount; ++J)
        {
            auto Next = Block::Create(B.getContext(), "checked", Adapter);
            B.CreateCondBr(ParameterFits(B, Args[0], Owner, Function, J, Adapter->getArg(First + J),
                                         Adapter->getArg(First), Adapter->getArg(2)),
                           Next, Miss);
            B.SetInsertPoint(Next);
        }
        B.CreateBr(Ready);
        B.SetInsertPoint(Miss);
        B.CreateRet(B.getInt64(ArgumentMiss));
        B.SetInsertPoint(Ready);
    }
    for (unsigned J = 0; J < Body.ParameterCount; ++J)
        Args.push_back(UnboxScalar(B, Adapter->getArg(First + J), Worker.getArg(2 + J)->getType()));
    // Replayable callbacks have no closure and cannot execute environment-sensitive operations.
    if (Worker.arg_size() == 3u + Body.ParameterCount)
        Args.push_back(Callable ? static_cast<V*>(Adapter->getArg(2)) : llvm::ConstantPointerNull::get(B.getPtrTy()));
    auto Call = B.CreateCall(&Worker, Args);
    Call->setCallingConv(llvm::CallingConv::Fast);
    Call->setIsNoInline();
    B.CreateRet(Call->getType()->isStructTy()
                    ? B.CreateSelect(B.CreateExtractValue(Call, 1), ScalarBits(B, B.CreateExtractValue(Call, 0)),
                                     B.getInt64(UINT64_MAX))
                    : Call);
    return Adapter;
}

struct EntryReturnSite
{
    uint32_t Pc = UINT32_MAX;
    uint32_t Register = 0;
    bool HasValue = false;
};

EntryReturnSite FindEntryReturnSite(const FunctionPrototype& Body)
{
    EntryReturnSite Fallback;
    for (uint32_t Pc = 0; Pc < Body.Code.size(); ++Pc)
    {
        const auto& I = Body.Code[Pc];
        if (I.Code == Op::Return)
            return {Pc, I.A, true};
        if (I.Code == Op::ReturnNull && Fallback.Pc == UINT32_MAX)
            Fallback = {Pc, 0, false};
    }
    return Fallback;
}

bool NeedsDirectEnvironment(const FunctionIR& F)
{
    for (const auto& N : F.Nodes)
    {
        if (N.State == NoId || F.States[N.State].Caller != NoId)
            continue;
        if ((N.Op == K::GuardType || N.Op == K::IsType) && !F.Owner->IsClosedType(static_cast<TypeId>(N.Key)))
            return true;
        if (N.Op == K::NewArray && !F.Owner->IsClosedType(InstructionOf(F, N).Bx))
            return true;
        if (N.Op == K::NewInstance && InstructionOf(F, N).Code != Op::NewInstance &&
            !F.Owner->IsClosedType(InstructionOf(F, N).Bx))
            return true;
        if (N.Op == K::RuntimeOp && InstructionOf(F, N).Code == Op::BindFactory &&
            !F.Owner->IsClosedType(InstructionOf(F, N).Bx))
            return true;
        if (N.Op == K::CallDirect && CanReuseTailFrame(F, N))
            return true;
    }
    return false;
}

// 发射常规入口到类型化 worker 的轻量桥接函数，避免为同一函数重复生成两份完整的函数体 IR
void EmitDirectEntryBridge(llvm::Function& Fresh, llvm::Function& Worker, IR& B, const FunctionPrototype& Body,
                           EntryReturnSite Site)
{
    auto P = B.getPtrTy();
    auto U32 = B.getInt32Ty();
    auto U64 = B.getInt64Ty();
    auto EntryBlock = Block::Create(B.getContext(), "entry", &Fresh);
    auto Run = Block::Create(B.getContext(), "direct.entry", &Fresh);
    auto Reject = Block::Create(B.getContext(), "direct.reject", &Fresh);
    auto Done = Block::Create(B.getContext(), "direct.done", &Fresh);
    auto Cold = Block::Create(B.getContext(), "direct.cold", &Fresh);

    B.SetInsertPoint(EntryBlock);
    auto DirectContext = B.CreateAlloca(U64, B.getInt32(sizeof(FeatherDirectContext) / 8));
    B.CreateCondBr(B.CreateIsNull(Fresh.getArg(6)), Run, Reject);

    B.SetInsertPoint(Reject);
    B.CreateRet(Fresh.getArg(6));

    B.SetInsertPoint(Run);
    auto AtPtr = [&](V* Base, size_t Offset)
    {
        return B.CreateGEP(B.getInt8Ty(), Base, B.getInt64(Offset));
    };
    auto FunctionsPtr = B.CreateLoad(P, AtPtr(Fresh.getArg(1), offsetof(SiteView, Functions)));
    B.CreateStore(Fresh.getArg(0), AtPtr(DirectContext, offsetof(FeatherDirectContext, Abi)));
    B.CreateStore(FunctionsPtr, AtPtr(DirectContext, offsetof(FeatherDirectContext, Functions)));
    B.CreateStore(Fresh.getArg(3), AtPtr(DirectContext, offsetof(FeatherDirectContext, CollectFlag)));
    B.CreateStore(Fresh.getArg(4), AtPtr(DirectContext, offsetof(FeatherDirectContext, Activation)));
    B.CreateStore(Fresh.getArg(5), AtPtr(DirectContext, offsetof(FeatherDirectContext, Constants)));

    auto Depth = B.CreateLoad(U32, AtPtr(Fresh.getArg(4), offsetof(FeatherNativeActivation, DepthBudget)));
    std::vector<V*> Args{DirectContext, Depth};
    Args.reserve(3 + Body.ParameterCount);
    for (unsigned J = 0; J < Body.ParameterCount; ++J)
    {
        auto Raw = B.CreateLoad(U64, B.CreateGEP(U64, Fresh.getArg(2), B.getInt64(J)));
        Args.push_back(UnboxScalar(B, Raw, Worker.getArg(2 + J)->getType()));
    }
    if (Worker.arg_size() == 3u + Body.ParameterCount)
        Args.push_back(llvm::ConstantPointerNull::get(P));

    auto Call = B.CreateCall(&Worker, Args);
    Call->setCallingConv(llvm::CallingConv::Fast);
    Call->setIsNoInline();
    V* Ok = nullptr;
    V* Bits = nullptr;
    if (Call->getType()->isStructTy())
    {
        Ok = B.CreateExtractValue(Call, 1);
        Bits = ScalarBits(B, B.CreateExtractValue(Call, 0));
    }
    else
    {
        Ok = B.CreateICmpNE(Call, B.getInt64(UINT64_MAX));
        Bits = Call;
    }
    B.CreateCondBr(Ok, Done, Cold, llvm::MDBuilder(B.getContext()).createBranchWeights(1024, 1));

    B.SetInsertPoint(Done);
    B.CreateStore(Site.HasValue ? Bits : B.getInt64(VmValue::NullTag),
                  AtPtr(Fresh.getArg(4), offsetof(FeatherNativeActivation, ReturnValue)));
    B.CreateRet(B.getInt32(FEATHER_NATIVE_RETURN_EXIT));

    B.SetInsertPoint(Cold);
    auto Pending = B.CreateLoad(U64, AtPtr(Fresh.getArg(4), offsetof(FeatherNativeActivation, PendingError)));
    auto ErrorOut = Block::Create(B.getContext(), "direct.error", &Fresh);
    auto ResumeOut = Block::Create(B.getContext(), "direct.resume", &Fresh);
    B.CreateCondBr(B.CreateICmpNE(Pending, B.getInt64(0)), ErrorOut, ResumeOut);
    B.SetInsertPoint(ErrorOut);
    B.CreateRet(B.getInt32(FEATHER_NATIVE_ERROR_EXIT));
    B.SetInsertPoint(ResumeOut);
    auto ResumeFn = B.CreateLoad(P, AtPtr(Fresh.getArg(0), offsetof(FeatherRuntimeAbi, ResumeDirect)));
    auto ResumeCall = B.CreateCall(llvm::FunctionType::get(U32, {P, U32}, false), ResumeFn,
                                   {Fresh.getArg(4), B.getInt32(FEATHER_NATIVE_TRANSFER)});
    ResumeCall->addFnAttr(llvm::Attribute::Cold);
    B.CreateRet(ResumeCall);
}

uint8_t ComputeSiteMask(std::span<const Instruction> Code)
{
    uint8_t Mask = 0;
    for (const auto& I : Code)
    {
        switch (I.Code)
        {
        case Op::GetGlobal:
        case Op::SetGlobal:
        case Op::CallGlobal:
        case Op::BindImport:
            Mask |= FunctionPrototype::SiteGlobal;
            break;
        case Op::StoreSlot:
            if (!(I.Flags & Instruction::Proven))
                Mask |= FunctionPrototype::SiteShape;
            break;
        case Op::GetField:
        case Op::SetField:
            Mask |= FunctionPrototype::SiteShape;
            break;
        case Op::ResolveMethod:
        case Op::CallVirtual:
            Mask |= FunctionPrototype::SiteMethod;
            break;
        case Op::NewInstance:
            Mask |= FunctionPrototype::SiteAlloc;
            break;
        case Op::ResolveNative:
            Mask |= FunctionPrototype::SiteExport;
            break;
        case Op::CallForeign:
            Mask |= FunctionPrototype::SiteForeign;
            break;
        default:
            break;
        }
    }
    return Mask;
}

std::vector<ExportBindingInfo> CollectExportBindings(const Module& Owner, const FunctionPrototype& Body)
{
    std::vector<ExportBindingInfo> Result;
    std::vector<uint32_t> AliasConst(Body.MaxRegisters, UINT32_MAX);
    const auto& Code = Body.Code;
    for (unsigned Pc = 0; Pc < Code.size(); ++Pc)
    {
        const auto& I = Code[Pc];
        const auto& D = Bytecode::Describe(I.Code);
        if (I.Code == Op::GetGlobal)
        {
            const auto& Name = Owner.Constants[I.Bx].Text;
            auto It = Owner.Bindings.find(Name);
            AliasConst[I.A] = (It != Owner.Bindings.end() && It->second.Kind == BindingKind::Import) ? I.Bx : UINT32_MAX;
            continue;
        }
        if (I.Code == Op::ResolveNative && AliasConst[I.BC.B] != UINT32_MAX)
        {
            uint32_t ScalarSig = UINT32_MAX;
            for (unsigned Next = Pc + 1; Next < Code.size(); ++Next)
            {
                const auto& N = Code[Next];
                if (N.Code == Op::CallScalar && N.A == I.A)
                {
                    ScalarSig = N.BC.B;
                    break;
                }
                if (Bytecode::Describe(N.Code).Control != Bytecode::Flow::Next)
                    break;
            }
            Result.push_back({Pc, AliasConst[I.BC.B], I.BC.C, ScalarSig});
        }
        if (D.Control != Bytecode::Flow::Next)
            std::ranges::fill(AliasConst, UINT32_MAX);
        else if (D.A == Bytecode::Role::Destination)
            AliasConst[I.A] = UINT32_MAX;
        else if (D.A == Bytecode::Role::PairDestination)
        {
            AliasConst[I.A] = UINT32_MAX;
            if (I.A + 1u < AliasConst.size())
                AliasConst[I.A + 1u] = UINT32_MAX;
        }
    }
    return Result;
}

// 为单个编译程序生成优化 SSA IR、发射各类入口与适配器，并构建 FeatherAotModule 常量描述符。
C* EmitModuleDescriptor(llvm::Module& M, llvm::StructType* Image, const CompiledProgram& Program,
                        std::string_view ModuleName, const ObjectTarget& Target, std::string_view DumpFunction,
                        bool KeepBytecode)
{
    if (Program.Program->BytecodeStripped)
        throw std::invalid_argument("cannot AOT-compile a bytecode-stripped module");
    IR B(M.getContext());
    auto P = B.getPtrTy();
    auto U32 = B.getInt32Ty();
    auto Entry = llvm::FunctionType::get(U32, {P, P, P, P, P, P, U32}, false);
    auto Binding = llvm::StructType::get(U32, U32, P, P, P, U32);
    auto Owner = Program.Program->FreezeModule();
    const auto Profile = PredictIrSites(*Owner);
    Graphs Functions(Owner->Constants.size());
    std::vector<llvm::Function*> Workers(Functions.size());
    // Stripped bytecode still retains its declaration and method names.
    std::vector<const std::string*> DiagnosticNames;
    if (!DumpFunction.empty())
    {
        DiagnosticNames.resize(Functions.size());
        auto Remember = [&](const auto& Declarations)
        {
            for (const auto& [Name, Id] : Declarations)
                DiagnosticNames.at(Id) = &Name;
        };
        for (const auto& Class : Owner->Classes)
        {
            Remember(Class.Methods);
            Remember(Class.StaticMethods);
        }
        Remember(Program.Functions);
    }
    auto Name = [&](unsigned N) -> const std::string&
    {
        const auto& Debug = Owner->Constants[N].Function->DebugName;
        return Debug.empty() && !DiagnosticNames.empty() && DiagnosticNames[N] ? *DiagnosticNames[N] : Debug;
    };
    auto Graph = [&](unsigned N, bool Resume)
    {
        auto& Body = *Owner->Constants[N].Function;
        try
        {
            auto F = BuildIr(Owner, N, Owner->Verification(Body), Profile, Resume, true);
            InlineOptions Inlining =
                N == Program.Initializer ? InlineOptions{0, 0, 0, 0, 0, 4, true}
                : Resume                 ? InlineOptions{64, 240, 64, 400, 1200, 4, true}
                                         : InlineOptions{128, 360, 128, 1000, 2400, 4, true};
            auto Stats = OptimizeIr(F, Profile, Inlining);
            if (!DumpFunction.empty() && (DumpFunction == "*" || DumpFunction == Name(N)))
                llvm::errs() << "Optimized Feather IR (" << (Resume ? "resume" : "entry") << " " << Name(N)
                             << ", hoisted loads=" << Stats.LoadsHoisted
                             << ", integer counters=" << Stats.IntegerCounters
                             << ", calls inlined=" << Stats.CallsInlined
                             << ", objects replaced=" << Stats.ObjectsReplaced << ")\n"
                             << FormatIr(F);
            return F;
        }
        catch (const std::exception& Error)
        {
            throw std::runtime_error(Body.DebugName + ": " + Error.what());
        }
    };
    for (unsigned N = 0; N < Functions.size(); ++N)
    {
        if (Owner->Constants[N].Type != Constant::Kind::Function)
            continue;
        Functions[N] = Graph(N, false);
        if (HasDirectEntry(*Owner, N))
        {
            const auto& Body = *Owner->Constants[N].Function;
            Workers[N] = CreateWorker(M, B, Body, Body.CaptureCount || NeedsDirectEnvironment(*Functions[N]), Name(N));
        }
    }
    const auto MayCollect = CollectionSummary(Functions, Workers);
    std::vector<C*> Table;
    for (unsigned N = 0; N < Functions.size(); ++N)
    {
        if (!Functions[N])
            continue;
        auto& Body = *Owner->Constants[N].Function;
        auto ActivationEntry = [&](const char* Suffix)
        {
            auto Fn = llvm::Function::Create(Entry, Internal, Name(N) + Suffix, M);
            ContextAttributes(*Fn, sizeof(FeatherRuntimeAbi));
            Fn->addParamAttr(0, llvm::Attribute::ReadOnly);
            return Fn;
        };
        auto Ssa = ActivationEntry(".ssa");
        auto Fresh = Ssa;
        const auto& Verified = Owner->Verification(Body);
        if (KeepBytecode && std::ranges::any_of(Verified.Blocks, [&](const auto& Block)
                                                { return Block.Begin && Block.Entry && Verified.NativeEntries[Block.Begin]; }))
        {
            Fresh = ActivationEntry(".entry");
            auto Resume = ActivationEntry(".resume");
            FunctionEmitter{Graph(N, true), *Resume, Workers, MayCollect, false, IR(M.getContext()), KeepBytecode}.Run();
            B.SetInsertPoint(Block::Create(M.getContext(), "dispatch", Ssa));
            auto Zero = Block::Create(M.getContext(), "start", Ssa),
                 Other = Block::Create(M.getContext(), "resume", Ssa);
            B.CreateCondBr(B.CreateIsNull(Ssa->getArg(6)), Zero, Other);
            std::vector<V*> Args;
            for (auto& A : Ssa->args())
                Args.push_back(&A);
            B.SetInsertPoint(Other);
            B.CreateRet(B.CreateCall(Resume, Args));
            B.SetInsertPoint(Zero);
            Args.back() = B.getInt32(0);
            B.CreateRet(B.CreateCall(Fresh, Args));
        }
        auto HasSiblingTailCall = [&](const FunctionPrototype& Proto)
        {
            for (const auto& Inst : Proto.Code)
            {
                if (!(Inst.Flags & Instruction::Tail))
                    continue;
                if (Inst.Code == Op::CallDirect && Inst.BC.B == N)
                    continue;
                if (Inst.Code == Op::Call || Inst.Code == Op::CallMethod || Inst.Code == Op::CallGlobal ||
                    Inst.Code == Op::CallVirtual || Inst.Code == Op::CallDirect)
                    return true;
            }
            return false;
        };
        const auto ReturnSite = Workers[N] && !Body.CaptureCount && !NeedsDirectEnvironment(*Functions[N]) &&
                                        !HasSiblingTailCall(Body)
                                    ? FindEntryReturnSite(Body)
                                    : EntryReturnSite{};
        if (ReturnSite.Pc != UINT32_MAX)
        {
            EmitDirectEntryBridge(*Fresh, *Workers[N], B, Body, ReturnSite);
        }
        else
        {
            FunctionEmitter{*Functions[N], *Fresh, Workers, MayCollect, false, IR(M.getContext()), KeepBytecode}.Run();
        }
        auto HasLoop = [](const FunctionIR& Ir)
        {
            for (BlockId BId = 0; BId < Ir.Blocks.size(); ++BId)
                for (const auto& E : Ir.Blocks[BId].End.Edges)
                    if (E.To <= BId)
                        return true;
            return false;
        };
        const bool LargeColdFlow = Body.Code.size() > 64 && !HasLoop(*Functions[N]);
        if (N == Program.Initializer)
        {
            Fresh->addFnAttr(llvm::Attribute::OptimizeForSize);
            Fresh->addFnAttr(llvm::Attribute::NoInline);
            Fresh->addFnAttr(llvm::Attribute::Cold);
        }
        else if (LargeColdFlow)
        {
            Fresh->addFnAttr(llvm::Attribute::NoInline);
            Fresh->addFnAttr(llvm::Attribute::OptimizeForSize);
        }
        C* Callback = llvm::ConstantPointerNull::get(P);
        C* Callable = llvm::ConstantPointerNull::get(P);
        if (Workers[N])
        {
            if (N == Program.Initializer)
            {
                Workers[N]->addFnAttr(llvm::Attribute::OptimizeForSize);
                Workers[N]->addFnAttr(llvm::Attribute::NoInline);
                Workers[N]->addFnAttr(llvm::Attribute::Cold);
            }
            else if (LargeColdFlow)
            {
                Workers[N]->addFnAttr(llvm::Attribute::NoInline);
                Workers[N]->addFnAttr(llvm::Attribute::OptimizeForSize);
            }
            FunctionEmitter{*Functions[N], *Workers[N], Workers, MayCollect, true, IR(M.getContext()), KeepBytecode}.Run();
            Callable = BoxedAdapter(*Workers[N], B, *Owner, N, AdapterKind::Callable, Name(N));
            if (!Body.CaptureCount && ReplayableCallback(*Functions[N]))
                Callback = BoxedAdapter(*Workers[N], B, *Owner, N, AdapterKind::Callback, Name(N));
        }
        Table.push_back(llvm::ConstantStruct::get(Binding, B.getInt32(N), B.getInt32(unsigned(Body.Code.size())), Ssa,
                                                  Callback, Callable, B.getInt32(MayCollect[N])));
        Functions[N].reset();
    }
    if (!Target.TuneCpu.empty())
        for (auto& Fn : M)
            Fn.addFnAttr("tune-cpu", Target.TuneCpu);
    auto FullBytes = SerializeProgram(Program);
    auto Symbols = Program.HasDebugSymbols() ? SerializeSymbols(Program) : std::vector<uint8_t>{};
    std::vector<uint8_t> Bytes;
    if (KeepBytecode)
    {
        Bytes = std::move(FullBytes);
    }
    else
    {
        CompiledProgram Stripped = Program;
        Stripped.Program = std::make_shared<Module>(*Program.Program);
        Stripped.Program->BytecodeStripped = true;
        Stripped.Program->OriginalProgramSize = static_cast<uint32_t>(FullBytes.size());
        Stripped.Program->OriginalProgramFingerprint = Module::Fingerprint(FullBytes);
        for (unsigned N = 0; N < Stripped.Program->Constants.size(); ++N)
        {
            auto& C = Stripped.Program->Constants[N];
            if (C.Type != Constant::Kind::Function)
                continue;
            const auto& OrigBody = *Owner->Constants[N].Function;
            const auto& Verified = Owner->Verification(OrigBody);
            auto Proto = std::make_shared<FunctionPrototype>(OrigBody);
            Proto->OriginalInstructionCount = static_cast<uint32_t>(OrigBody.Code.size());
            Proto->EntryClearEnd = Verified.EntryClearEnd;
            Proto->VerifiedFlags =
                (Verified.WritesParameters ? FunctionPrototype::VerifiedWritesParameters : 0u) |
                (Verified.ClearAfterCall ? FunctionPrototype::VerifiedClearAfterCall : 0u);
            Proto->SiteMask = ComputeSiteMask(OrigBody.Code);
            Proto->ExportBindings = CollectExportBindings(*Owner, OrigBody);
            Proto->Code.clear();
            Proto->Handlers.clear();
            C.Function = std::move(Proto);
        }
        Bytes = SerializeProgram(Stripped);
    }
    auto Blob = [&](const auto& S)
    {
        return Data(M, llvm::ConstantDataArray::get(M.getContext(), llvm::ArrayRef<uint8_t>(S)));
    };
    auto Path = Data(M, llvm::ConstantDataArray::getString(M.getContext(), ModuleName));
    return llvm::ConstantStruct::get(
        Image, Path, llvm::ConstantPointerNull::get(P), Blob(Bytes),
        Symbols.empty() ? static_cast<C*>(llvm::ConstantPointerNull::get(P)) : Blob(Symbols),
        Array(M, Binding, Table), B.getInt32(static_cast<uint32_t>(Bytes.size())),
        B.getInt32(static_cast<uint32_t>(Symbols.size())), B.getInt32(static_cast<uint32_t>(Table.size())),
        B.getInt32(KeepBytecode ? FncFlagHasBytecode : 0u));
}

void EmitQueryFunction(llvm::Module& M, llvm::StructType* Header, const ObjectTarget& Target, C* ModulesArray,
                       uint32_t ModuleCount, llvm::StringRef QueryName)
{
    IR B(M.getContext());
    auto P = B.getPtrTy();
    auto Descriptor =
        Data(M, llvm::ConstantStruct::get(Header, B.getInt32(Magic), B.getInt32(FormatVersion), B.getInt32(Target.Id),
                                          B.getInt32(FeatherRuntimeAbiVersion), B.getInt32(sizeof(FeatherRuntimeAbi)),
                                          B.getInt32(ModuleCount), B.getInt32(Target.IsaLevel), ModulesArray,
                                          B.getInt64(Layout::Fingerprint())));
    auto Query =
        llvm::Function::Create(llvm::FunctionType::get(P, false), llvm::GlobalValue::ExternalLinkage, QueryName, M);
    Query->addFnAttr("target-cpu", "x86-64"); // 在加载器校验 IsaLevel 前即会被调用，因此必须限制为基线 x86-64 指令集。
    B.SetInsertPoint(Block::Create(M.getContext(), "entry", Query));
    B.CreateRet(Descriptor);
}

// 打印单函数 LLVM IR 时克隆精简模块以保留 !tbaa、!prof 与调用点属性组定义（单独调用 Function::print
// 会丢失这些元数据）。
void DumpLlvm(const llvm::Module& M, std::string_view Filter, llvm::StringRef Stage)
{
    llvm::errs() << Stage << '\n';
    if (Filter == "*")
    {
        M.print(llvm::errs(), nullptr);
        return;
    }
    llvm::ValueToValueMapTy Map;
    auto Copy = llvm::CloneModule(M, Map, [&](const llvm::GlobalValue* V)
                                  { return llvm::isa<llvm::Function>(V) && MatchesDump(V->getName(), Filter); });
    Copy->removeModuleInlineAsm();
    for (auto& G : llvm::make_early_inc_range(Copy->globals()))
        if (G.use_empty())
            G.eraseFromParent();
    for (auto& Fn : llvm::make_early_inc_range(*Copy))
        if (Fn.isDeclaration() && Fn.use_empty())
            Fn.eraseFromParent();
    Copy->print(llvm::errs(), nullptr);
}

void FinalizeAndWrite(llvm::Module& M, const ObjectTarget& Target, const std::filesystem::path& Path,
                      const EmitOptions& Options)
{
    if (llvm::verifyModule(M, &llvm::errs()))
        throw std::runtime_error("invalid generated LLVM IR");
    if (!Options.DumpFunction.empty())
        DumpLlvm(M, Options.DumpFunction, "Pre-O3 LLVM IR");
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
    if (!Options.DumpFunction.empty())
    {
        DumpLlvm(M, Options.DumpFunction, "Post-O3 LLVM IR");
        DumpAssembly(M, *Target.Machine, Options.DumpFunction);
    }
    WriteObject(M, *Target.Machine, Path);
}

} // namespace

// AOT 目标文件发射主入口：配置目标机器 -> 构建并验证 LLVM IR -> 执行 O3 默认优化管线 -> 输出目标文件
void EmitObject(const CompiledProgram& Program, std::string_view ModuleName, const std::filesystem::path& Path,
                const EmitOptions& Options)
{
    llvm::LLVMContext Context;
    llvm::Module M("feather", Context);
    auto Target = ConfigureTarget(M, Options.Cpu, true);
    IR B(M.getContext());
    auto P = B.getPtrTy();
    auto U32 = B.getInt32Ty();
    auto Image = llvm::StructType::get(P, P, P, P, P, U32, U32, U32, U32);
    auto Header = llvm::StructType::get(U32, U32, U32, U32, U32, U32, U32, P, B.getInt64Ty());
    auto* ModuleDesc = Data(M, EmitModuleDescriptor(M, Image, Program, ModuleName, Target, Options.DumpFunction,
                                                    Options.KeepBytecode));
    EmitQueryFunction(M, Header, Target, ModuleDesc, 1, "FeatherAotQueryModule");
    FinalizeAndWrite(M, Target, Path, Options);
}

// 多模块静态可执行文件目标文件发射入口：禁用 freestanding CRT 桩，按顺序发射所有模块描述符并导出
// FeatherAotQueryStaticBundle。
void EmitBundleObject(std::span<const BundleUnit> Modules, const std::filesystem::path& Path,
                      const EmitOptions& Options)
{
    if (Modules.empty())
        throw std::invalid_argument("cannot emit empty AOT bundle");
    if (Options.KeepBytecode)
        throw std::invalid_argument(
            "--build-standalone links against interpreter-free libfeather_runtime and does not support --keep-bytecode");
    llvm::LLVMContext Context;
    llvm::Module M("feather_bundle", Context);
    auto Target = ConfigureTarget(M, Options.Cpu, false);
    IR B(M.getContext());
    auto P = B.getPtrTy();
    auto U32 = B.getInt32Ty();
    auto Image = llvm::StructType::get(P, P, P, P, P, U32, U32, U32, U32);
    auto Header = llvm::StructType::get(U32, U32, U32, U32, U32, U32, U32, P, B.getInt64Ty());
    std::vector<C*> Descriptors;
    Descriptors.reserve(Modules.size());
    for (const auto& Unit : Modules)
        Descriptors.push_back(
            EmitModuleDescriptor(M, Image, Unit.Program, Unit.ModuleId, Target, Options.DumpFunction, false));
    EmitQueryFunction(M, Header, Target, Array(M, Image, Descriptors), static_cast<uint32_t>(Descriptors.size()),
                      "FeatherAotQueryStaticBundle");
    FinalizeAndWrite(M, Target, Path, Options);
}
} // namespace Feather::Aot
