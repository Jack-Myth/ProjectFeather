#include "../src/Codegen/Ir.h"
#include <Feather/Compiler.h>
#include <algorithm>
#include <fstream>
#include <iostream>

using namespace Feather;
using namespace Feather::Codegen;

namespace
{
using K = IrOp;

void Check(bool Ok, const char* Why)
{
    if (!Ok)
        throw std::runtime_error(Why);
}

unsigned Count(const FunctionIR& IR, K Op)
{
    return static_cast<unsigned>(std::ranges::count(IR.Nodes, Op, &IrNode::Op));
}

struct Counts
{
    size_t Nodes;
    unsigned Guards, Loads, Boxes, Floats;

    explicit Counts(const FunctionIR& IR)
        : Nodes(IR.Nodes.size()), Guards(Count(IR, K::GuardNonNull)),
          Loads(Count(IR, K::LoadSlot) + Count(IR, K::LoadDynField)), Boxes(Count(IR, K::Box) + Count(IR, K::Unbox)),
          Floats(Count(IR, K::F64Bin) + Count(IR, K::F64Neg))
    {
    }
};

IrProfile MonomorphicSites(const Module& M)
{
    IrProfile P;
    for (unsigned F = 0; F < M.Constants.size(); ++F)
    {
        auto Body = M.Constants[F].Function;
        if (!Body)
            continue;
        for (unsigned Pc = 0; Pc < Body->Code.size(); ++Pc)
        {
            auto I = Body->Code[Pc];
            if (I.Code == Op::GetField || I.Code == Op::SetField)
                P[{F, Pc}] = {IrSite::Kind::Field, I.BC.C};
            if (I.Code != Op::CallMethod && I.Code != Op::CallVirtual)
                continue;
            std::string Name;
            if (I.Code == Op::CallVirtual)
                Name = M.MethodRefs[I.BC.B].Name;
            else
                for (unsigned J = Pc; J-- > 0;)
                {
                    auto R = Body->Code[J];
                    if (R.Code == Op::ResolveMethod && R.A == I.BC.B)
                    {
                        Name = M.Constants[R.BC.C].Text;
                        break;
                    }
                }
            // A mock snapshot for a possible method dispatch. The guard must still
            // compare the actual callable and validate the receiver convention.
            for (auto& Class : M.Classes)
                if (auto T = Class.Methods.find(Name); T != Class.Methods.end())
                {
                    P[{F, Pc}] = {IrSite::Kind::Callable, T->second, T->second};
                    break;
                }
        }
    }
    return P;
}

const FrameSlot& Slot(const FrameState& S, unsigned R)
{
    auto I = std::ranges::find(S.Slots, R, &FrameSlot::Register);
    Check(I != S.Slots.end(), "missing live frame slot");
    return *I;
}

bool Inlined(const FunctionIR& IR, std::string_view Target)
{
    for (auto& N : IR.Nodes)
        if (N.Op == K::InlineEnter && IR.Owner->Constants[N.Target].Function->DebugName == Target)
            return true;
    return false;
}

void Structure(const FunctionIR& IR, const Counts& Before, const IrOptimizationStats& Stats, bool Profiled)
{
    const auto& F = *IR.Owner->Constants[IR.Function].Function;
    auto& Name = F.DebugName;
    if (Name == "ScalarDiamond" || Name == "ScalarCarriedField" || Name == "ScalarPair" || Name == "ScalarReference")
    {
        const bool Merge = Name == "ScalarDiamond" || Name == "ScalarCarriedField";
        if (Stats.ObjectsReplaced != (Name == "ScalarPair" ? 2u : 1u) || Count(IR, K::NewInstance) ||
            (Merge && !std::ranges::any_of(IR.Nodes, [](auto& N) { return N.Op == K::Phi && N.Type == Repr::F64; })))
            throw std::runtime_error("missing scalar replacement or field merge in " + Name + "\n" + FormatIr(IR));
    }
    if (Name == "ScalarArray")
        Check(Stats.ObjectsReplaced == 1 && !Count(IR, K::NewArray) && !Count(IR, K::GuardBounds) &&
                  !Count(IR, K::ArrayAppend) && Count(IR, K::GuardAllocation) == 1,
              "private scalar array");
    if (Name == "ScalarReplay")
        Check(Stats.ObjectsReplaced == 1 &&
                  std::ranges::any_of(IR.Nodes, [](auto& N) { return N.Op == K::GuardNonNull && N.Speculative; }),
              "missing null check at original allocation replay point");
    if (Name == "ScalarEscapeBranch" || Name == "ScalarCatch" || Name == "ScalarRecoveryOnly" ||
        Name == "ScalarObjectPhi")
        Check(!Stats.ObjectsReplaced && Count(IR, K::NewInstance) == 1, "removed observable identity");
    if (Name == "ScalarLoop")
        Check(Stats.ObjectsReplaced == 1 && Count(IR, K::NewInstance) == 0 && Count(IR, K::GuardAllocation) == 1 &&
                  Count(IR, K::WriteBarrier) == 0 && Count(IR, K::LoadSlot) == 0 && Count(IR, K::StoreSlot) == 0,
              "loop retained private object storage");
    if (Name == "FreshScalarCall")
        Check(Stats.ObjectsReplaced == 1 && !Count(IR, K::CallVirtual) && !Count(IR, K::GuardCallable) &&
                  std::ranges::any_of(IR.Nodes,
                                      [&](const auto& N)
                                      {
                                          return N.Op == K::F64Bin &&
                                                 IR.Owner->Constants[N.Function].Function->DebugName ==
                                                     "ScalarPoint.Read";
                                      }),
              "lost fresh receiver in base helper");
    if (Name == "ReadScalarBase")
        Check(!Stats.CallsInlined && !Stats.ObjectsReplaced, "inlined a method on a polymorphic parameter");
    if (Name == "BumpDictionary" || Name == "AcrossDictionaryCall")
    {
        if (Count(IR, K::LookupStringSlot) != (Name == "BumpDictionary" ? 1 : 2))
            throw std::runtime_error("dictionary probe reuse or call invalidation\n" + FormatIr(IR));
        Check(Count(IR, K::LoadDictionaryValue) == 2 && Count(IR, K::StoreDictionaryValue) == 1,
              "dictionary read/write lowering");
    }
    if (Name == "StringDict")
    {
        bool Shared = false;
        for (const auto& Store : IR.Nodes)
        {
            if (Store.Op != K::StoreDictionaryValue)
                continue;
            Shared |=
                std::ranges::any_of(IR.Nodes, [&](const IrNode& Load)
                                    { return Load.Op == K::LoadDictionaryValue && Load.Inputs[0] == Store.Inputs[0]; });
        }
        Check(Shared, "hot dictionary read and write did not share a probe");
    }
    if (Name == "FindText" || Name == "LastText")
    {
        auto Node = std::ranges::find(IR.Nodes, K::StringQuery, &IrNode::Op);
        Check(Node != IR.Nodes.end() && Node->Effects == MayDeopt && Node->Memory == Address::None &&
                  Node->Roots.empty() && !MayCollectOnDirectPath(IR),
              "read-only string query treated as a VM call");
        Check(Node->Inputs.size() == (Name == "FindText" ? 3 : 2) && !Count(IR, K::GuardString),
              "query arity or redundant receiver guard");
    }
    if (Name == "JoinPair" || Name == "SliceBytes" || Name == "SliceSuffix")
    {
        auto Op = Name == "JoinPair" ? K::TryConcat : K::StringSubstring;
        auto Node = std::ranges::find(IR.Nodes, Op, &IrNode::Op);
        Check(Node != IR.Nodes.end() && (Node->Effects & MayGC) && MayCollectOnDirectPath(IR),
              "missing allocating string operation");
        Check(std::ranges::find(Node->Roots, Node->Inputs[0]) != Node->Roots.end(), "unrooted string receiver");
    }
    if (Name == "IsBoolArray" || Name == "IsAnyArray")
        Check(Count(IR, K::IsType) == 1, "array contract type test");
    if (Name == "ReadStringOctet")
    {
        Check(!Count(IR, K::GuardString) && Count(IR, K::LoadStringByte) == 1 && Count(IR, K::GuardBounds) == 1,
              "typed byte access must keep only the index checks");
        for (const auto& N : IR.Nodes)
        {
            if (N.Op != K::GuardBounds && N.Op != K::F64ToI64Checked)
                continue;
            const auto& S = IR.States.at(N.State);
            Check(S.Stage == Phase::BeforeOp && F.Code.at(S.Pc).Code == Op::StringByteAt,
                  "string index guard must resume the original access");
        }
    }
    if (Name == "ReadByteNumber")
    {
        Check(Inlined(IR, "ReadByteLeaf"), "byte reader was not inlined");
        bool HasFrame = false;
        for (const auto& N : IR.Nodes)
            if (N.Op == K::GuardBounds && IR.States.at(N.State).Caller != NoId)
                HasFrame = true;
        Check(HasFrame, "inlined buffer bounds guard lost its caller");
    }
    if (Name == "Nbody")
    {
        Check(Inlined(IR, "Sqrt"), "Newton loop was not inlined");
        Check(Stats.LoadsHoisted > 0 && Stats.GuardsHoisted > 0, "missing loop-invariant loads or non-null proof");
        Check(Count(IR, K::F64Bin) > 30 && Count(IR, K::Box) + Count(IR, K::Unbox) < Before.Boxes,
              "boxed numeric loop");
        // Dead loop locals must disappear instead of carrying a nullable
        // numeric phi just to recover an unused value at the Newton loop.
        for (const auto& S : IR.States)
        {
            const auto& Body = *IR.Owner->Constants[S.Function].Function;
            for (const auto& Slot : S.Slots)
                Check(IR.Owner->Verification(Body).Live(S.Pc, Slot.Register), "dead register in Newton snapshot");
        }
    }
    if (Name == "ParticleMethods")
        Check(Inlined(IR, "Particle.Advance") && Count(IR, K::GuardCallable) == 0,
              "closed particle method was not directly inlined");
    if (Name == "Particles")
        Check(Inlined(IR, "Advance"), "missing direct particle update inline");
    if (Name == "Particle.Advance" || (Name == "Advance" && Profiled))
    {
        Check(Counts(IR).Loads <= Before.Loads / 2 && Counts(IR).Boxes < Before.Boxes,
              "field forwarding or box folding regressed");
    }
    if (!Profiled && (Name == "AliasCells" || Name == "AcrossIndex"))
        Check(
            Count(IR, K::LoadDynField) == 2 &&
                std::ranges::any_of(IR.Nodes, [](auto& N) { return N.Op == K::LoadDynField && (N.Effects & MayCall); }),
            "unguarded access lost helper effects");
    if (Profiled && Name == "AcrossCall")
        Check(Inlined(IR, "ReplaceCell") && Count(IR, K::StoreDynField) == 2 && !Count(IR, K::LoadDynField),
              "store forwarding through an inlined call on the same object");
    if (Profiled && (Name == "AliasCells" || Name == "AcrossIndex" || Name == "AcrossAliasedCall"))
    {
        const auto Clobber = Name == "AliasCells"    ? Op::SetField
                             : Name == "AcrossIndex" ? Op::SetIndex
                                                     : Op::CallDirect;
        auto Load = std::ranges::find_if(IR.Nodes,
                                         [&](auto& N)
                                         {
                                             return N.Op == K::LoadDynField && N.Function == IR.Function && N.Pc > 0 &&
                                                    std::ranges::any_of(std::span(F.Code).first(N.Pc),
                                                                        [&](auto I) { return I.Code == Clobber; });
                                         });
        Check(Load != IR.Nodes.end(), "read reused across aliasing write or call");
    }
    if (Name == "ForwardCell" && Profiled)
        Check(Count(IR, K::LoadDynField) == 0, "store-to-load forwarding");
    if (Name == "CommitThenDivide")
    {
        bool Found = false;
        for (auto& B : IR.Blocks)
        {
            bool Stored = false;
            for (auto V : B.Code)
            {
                auto& N = IR.Nodes[V];
                Stored |= N.Op == K::StoreDynField;
                if (N.Op != K::F64Bin || N.Key != unsigned(Op::Div))
                    continue;
                auto& S = IR.States.at(N.State);
                auto& I = F.Code.at(S.Pc);
                Check(Stored && S.Function == IR.Function && N.Pc == S.Pc &&
                          (I.Code == Op::Div || (I.Code == Op::NumBin && I.Flags == unsigned(Op::Div))) &&
                          S.Stage == Phase::BeforeOp,
                      "lost committed prefix or fault PC");
                auto Numerator = Slot(S, I.BC.B).Value;
                Check(Numerator == N.Inputs.front() && IR.Nodes[Numerator].Op == K::F64Bin &&
                          IR.Nodes[Numerator].Key == unsigned(Op::Add),
                      "incorrect deopt numerator");
                Found = true;
            }
        }
        Check(Found, "missing division");
    }
    if (Name == "FrameThrowOuter")
    {
        bool Found = false;
        for (auto& B : IR.Blocks)
            if (B.End.Kind == Exit::Throw)
            {
                auto S = B.End.State;
                for (auto Expected : {"FrameThrowLeaf", "FrameThrowMiddle", "FrameThrowOuter"})
                {
                    auto& State = IR.States.at(S);
                    auto& Body = *IR.Owner->Constants[State.Function].Function;
                    Check(Body.DebugName == Expected &&
                              Body.Code[State.Pc].Code == (S == B.End.State ? Op::Throw : Op::CallDirect),
                          "incorrect inlined fault location");
                    S = State.Caller;
                }
                Check(S == NoId, "unexpected inlined caller");
                Found = true;
            }
        Check(Found, "missing inline throw terminator");
    }
}

template <class Edit> void Reject(FunctionIR IR, Edit Mutate)
{
    Mutate(IR);
    try
    {
        VerifyIr(IR);
    }
    catch (const std::exception&)
    {
        return;
    }
    throw std::runtime_error("verifier accepted damaged IR");
}
#if FEATHER_ENABLE_COMPILER
#if FEATHER_ENABLE_FFI
void ForeignLoop()
{
    auto P = Compile(R"(
        declare def Mix(a: float64, i: int32, k: uint32): float64 from "unused.dll";
        def Loop(): number {
            var a = 0;
            for (var i = 0; i < 65536; i += 1) { a = Mix(a, i, 255); }
            return a;
        }
    )");
    auto M = P.Program->FreezeModule();
    for (auto Resume : {false, true})
    {
        auto Id = P.Functions.at("Loop");
        auto IR = BuildIr(M, Id, M->Verification(*M->Constants[Id].Function), {}, Resume);
        OptimizeIr(IR);
        auto C = std::ranges::find(IR.Nodes, K::CallForeign, &IrNode::Op);
        Check(C != IR.Nodes.end() && IR.Nodes[C->Inputs[1]].Type == Repr::I64 &&
                  IR.Nodes[C->Inputs[2]].Type == Repr::I64,
              "scalar FFI integer proofs");
        for (const auto& N : IR.Nodes)
            if (N.Op == K::ResolveForeign)
                Check(N.Speculative, "foreign target inside loop");
        Check(!ReplayableCallback(IR), "effectful callback cannot replay");
    }
}
#endif

void ArithmeticCallback()
{
    auto P = Compile("def Step(a: number, i: number): number { return (a * 3 + i) % 65521; }");
    auto M = P.Program->FreezeModule();
    auto Id = P.Functions.at("Step");
    auto IR = BuildIr(M, Id, M->Verification(*M->Constants[Id].Function));
    OptimizeIr(IR);
    Check(ReplayableCallback(IR), "arithmetic callback needs VM frame");
}

void ImportedMethodPredictions()
{
    auto GenericCall = [](CompiledProgram& P, const char* Name)
    {
        auto& F = P.Program->Constants.at(P.Functions.at(Name)).EditFunction();
        Builder B;
        B.ABC(Op::ResolveMethod, 1, 0, P.Program->AddString("Hit"));
        B.ABC(Op::CallMethod, 0, 1, 0);
        B.ABC(Op::Return, 0);
        F.Code = std::move(B).Finish();
        F.MaxRegisters = 3;
        F.Locations.clear();
        F.LocalVariables.clear();
    };
    auto Library = Compile("export class Base { def Hit():number { return 1; } }");
    auto P = Compile(R"(
        import lib from "./lib";
        class Child : lib.Base { override def Hit():number { return 2; } }
        def typed(x:lib.Base):number { return x.Hit(); }
        def untyped(x:dynamic): dynamic { return x; }
    )",
                     [&](std::string_view) { return Library; });
    GenericCall(P, "untyped");
    auto M = P.Program->FreezeModule();
    auto Profile = PredictIrSites(*M);
    for (auto Name : {"typed", "untyped"})
    {
        auto Id = P.Functions.at(Name);
        auto& Code = M->Constants[Id].Function->Code;
        auto OpCode = Name == std::string_view("typed") ? Op::CallVirtual : Op::CallMethod;
        auto Call = std::ranges::find(Code, OpCode, &Instruction::Code);
        Check(Call != Code.end() && !Profile.contains({Id, unsigned(Call - Code.begin())}),
              "imported implementation must prevent a unique local method prediction");
    }
    auto Dynamic = Compile(R"(
        import lib from "./lib";
        class Other { def Hit():number { return 2; } }
        def invoke(x:dynamic): dynamic { return x; }
        def main(): dynamic { return invoke(lib.Base()); }
    )",
                           [&](std::string_view) { return Library; });
    GenericCall(Dynamic, "invoke");
    auto Partial = Dynamic.Program->FreezeModule();
    auto Base = std::ranges::find_if(Partial->Classes, [](const auto& C) { return C.PartialImport; });
    Check(Base != Partial->Classes.end() && !Base->Methods.contains("Hit"), "expected a pruned import slot");
    auto Id = Dynamic.Functions.at("invoke");
    auto& Code = Partial->Constants[Id].Function->Code;
    auto Call = std::ranges::find(Code, Op::CallMethod, &Instruction::Code);
    Check(Call != Code.end() && !PredictIrSites(*Partial).contains({Id, unsigned(Call - Code.begin())}),
          "pruned external declaration must prevent a unique local method prediction");
}

void ClassCalls()
{
    auto P = Compile(R"(
        class Pair {
            var x:number; var y:number;
            def Pair(x:number,y:number) { this.x=x; this.y=y; }
            def Sum():number { return this.x+this.y; }
            static def Make(x:number):Pair { return Pair(x,1); }
        }
        export class Counter { def Next(x:number):number { return x+1; } }
        class DerivedCounter : Counter {}
        def local():number { return Pair.Make(4).Sum()+1; }
        def typed(c:Counter):number { try { return c.Next(1)+1; } catch(e) { throw e; } }
        def dynamicCall(c:Counter) { try { return c.Next(1)+1; } catch(e) { throw e; } }
    )");
    auto M = P.Program->FreezeModule();
    const auto& Pair = *std::ranges::find(M->Classes, "Pair", &ClassLayout::Name);
    const auto& Make = *M->Constants[Pair.StaticMethods.at("Make")].Function;
    auto Ctor = std::ranges::find(Make.Code, Op::CallDirect, &Instruction::Code);
    Check(Ctor != Make.Code.end() && Ctor->BC.B == Pair.Constructor && Ctor->BC.C == 3 &&
              Ctor->Flags == (Instruction::ArgumentsProven | Instruction::Discard),
          "constructor target and ABI");
    auto State = Bytecode::StateAt(*M, Make, static_cast<unsigned>(Ctor - Make.Code.begin()));
    auto Self = std::prev(State.upper_bound(Ctor->A))->second;
    Check(Self.Tag == Bytecode::Kind::NonNullClass && M->Classes[Self.Id].Name == "Pair", "constructor receiver proof");
    auto Profile = PredictIrSites(*M);
    for (auto Name : {"typed", "dynamicCall"})
    {
        auto Id = P.Functions.at(Name);
        auto IR = BuildIr(M, Id, M->Verification(*M->Constants[Id].Function), Profile);
        OptimizeIr(IR, Profile);
        auto Call = std::ranges::find(IR.Nodes, K::CallDirect, &IrNode::Op);
        Check(Call != IR.Nodes.end() && Call->Guarded && CanCallDirect(IR, *Call), "guarded direct entry");
        Check(CallArgumentProven(IR, *Call, 0), "inherited receiver contract after callable guard");
        Check(CallArgumentProven(IR, *Call, 1), "known scalar argument after callable guard");
        Check(ArgumentChecks(IR, *Call).empty(), "guarded method rechecked proven arguments");
        auto& I = InstructionOf(IR, *Call);
        auto Args = CallArguments(IR, *Call);
        Check(Args.size() == 2 && Args.front() == Call->Inputs[I.Code == Op::CallMethod], "method argument window");
        Check(I.Code == Op::CallMethod || (I.Flags & Instruction::ArgumentsProven), "missing virtual proof");
    }
    auto Id = P.Functions.at("local");
    auto IR = BuildIr(M, Id, M->Verification(*M->Constants[Id].Function));
    const auto Stats = OptimizeIr(IR);
    Check(Stats.CallsInlined == 3 && Stats.ObjectsReplaced == 1 && !Count(IR, K::CallVirtual) &&
              !Count(IR, K::GuardCallable) && !Count(IR, K::StoreSlot),
          "factory, constructor and method lowering");
}

void CallFrames()
{
    auto P = Compile(R"(
        def loop(n:number):number { if (n<1) { return n; } return loop(n-1); }
        def defaults(n:number=3):number { if (n<1) { return n; } return defaults(n-1); }
        def inner(n:number):number { return 10/n; }
        def middle(n:number):number { return 1+inner(n); }
        def outer(n:number):number { return 1+middle(n); }
    )");
    auto M = P.Program->FreezeModule();
    auto Build = [&](const char* Name)
    {
        auto Id = P.Functions.at(Name);
        return BuildIr(M, Id, M->Verification(*M->Constants[Id].Function));
    };
    for (auto Name : {"loop", "defaults"})
    {
        auto IR = Build(Name);
        auto Call = std::ranges::find(IR.Nodes, K::CallDirect, &IrNode::Op);
        Check(Call != IR.Nodes.end() && (InstructionOf(IR, *Call).Flags & Instruction::Tail), "missing tail site");
        bool Reuse = false;
#ifndef FEATHER_TYPE_CONTRACTS
        Reuse = IR.Function == P.Functions.at("loop");
#endif
        Check(CanReuseTailFrame(IR, *Call) == Reuse, "tail frame eligibility");
    }
    auto IR = Build("outer");
    OptimizeIr(IR);
    auto Fault = std::ranges::find_if(IR.Nodes, [&](const auto& N)
                                      { return N.Function == P.Functions.at("inner") && N.State != NoId; });
    Check(Fault != IR.Nodes.end(), "missing inlined operation");
    auto Chain = FrameChain(IR, Fault->State);
    Check(Chain.size() == 3 && Chain.front()->Function == IR.Function &&
              Chain[1]->Function == P.Functions.at("middle") && Chain.back()->Function == Fault->Function &&
              Chain.back()->Pc == Fault->Pc,
          "inline recovery order");
}

void ObjectEscapes()
{
    auto P = Compile(R"(
        class Mark { var n:number = 5; }
        class Holder { var item:Mark; }
        class Wrapper { var item:Mark; def Wrapper(m:Mark) { this.item=m; } }
        class Label { var text:string = "default"; }
        class Bucket { var items:Array<number> = []; var n:number = 5; }
        def partial(flag:bool, s:string):string {
            var l=Label(); if (flag) { l.text=s; } var result=l.text; l=null; return result;
        }
        def compound():number { var b=Bucket(); var n=b.n; b=null; return n; }
        class Tag<T> { var n:number = 7; }
        def returned():Mark { return Mark(); }
        def conditional(h:Holder, flag:bool):number {
            var m=Mark(); if(flag) { h.item=m; } return m.n;
        }
        def stored(a:Array<Mark>):number { var m=Mark(); a.Add(m); return m.n; }
        def field(h:Holder):number { var m=Mark(); h.item=m; return m.n; }
        def alias(flag:bool, p:Mark):Mark { var m=Mark(); if(flag) { m=p; } return m; }
        def pair(flag:bool):Mark { var m=Mark(); if(flag) { m=Mark(); } return m; }
        def identity(p:Mark):bool { return Mark()==p; }
        def capture():dynamic { var m=Mark(); return @[m]():number { return m.n; }; }
        def unknown(f:(Mark)->number):number { return f(Mark()); }
        def checked(x:dynamic):number {
            var m=Mark(); try { m.n=x as number; } catch(e) { return m.n; } return m.n;
        }
        def carried(n:number):number {
            var prev=Mark(); var sum=0;
            for(var i=0;i<n;i+=1) { var m=Mark(); m.n=i; sum+=prev.n; prev=m; }
            return sum+prev.n;
        }
        def typed(n:number):number {
            var s=0; for(var i=0;i<n;i+=1) { s+=Tag<number>().n; } return s;
        }
        def wrap(m:Mark):Mark {
            var w=Wrapper(m); var result=w.item; w=null; return result;
        }
        def recovery(m:Mark):Mark { return Wrapper(m).item; }
        def recur(n:number):number { if(n<1) { return 0; } return 1+recur(n-1); }
    )");
    auto M = P.Program->FreezeModule();
    for (std::string Name :
         {"returned", "conditional", "stored", "field", "alias", "pair", "identity", "capture", "unknown", "checked",
          "carried", "partial", "compound", "typed", "wrap", "recovery", "recur"})
    {
        auto Id = P.Functions.at(Name);
        auto& F = *M->Constants[Id].Function;
        auto IR = BuildIr(M, Id, M->Verification(F));
        auto Before = Count(IR, K::NewInstance);
        auto Stats = OptimizeIr(IR);
        if (Name == "recur")
        {
            Check(Count(IR, K::CallDirect) != 0 && Stats.CallsInlined <= OrdinaryInlineDepth,
                  "unbounded recursive inline");
        }
        else if (Name == "wrap" || Name == "recovery")
        {
            // Wrapper(m).item no longer retains its dead receiver in the return snapshot.
            Check(Before == 1 && Stats.ObjectsReplaced == 1 && Count(IR, K::WriteBarrier) == 0 &&
                      !Count(IR, K::NewInstance),
                  "retained reference field or barrier");
        }
        else if (Name == "typed")
        {
            Check(Before == 1 && !Count(IR, K::NewInstance) && Stats.ObjectsReplaced == 1,
                  "closed typed allocation with fixed fields");
        }
        else if (!Before || Count(IR, K::NewInstance) != Before || Stats.ObjectsReplaced)
        {
            throw std::runtime_error("removed observable allocation in " + Name);
        }
    }
}

void TypedContainers()
{
    auto P = DeserializeProgram(SerializeProgram(Compile(R"(
        class Particle { var x:number; def Advance():number { this.x += 1; return this.x; } }
        class Holder<T> { var item:T; }
        class Envelope<T> { var box:Holder<T>; }
        def read():number {
            var h = Holder<Particle>();
            h.item = Particle();
            var items:Array<Particle> = Make(h.item);
            return items[0].Advance();
        }
        def Make(p:Particle):Array<Particle> { return [p]; }
        def nested(h:Envelope<Particle>):number { return Make(h.box.item)[0].Advance(); }
        def flag(a:Array<bool>):bool { return a[0]; }
        def value(a:Array<number>):number { return a[0]; }
    )")));
    auto M = P.Program->FreezeModule();
    using T = Bytecode::Kind;
    for (auto [Name, Element] :
         {std::pair{"flag", T::Bool}, {"value", T::Number}, {"read", T::Class}, {"nested", T::Class}})
    {
        auto Id = P.Functions.at(Name);
        auto IR = BuildIr(M, Id, M->Verification(*M->Constants[Id].Function));
        auto Load = std::ranges::find(IR.Nodes, K::LoadArrayElem, &IrNode::Op);
        Check(Load != IR.Nodes.end() && Load->Fact.Tag == Element, "lost array element contract");
        if (std::string_view(Name) == "read")
        {
            auto Field = std::ranges::find(IR.Nodes, K::LoadSlot, &IrNode::Op);
            Check(Field != IR.Nodes.end() && Field->Fact == Load->Fact, "lost applied field type");
        }
        OptimizeIr(IR);
        VerifyIr(IR);
        Check(!Count(IR, K::GuardCallable) && !Count(IR, K::GuardShape) && !Count(IR, K::GuardNumber),
              "typed container acquired a dynamic guard");
    }
}

void Adversarial()
{
    auto P = Compile(R"(
        class Cell {
            var x:number;
            var y:number;
            def Inspect():number { return this.y; }
        }
        class ChangedCell : Cell {
            override def Inspect():number { this.x=3; return this.x; }
        }
        def observed(c:Cell):number {
            var x=c.x;
            var y=c.Inspect();
            return x+c.x+y;
        }
        def addOne(n:number):number { return n+1; }
        def invokeValue(fn:(number)->number, n:number):number { return fn(n)+1; }
        def knownArgument(n:number):number { return invokeValue(addOne,n)+1; }
        def knownClosure(n:number):number {
            var f = @[n](x:number):number { return x+n; };
            return f(n)+1;
        }
        def forwardValue(fn:(number)->number,n:number):number { return 1+invokeValue(fn,n); }
        def nestedCallback(n:number):number {
            return forwardValue(@[n](x:number):number {
                return invokeValue(@[x](y:number):number { return x+y; },n);
            },n);
        }
        class Matcher<T> {
            def Apply(fn:(T)->bool,x:T):bool { return fn(x); }
            def Match(x:T):bool { return this.Apply(@[x](v:T):bool { return v==x; },x); }
        }
        def resumeCallback(n:number):number {
            var f = @[n](x:number):number { return x+n; };
            var s = 0;
            for (var i=0; i<8; i+=1) { s += f(i); }
            return s;
        }
        def storeRef(a:Array<dynamic>, child:dynamic) { a.Add(child); }
        def fault(c:Cell,n:number):number { c.x=n; return c.x/n; }
        def write(byref v:number) { v=7; }
        def homes():number { var n=1; write(byref n); return n; }
        def protectedLoop(c:Cell):number {
            var i=0;
            while(i<4) { try { i=i+c.x; } catch(err) { return i; } }
            return i;
        }
        def bounded(a:Array<number>):number {
            var i=0; var sum=0;
            while(i<32) { if(i<a.Length) { sum=sum+a[i]; } i=i+1; }
            return sum;
        }
        def afterCall(p:object, callback:()->void) { var old=p.x as number; callback(); return old+(p.x as number); }
        def left(c:Cell,n:number):void { if(n>0){ right(c,n-1); } }
        def right(c:Cell,n:number):void { c.x=7; if(n>0){ left(c,n-1); } }
        def across(c:Cell,n:number):number {
            var before=c.x+c.y;
            try { left(c,n); } catch(err) { return -1; }
            return before+c.x+c.y;
        }
        def grow(a:Array<number>):void { a.Add(1); }
        def growSecond(other:Array<number>,dst:Array<number>):void { grow(dst); }
        def scratch(a:Array<number>):number {
            var tmp:Array<number> = [];
            growSecond(a,tmp);
            return tmp.Length;
        }
        def distinct(a:Array<number>):number {
            var tmp:Array<number> = [];
            var n=a.Length;
            try { growSecond(a,tmp); } catch(err) { return -1; }
            return n+a.Length;
        }
        def maybeAlias(a:Array<number>,b:Array<number>):number {
            var n=a.Length;
            try { growSecond(a,b); } catch(err) { return -1; }
            return n+a.Length;
        }
        def rebind(a:Array<number>,b:Array<number>):void { a=b; grow(a); }
        def both(a:Array<number>,b:Array<number>):void { grow(a); grow(b); }
        def opaque(a:Array<number>,b:Array<number>,cb:()->void):void { b.Add(1); cb(); }
        def indirect(cb:()->void):void {
            var a:Array<number> = [];
            opaque(a,a,cb);
        }
        def findValue(a:Array<number>):number {
            var n=a.Length;
            if(a.Contains(7)) { return -1; }
            return n+a.Length;
        }
        def ensureRoom(a:Array<number>):void { a.Reserve(512); }
        def viaWrapper(a:Array<number>):void { ensureRoom(a); }
        def reserveRead(a:Array<number>):number {
            var n=a.Length+a[0];
            a.Reserve(512);
            return n+a.Length+a[0];
        }
        def resized(a:Array<number>, n:number):number {
            var before=a.Length+a[0];
            a.SetLength(n);
            return before+a.Length+a[0];
        }
        def fillWith(a:Array<dynamic>, v:dynamic):void { a.SetLength(8,v); }
        def clearRead(a:Array<number>):number { var n=a.Length; a.Clear(); return n+a.Length; }
        def sliceRead(a:Array<number>):number { var n=a.Length; a.Slice(0); return n+a.Length; }
        def setFirst(a:Array<number>):void { a[0]=3; }
        def repeatRead(a:Array<number>,i:number):number { return a[i]+a[i]; }
        def aliasWrite(a:Array<number>,b:Array<number>,i:number):number { var x=a[i]; b[i]=1; return x+a[i]; }
        def fields(c:Cell, callback:()->void):number { var x=c.x; callback(); return x+c.x; }
        def fieldsAfterAppend(c:Cell,a:Array<number>):number { var x=c.x; a.Add(1); return x+c.x; }
        def stride(a:Array<number>, i:number, stop:number):number {
            var j=i*i;
            while(j<=stop) { a[j]=j; j=j+i; }
            return j;
        }
        def joined(a:Array<number>, left:bool, right:bool):number {
            var base=2;
            if(left) { base=5; } else if(right) { base=3; }
            var k=0;
            while(k<4 && a[base+k]>0) { k+=1; }
            return k;
        }
        def orderedIndices(a:Array<number>, x:number, y:number, offset:number):number {
            var p=x&31; var q=y&31; var k=offset&15;
            if(p<q) { return 0; }
            if(p+k<a.Length) { return a[q+k]; }
            return 0;
        }
        def matchWindow(a:Array<number>, base:number):number {
            var k=0;
            while(k<4 && base+k<a.Length && a[base+k]>0) { k+=1; }
            return k;
        }
        def growingWindow(a:Array<number>, alias:Array<number>, base:number):number {
            var k=0;
            while(k<4 && a[base+k]>0) { alias.Add(1); k+=1; }
            return k;
        }
        def compactArray(i:number):bool { var flags:Array<bool>=[]; flags.Add(true); return flags[i]; }
        def mutableArray(a:Array<number>, i:number) {
            var old=a[i]; a.Add(9); return old+a[i];
        }
        def dynamicIndex(a:dynamic,i:number):dynamic { return (a as Array)[i]; }
        def signedZero() { var i=-0.0; while(i<3) { i=i+1; } return i; }
        def oversized() { var i=0; while(i<9007199254740994) { i=i+1; } return i; }
        def indexedArray(i:number):number { var a = [1,2]; return a[i]; }
        def invalidIndex():number { var a = [1,2]; return a[2]; }
        def privateBools():dynamic { var a=array(); a.Add(true); a[0]=false; return a[0]; }
        def escapedBools() { var a=array(); a.Add(true); return a; }
        def mixedArray():dynamic { var a=array(); a.Add(true); a.Add(7); return a[0]; }
        def fp(n:number,d:number):number { return -n/d; }
    )");
    // The source compiler already drops adjacent checks. A valid unspecialized
    // bytecode producer may retain them, and both inputs go through the same IR.
    auto& Body = P.Program->Constants[P.Functions.at("fault")].EditFunction();
    auto Store = std::ranges::find(Body.Code, Op::StoreSlot, &Instruction::Code);
    Check(Store != Body.Code.end() && (Store->Flags & Instruction::CheckReceiver), "missing non-null fixture");
    Body.Code.insert(Store, Instruction{Op::CheckNonNull, 0, Store->BC.B, {}});
    Body.Locations.clear();
    Body.LocalVariables.clear();
    // A profile can specialize a generic bytecode producer's indexed lookup.
    auto& Index = P.Program->Constants[P.Functions.at("dynamicIndex")].EditFunction();
    Builder Lookup;
    Lookup.ABC(Op::GetIndex, 2, 0, 1);
    Lookup.ABC(Op::Return, 2);
    Index.MaxRegisters = 3;
    Index.Code = std::move(Lookup).Finish();
    Index.Locations.clear();
    Index.LocalVariables.clear();
    auto M = P.Program->FreezeModule();
    auto Build = [&](const char* Name)
    {
        auto F = P.Functions.at(Name);
        return BuildIr(M, F, M->Verification(*M->Constants[F].Function), MonomorphicSites(*M));
    };
    for (auto Name : {"indexedArray", "invalidIndex"})
    {
        auto A = Build(Name);
        OptimizeIr(A);
        Check(Count(A, K::NewArray) && Count(A, K::GuardBounds), "lost a potentially failing array access");
    }
    for (auto Name : {"privateBools", "escapedBools", "mixedArray"})
    {
        auto Array = Build(Name);
        OptimizeIr(Array);
        auto Allocation = std::ranges::find(Array.Nodes, K::NewArray, &IrNode::Op);
        Check(Allocation != Array.Nodes.end() &&
                  Allocation->Elements ==
                      (std::string_view(Name) == "privateBools" ? StorageKind::Bool8 : StorageKind::Runtime),
              "local array escape or homogeneity proof");
    }
    auto IR = Build("fault");
    auto Div = [](auto& F) -> IrNode&
    {
        return *std::ranges::find_if(F.Nodes, [](auto& N) { return N.Op == K::F64Bin && N.Key == unsigned(Op::Div); });
    };
    Reject(IR,
           [&](auto& F)
           {
               auto& N = Div(F);
               F.States.at(N.State).Slots[0].Value = static_cast<ValueId>(&N - F.Nodes.data());
           });
    Reject(IR, [&](auto& F) { Div(F).Effects = 0; });
    Reject(IR,
           [&](auto& F)
           {
               auto& N = Div(F);
               N.Inputs[0] = F.Blocks[1].Params.front();
           });
    Reject(IR, [&](auto& F) { F.Blocks[0].End.Edges[0].Args.pop_back(); });
    Reject(IR, [&](auto& F) { F.Blocks[1].Pred.clear(); });
    Reject(Build("storeRef"),
           [&](auto& F)
           {
               auto Barrier = std::ranges::find(F.Nodes, K::WriteBarrier, &IrNode::Op);
               Check(Barrier != F.Nodes.end(), "missing reference store barrier");
               Barrier->Previous = NoId;
           });
    auto NonNull = Count(IR, K::GuardNonNull);
    OptimizeIr(IR);
    Check(Count(IR, K::GuardNonNull) < NonNull, "redundant non-null checks survived");
    auto Observed = Build("observed");
    OptimizeIr(Observed);
    auto Method = std::ranges::find(Observed.Nodes, K::CallDirect, &IrNode::Op);
    Check(Method != Observed.Nodes.end() && Method->Guarded && Method->Fact.Tag == Bytecode::Kind::Number &&
              Count(Observed, K::LoadSlot) == 1,
          "guarded method lost its result or write summary");
    auto Homes = Build("homes");
    OptimizeIr(Homes);
    Check(std::ranges::any_of(Homes.Nodes,
                              [](auto& N) { return N.Op == K::HomeLoad && N.Fact.Tag == Bytecode::Kind::Number; }) &&
              std::ranges::any_of(
                  Homes.States, [](auto& S)
                  { return !S.Byrefs.empty() && std::ranges::any_of(S.Slots, [](auto& X) { return X.Home; }); }),
          "lost live byref or address-taken home");
    auto Protected = Build("protectedLoop");
    OptimizeIr(Protected);
    Check(Count(Protected, K::Phi) > 0 &&
              std::ranges::any_of(Protected.States,
                                  [](auto& S) { return S.Stage == Phase::Unwind && S.CatchPc != NoId; }),
          "handler or loop phi lost");
    Reject(Protected,
           [](auto& F)
           {
               auto I = std::ranges::find_if(F.Nodes, [](auto& N) { return !N.Roots.empty(); });
               Check(I != F.Nodes.end(), "expected live object at loop poll");
               I->Roots.clear();
           });
    auto Bounds = Build("bounded");
    auto Checks = Count(Bounds, K::GuardBounds);
    auto Stats = OptimizeIr(Bounds);
    Check(Stats.IntegerCounters > 0 && Count(Bounds, K::GuardBounds) < Checks, "counted range not discharged");
    for (auto Name : {"knownArgument", "knownClosure"})
    {
        auto Known = Build(Name);
        OptimizeIr(Known);
        Check(!Count(Known, K::CallDynamic), "known callable was not propagated");
        if (std::string_view(Name) == "knownClosure")
            Check(!Count(Known, K::CallDirect) && std::ranges::any_of(Known.Nodes,
                                                                      [](const auto& N)
                                                                      {
                                                                          return N.Op == K::RuntimeOp &&
                                                                                 N.Key == unsigned(Op::MakeClosure) &&
                                                                                 N.VirtualClosure != NoId;
                                                                      }),
                  "literal closure did not inline its captured SSA value");
    }
    auto Nested = Build("nestedCallback");
    OptimizeIr(Nested);
    Check(!Count(Nested, K::CallDynamic) && !Count(Nested, K::CallDirect) &&
              std::ranges::count_if(
                  Nested.Nodes, [](const auto& N)
                  { return N.Op == K::RuntimeOp && N.Key == unsigned(Op::MakeClosure) && N.VirtualClosure != NoId; }) ==
                  2,
          "nested traversal retained a callback allocation or call");
    const auto& Matcher = *std::ranges::find(M->Classes, "Matcher", &ClassLayout::Name);
    auto MatchId = Matcher.Methods.at("Match");
    auto MatchProfile = PredictIrSites(*M);
    auto Bound = BuildIr(M, MatchId, M->Verification(*M->Constants[MatchId].Function), MatchProfile);
    OptimizeIr(Bound, MatchProfile);
    Check(!Count(Bound, K::CallDynamic) &&
              std::ranges::any_of(
                  Bound.Nodes, [](const auto& N)
                  { return N.Op == K::RuntimeOp && N.Key == unsigned(Op::BindFactory) && N.VirtualClosure != NoId; }),
          "generic predicate retained a bound allocation or an indirect call");
    auto ResumeId = P.Functions.at("resumeCallback");
    auto Resume = BuildIr(M, ResumeId, M->Verification(*M->Constants[ResumeId].Function), {}, true);
    OptimizeIr(Resume);
    Check(Count(Resume, K::GuardClosure) && Count(Resume, K::LoadCapture) && !Count(Resume, K::CallDynamic),
          "resumed callback must guard the instance and load its capture");
    auto Unknown = Build("afterCall");
    OptimizeIr(Unknown);
    Check(Count(Unknown, K::CallDynamic) > 0 && Count(Unknown, K::LoadDynField) == 2,
          "unknown call failed to kill field facts");
    auto Writes = [&](const char* Name)
    {
        return M->Verification(*M->Constants[P.Functions.at(Name)].Function).Writes;
    };
    auto W = Writes("left");
    Check(!W.Unknown && W.Fields == 1 && W == Writes("right"), "recursive field effects");
    auto Across = Build("across");
    OptimizeIr(Across);
    Check(Count(Across, K::CallDirect) == 1 && Count(Across, K::LoadSlot) == 3,
          "only the unchanged field may cross a recursive call");
    Check(Writes("fields").Unknown, "dynamic callback effects");
    Check(!Writes("setFirst").Unknown && Writes("setFirst").Elements && !Writes("setFirst").Length &&
              !Writes("grow").Unknown && Writes("grow").Length && Writes("grow").Elements,
          "array effects");
    Check(Writes("findValue") == Bytecode::HeapWrites{} &&
              Writes("viaWrapper") == Bytecode::HeapWrites{.Elements = true, .Parameter = 0} &&
              Writes("clearRead") == Writes("grow"),
          "built-in writes through script calls");
    Check(Writes("growSecond").Parameter == 1 && Writes("scratch") == Bytecode::HeapWrites{},
          "writes were not mapped through arguments or fresh storage");
    Check(Writes("rebind").Parameter != 0 && !Writes("both").Parameter && Writes("both").Length,
          "incorrect unique receiver after assignment or multiple writes");
    Check(Writes("indirect").Unknown && !Writes("indirect").Parameter,
          "unknown callback retained a callee argument index");
    for (auto Name : {"distinct", "maybeAlias"})
    {
        auto F = Build(Name);
        OptimizeIr(F);
        Check(Count(F, K::CallDirect) == 1 &&
                  Count(F, K::LoadArrayLen) == (std::string_view(Name) == "distinct" ? 1 : 2),
              "cross-call array alias analysis");
    }
    auto ArrayCall = [](const FunctionIR& F) -> const IrNode&
    {
        auto It = std::ranges::find_if(F.Nodes, [](const auto& N)
                                       { return N.Op == K::RuntimeOp && N.Key == unsigned(Op::CallArrayMethod); });
        Check(It != F.Nodes.end(), "missing array method");
        return *It;
    };
    auto Find = Build("findValue");
    OptimizeIr(Find);
    Check(Count(Find, K::LoadArrayLen) == 1 && ArrayCall(Find).Effects == MayCall && ArrayCall(Find).Roots.empty() &&
              !MayCollectOnDirectPath(Find),
          "read-only array query");
    auto Reserve = Build("reserveRead");
    OptimizeIr(Reserve);
    Check(Count(Reserve, K::LoadArrayLen) == 1 && Count(Reserve, K::LoadArrayData) == 2 &&
              (ArrayCall(Reserve).Effects & MayThrow) && !MayCollectOnDirectPath(Reserve),
          "reserve invalidates storage only");
    auto Resize = Build("resized");
    OptimizeIr(Resize);
    Check(ArrayCall(Resize).IsLeafArrayCall() && !MayCollectOnDirectPath(Resize) &&
              Count(Resize, K::LoadArrayLen) == 2 && Count(Resize, K::LoadArrayData) == 2,
          "default resize must invalidate length and storage without a GC point");
    auto Fill = Build("fillWith");
    OptimizeIr(Fill);
    Check(ArrayCall(Fill).IsLeafArrayCall() && (ArrayCall(Fill).Effects & MayDeopt) && !MayCollectOnDirectPath(Fill),
          "explicit fill needs a guarded contract check");
    auto Clear = Build("clearRead");
    OptimizeIr(Clear);
    Check(Count(Clear, K::LoadArrayLen) == 2 && !MayCollectOnDirectPath(Clear), "clear invalidates length");
    auto Slice = Build("sliceRead");
    OptimizeIr(Slice);
    const auto& SliceCall = ArrayCall(Slice);
    Check(Count(Slice, K::LoadArrayLen) == 1 && MayCollectOnDirectPath(Slice) &&
              std::ranges::find(SliceCall.Roots, SliceCall.Inputs[0]) != SliceCall.Roots.end(),
          "allocating array query");
    auto Repeated = Build("repeatRead");
    auto Aliased = Build("aliasWrite");
    OptimizeIr(Repeated);
    OptimizeIr(Aliased);
    Check(Count(Repeated, K::LoadArrayElem) == 1 && Count(Aliased, K::LoadArrayElem) == 2, "array read aliasing");
    auto Independent = Build("fieldsAfterAppend");
    OptimizeIr(Independent);
    Check(Count(Independent, K::LoadSlot) == 1 && Count(Independent, K::ArrayAppend) == 1,
          "append does not change class fields");
    {
        auto Fields = Build("fields");
        OptimizeIr(Fields);
        Check(Count(Fields, K::LoadSlot) == 2, "field value survived an unknown call");
        Reject(Fields,
               [](auto& F)
               {
                   auto A = std::ranges::find(F.Nodes, K::LoadSlot, &IrNode::Op);
                   A->Inputs.push_back(A->Inputs.front()); // Fixed slots have no independently supplied base.
               });
    }
    auto Stride = Build("stride");
    OptimizeIr(Stride);
    Check(Count(Stride, K::I64Cmp) && Count(Stride, K::I64Bin) && Count(Stride, K::F64ToI64Checked) == 0,
          "positive invariant stride was not lowered");
    auto Compact = Build("compactArray");
    auto Related = Build("orderedIndices");
    OptimizeIr(Related);
    Check(!Count(Related, K::GuardBounds) && !Count(Related, K::F64ToI64Checked),
          "did not prove q+k <= p+k on the ordered edge");
    for (auto Name : {"joined", "matchWindow", "growingWindow"})
    {
        auto Window = Build(Name);
        OptimizeIr(Window);
        Check(Count(Window, K::F64ToI64Checked) == 0, Name);
        if (std::string_view(Name) == "growingWindow")
            Check(std::ranges::any_of(Window.Nodes, [](auto& N) { return N.Op == K::GuardBounds && !N.Speculative; }),
                  "hoisted bounds past a possible alias resize");
        if (std::string_view(Name) == "matchWindow")
        {
            Check(std::ranges::none_of(Window.Nodes, [](auto& N) { return N.Op == K::GuardBounds && !N.Speculative; }),
                  "per-iteration bound on guarded window");
            bool Checked = false;
            for (const auto& B : Window.Blocks)
            {
                for (auto V : B.Code)
                {
                    const auto& N = Window.Nodes[V];
                    if (N.Op != K::CounterStart && !N.Speculative)
                        continue;
                    Check(B.End.Edges.size() == 1 && B.End.Edges[0].State != NoId, "missing loop entry");
                    const auto& Expected = Window.States[B.End.Edges[0].State];
                    const auto& Actual = Window.States[N.State];
                    Check(Actual.Stage == Phase::BeforeOp && Actual.Pc == Expected.Pc &&
                              Actual.Function == Expected.Function && Actual.Caller == Expected.Caller,
                          "speculative index exit resumes at the wrong bytecode PC");
                    Checked = true;
                }
            }
            Check(Checked, "missing window entry guards");
        }
    }
    OptimizeIr(Compact);
    auto LoadBool = std::ranges::find(Compact.Nodes, K::LoadArrayElem, &IrNode::Op);
    auto AppendBool = std::ranges::find(Compact.Nodes, K::ArrayAppend, &IrNode::Op);
    Check(LoadBool != Compact.Nodes.end() && LoadBool->Type == Repr::Bool && AppendBool != Compact.Nodes.end() &&
              AppendBool->Elements == ArrayLayout::Bool8 &&
              Compact.Nodes.at(AppendBool->Inputs.at(1)).Op == K::GuardAppendCapacity,
          "compact append and bool load");
    Reject(Compact,
           [](auto& F)
           {
               auto Append = std::ranges::find(F.Nodes, K::ArrayAppend, &IrNode::Op);
               Append->Elements = StorageKind::Float64;
           });
    auto Mutable = Build("mutableArray");
    OptimizeIr(Mutable);
    Check(Count(Mutable, K::LoadArrayData) == 2 && Count(Mutable, K::GuardBounds) == 2,
          "array append failed to kill metadata");
    Reject(Mutable,
           [](auto& IR)
           {
               auto A = std::ranges::find(IR.Nodes, K::LoadArrayElem, &IrNode::Op);
               auto B = std::find_if(std::next(A), IR.Nodes.end(), [](auto& N) { return N.Op == K::LoadArrayElem; });
               B->Inputs[1] = A->Inputs[1];
           });
    auto Dyn = P.Functions.at("dynamicIndex");
    auto& DynBody = *M->Constants[Dyn].Function;
    auto At = std::ranges::find(DynBody.Code, Op::GetIndex, &Instruction::Code) - DynBody.Code.begin();
    IrProfile ArraySite{{{Dyn, static_cast<unsigned>(At)}, {IrSite::Kind::Array, 21}}};
    auto Array = BuildIr(M, Dyn, M->Verification(DynBody), ArraySite);
    OptimizeIr(Array, ArraySite);
    Check(Count(Array, K::GuardShape) == 1 && Count(Array, K::LoadArrayElem) == 1, "monomorphic array guard");
    for (auto Name : {"signedZero", "oversized"})
    {
        auto Loop = Build(Name);
        Check(OptimizeIr(Loop).IntegerCounters == 0, "unsafe induction conversion");
    }
    auto Float = Build("fp");
    OptimizeIr(Float);
    Check(Count(Float, K::F64Neg) == 1 && Count(Float, K::F64Bin) == 1 &&
              std::ranges::any_of(Float.Nodes, [](auto& N) { return N.Op == K::Box && N.CanonicalNaN; }),
          "float sign or NaN boundary");
    Check(!FormatIr(Float).empty(), "missing IR dump");
}
#endif
void BytecodeInput()
{
    Module M;
    auto F = std::make_shared<FunctionPrototype>();
    F->ReturnType = "number";
    F->ParameterCount = F->LocalCount = 1;
    F->MaxRegisters = 2;
    F->ParameterTypes = {"number"};
    F->Defaults.resize(1);
    Builder Code;
    Code.ABC(Op::NumNeg, 1, 0);
    Code.ABC(Op::NumBin, 1, 1, 0, unsigned(Op::Div));
    Code.ABC(Op::Return, 1);
    F->Code = std::move(Code).Finish();
    auto Id = M.AddFunction(F);
    auto Owner = M.FreezeModule();
    auto IR = BuildIr(Owner, Id, Owner->Verification(*Owner->Constants[Id].Function));
    OptimizeIr(IR);
    Check(Count(IR, K::F64Bin) == 1 && Count(IR, K::F64Neg) == 1 && Count(IR, K::GuardNumber) == 0,
          "verified numeric bytecode lowering");
}

void Suite(const char* File)
{
    std::ifstream Input(File, std::ios::binary);
    Check(Input.good(), "cannot open workload");
#if FEATHER_ENABLE_COMPILER
    // Only the workload is lowered to IR. Supply the host signatures it imports.
    auto Program = Compile(
        std::string(std::istreambuf_iterator<char>(Input), {}),
        [](std::string_view Name) -> std::optional<CompiledProgram>
        {
            if (Name == "time")
                return Compile("export def Monotonic():number { return 0; }");
            if (Name == "stdio")
                return Compile("export class Console { static def PrintLine(value:dynamic):void {} }");
            if (Name == "text")
                return Compile("export def Slice(text:string,start:number,count:number):string { return text; }");
            return {};
        });
#else
    std::vector<uint8_t> Bytes(std::istreambuf_iterator<char>(Input), {});
    auto Program = DeserializeProgram(Bytes);
#endif
    auto Owner = Program.Program->FreezeModule();
    auto Profile = MonomorphicSites(*Owner);
    const IrProfile Empty;
    unsigned Functions = 0;
    for (unsigned F = 0; F < Owner->Constants.size(); ++F)
    {
        auto& Body = Owner->Constants[F].Function;
        if (!Body || Body->Code.empty())
            continue;
        try
        {
            for (bool Profiled : {false, true})
            {
                const auto& Sites = Profiled ? Profile : Empty;
                auto IR = BuildIr(Owner, F, Owner->Verification(*Body), Sites);
                Counts Before(IR);
                auto Stats = OptimizeIr(IR, Sites);
                VerifyIr(IR);
                Counts After(IR);
                Structure(IR, Before, Stats, Profiled);
                if (Profiled && (Body->DebugName == "Nbody" || Body->DebugName.find("Advance") != std::string::npos ||
                                 Body->DebugName == "ParticleMethods" || Body->DebugName == "Particles" ||
                                 Body->DebugName == "ForwardCell" || Body->DebugName == "CommitThenDivide" ||
                                 Body->DebugName == "AliasCells" || Body->DebugName == "AcrossIndex" ||
                                 Body->DebugName == "AcrossCall" || Body->DebugName == "Loop"))
                {
                    std::cout << Body->DebugName << " nodes " << Before.Nodes << "->" << After.Nodes << " nonnull "
                              << Before.Guards << "->" << After.Guards << " field-load " << Before.Loads << "->"
                              << After.Loads << " box/unbox " << Before.Boxes << "->" << After.Boxes << " f64 "
                              << After.Floats << " inline " << Stats.CallsInlined << " hoist " << Stats.LoadsHoisted
                              << " hoisted-nonnull " << Stats.GuardsHoisted << " counters " << Stats.IntegerCounters
                              << '\n';
                }
            }
        }
        catch (const std::exception& E)
        {
            throw std::runtime_error(Body->DebugName + " " + E.what());
        }
        ++Functions;
    }
    std::cout << File << " functions=" << Functions << '\n';
}
} // namespace

int RunSsaIrTests(int argc, char** argv)
{
    try
    {
        BytecodeInput();
#if FEATHER_ENABLE_COMPILER
        Check(argc == 4, "expected three workload paths");
        Adversarial();
        {
            auto P = Compile("def join(s: string): string { return s+s+s+s+s; }");
            auto Owner = P.Program->FreezeModule();
            auto Id = P.Functions.at("join");
            auto IR = BuildIr(Owner, Id, Owner->Verification(*Owner->Constants[Id].Function));
            OptimizeIr(IR);
            VerifyIr(IR);
            auto N = std::ranges::find(IR.Nodes, K::ConcatStrings, &IrNode::Op);
            Check(N != IR.Nodes.end() && N->Inputs.size() == 5 && N->State != NoId && !N->Roots.empty() &&
                      (N->Effects & (MayGC | MayThrow)) == (MayGC | MayThrow),
                  "five-part concatenation state");
        }
        TypedContainers();
        ClassCalls();
        CallFrames();
        ObjectEscapes();
        ImportedMethodPredictions();
#if FEATHER_ENABLE_FFI
        ForeignLoop();
#endif
        ArithmeticCallback();
#endif
        for (int I = 1; I < argc; ++I)
            Suite(argv[I]);
    }
    catch (const std::exception& E)
    {
        std::cerr << E.what() << '\n';
        return 1;
    }
    return 0;
}
