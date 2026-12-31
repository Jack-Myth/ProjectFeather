#include <Feather/Compiler.h>
#include <Feather/Import.h>
#include "../src/Bytecode/Verifier.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <iostream>

using namespace Feather;

namespace
{
void Check(bool Good, const char* Message)
{
    if (!Good)
        throw std::runtime_error(Message);
}

template <class F> void Reject(F Test)
{
    try
    {
        Test();
    }
    catch (const std::invalid_argument&)
    {
        return;
    }
    throw std::runtime_error("unverified module accepted");
}

const FunctionPrototype& Function(const CompiledProgram& P, const char* Name)
{
    return *P.Program->Constants[P.Functions.at(Name)].Function;
}

Instruction& Site(FunctionPrototype& F, Op Code)
{
    auto It = std::ranges::find(F.Code, Code, &Instruction::Code);
    if (It == F.Code.end())
        throw std::runtime_error("missing expected opcode " + std::to_string(unsigned(Code)));
    return *It;
}

void LiveTemporaries()
{
    FunctionPrototype F;
    F.ReturnType = "dynamic";
    F.MaxRegisters = 70;
    F.LocalCount = 1;
    F.Code = {{Op::LoadBool, 0, 65, {{1, 0}}},
              {Op::Move, 0, 1, {{65, 0}}},
              {Op::JumpIfTrue, 0, 1, {}},
              {Op::Call, 0, 1, {{66, 3}}},
              {Op::Return, 0, 1, {}}};
    F.Code[2].sBx = -2;
    Module M;
    auto V = Bytecode::VerifyFunction(M, F);
    Check(!V.Live(0, 0) && !V.Live(0, 65) && V.Live(2, 65) && !V.Live(3, 65), "loop-carried temporary");
    Check(V.Live(1, 66) && V.Live(1, 69) && !V.Live(3, 1) && V.Live(4, 1), "call window and destination");
    Check(V.EntryClearEnd == 70 && !V.ClearAfterCall, "wide frame entry and consumed window");
    F.Code[4].A = 68;
    V = Bytecode::VerifyFunction(M, F);
    Check(V.ClearAfterCall, "read of consumed argument must see null");

    auto Guarded = std::make_shared<FunctionPrototype>();
    Guarded->ReturnType = "dynamic";
    Guarded->MaxRegisters = 2;
    Guarded->LocalCount = 1;
    Builder B;
    B.ABC(Op::LoadBool, 0, 1);
    B.ABC(Op::Move, 1, 0);
    B.ABx(Op::CheckType, 1, M.AddType("bool"));
    B.ABC(Op::ReturnNull, 0);
    B.ABC(Op::ReturnNull, 0);
    Guarded->Code = std::move(B).Finish();
    Guarded->Handlers.push_back({2, 3, 4, 0, 0});
    M.AddFunction(Guarded);
    M.Validate();
    Bytecode::Specialize(M);
    M.Validate();
    Check(Guarded->Code[1].Code == Op::Move && Guarded->Code[2].Code == Op::CheckType,
          "retained exception boundary lost its input");
}

void ReusedWindows()
{
    auto M = std::make_shared<Module>();
    auto Add = [&](std::vector<Instruction> Code)
    {
        auto F = std::make_shared<FunctionPrototype>();
        F->ReturnType = "dynamic";
        F->MaxRegisters = 70;
        F->Code = std::move(Code);
        return static_cast<uint16_t>(M->AddFunction(F));
    };
    auto Read = Add({{Op::Return, 0, 65, {}}});
    auto Dirty = Add({{Op::LoadBool, 0, 65, {{1, 0}}}, {Op::ReturnNull, 0, 0, {}}});
    auto Entry = Add({{Op::LoadBool, 0, 66, {{1, 0}}}, {Op::CallDirect, 0, 1, {{Read, 0}}}, {Op::Return, 0, 1, {}}});
    auto Suffix = Add({{Op::CallDirect, 0, 1, {{Dirty, 0}}}, {Op::Return, 0, 66, {}}});
    Vm Machine(M);
    Machine.SetJitMode(JitMode::Off);
    Check(Machine.Run(Entry).GetType() == ValueType::Null, "frame entry exposed a stale temporary");
    Check(Machine.Run(Suffix).GetType() == ValueType::Null, "return exposed a callee temporary");
}

void CopyPropagation()
{
    auto P = Compile(R"(
        def forward(n:number):number { return (
            n
        ); }
        def change(n:number):number { return n + (n=2); }
        def join(s:string):string { return s+s+s; }
        def find(s:string):number { return s.IndexOf("a"); }
        def choose(a:number,b:number):number { return a; }
        def pass(n:number):number { return choose(n,n+1); }
    )");
    auto& Find = Function(P, "find");
    Check(std::ranges::none_of(Find.Code, [](const auto& I) { return I.Code == Op::CheckStringReceiver; }),
          "redundant typed string receiver check");
    auto& Forward = Function(P, "forward");
    Check(Forward.Code.size() == 1 && Forward.Code.front().Code == Op::Return && Forward.Code.front().A == 0,
          "redundant temporary copy");
    Vm Machine(P.Program);
    Check(!P.Initialize(Machine).IsError(), "copy test init failed");
    auto Arg = Value::Number(8);
    Check(Machine.Run(P.Functions.at("change"), {Arg}).AsNumber() == 10, "source overwritten before use");
    Check(Machine.Run(P.Functions.at("pass"), {Arg}).AsNumber() == 8, "contiguous call operands");
    Check(Machine.Run(P.Functions.at("join"), {Value::String("abc")}).AsString() == "abcabcabc",
          "contiguous concat operands");
}

void CallProofs()
{
    auto P = DeserializeProgram(SerializeProgram(Compile(R"(
        def even(n:number):bool { if (n==0) { return true; } return odd(n-1); }
        def odd(n:number):bool { if (n==0) { return false; } return even(n-1); }
        def apply(fn:(number)->bool, n:number):bool { return fn(n); }
        def relay(fn:(number)->bool, n:number):bool { return apply(fn,n); }
        def bad(n:number):number { return n; }
        def start(n:number):bool { return relay(@[](k:number):bool { return even(k); },n); }
    )")));
    Check(Function(P, "even").ProvenResult && Function(P, "odd").ProvenResult, "recursive return proof");
    Check(!Function(P, "apply").ProvenResult && !Function(P, "relay").ProvenResult,
          "unverified indirect result leaked through a direct call");
    auto& Relay = Function(P, "relay");
    Check(std::ranges::none_of(Relay.Code, [](auto I) { return I.Code == Op::CheckType; }) &&
              std::ranges::any_of(Relay.Code, [](auto I)
                                  { return I.Code == Op::CallDirect && (I.Flags & Instruction::ArgumentsProven); }),
          "lost callback signature while forwarding");
    Vm M(P.Program);
    Check(!P.Initialize(M).IsError(), "call proof initialization");
    Check(M.Run(P.Functions.at("start"), {Value::Number(6)}).AsBool(), "recursive callback result");
    Check(M.Run(P.Functions.at("relay"), {M.GetGlobal("bad"), Value::Number(1)}).IsError(),
          "host entry skipped callback check");
    auto Changed = *P.Program;
    auto& Base = Changed.Constants[P.Functions.at("odd")].EditFunction();
    auto& Literal = Site(Base, Op::LoadBool);
    Literal = {Op::LoadNull, 0, Literal.A, {}};
    Reject([&] { Changed.Validate(); });
    auto Wrong = *P.Program;
    auto& Forward = Wrong.Constants[P.Functions.at("relay")].EditFunction();
    Forward.ParameterTypes[0] = "dynamic";
    Reject([&] { Wrong.Validate(); });
}

void EnumProofs()
{
    auto P = DeserializeProgram(SerializeProgram(Compile(R"(
        enum Mode { Off = 3, On = 7, Alias = 7 }
        class Box { var mode:Mode; }
        def put(b:Box) { b.mode = Mode.Alias; }
        def get():Mode { return Mode.On; }
        def push(a:Array<Mode>) { a.Add(Mode.Off); }
        def read(n:number):Mode { return n as Mode; }
        def change(byref n:number) { n = 5; }
        def changed():Mode { var n=7; change(byref n); return n as Mode; }
    )")));
    auto HasProof = [&](const char* Name, Op Code)
    {
        return std::ranges::any_of(Function(P, Name).Code,
                                   [&](auto I) { return I.Code == Code && (I.Flags & Instruction::Proven); });
    };
    Check(HasProof("put", Op::StoreSlot) && HasProof("push", Op::ArrayAppend) && Function(P, "get").ProvenResult,
          "enum constant lost its membership proof");
    auto Wrong = *P.Program;
    auto& Body = Wrong.Constants[P.Functions.at("put")].EditFunction();
    auto& Load = Site(Body, Op::LoadConst);
    Load.Bx = Wrong.AddNumber(5);
    Reject([&] { Wrong.Validate(); });
    Vm M(P.Program);
    Check(!P.Initialize(M).IsError(), "enum proof initialization");
    Check(M.Run(P.Functions.at("read"), {Value::Number(5)}).IsError() && M.Run(P.Functions.at("changed")).IsError(),
          "unchecked enum conversion");
}

void FlowProofs()
{
    auto P = Compile(R"(
        class Link<T> {
            var next:Link<T>;
            var data:T;
            def copy(dst:Link<T>,src:Link<T>):void {
                dst.next = src.next;
                dst.data = src.data;
            }
        }
        class Counter {
            var value:number;
            def read():number { return this.value; }
        }
        def read(c:Counter):number {
            if (c == null) { return -1; }
            return c.read() + c.value;
        }
        def reverse(c:Counter):number {
            if (null != c) { return c.value; }
            return 0;
        }
        def twice(c:Counter):number { return c.read() + c.read(); }
        def firstField(c:Counter):number { return c.value + c.read(); }
        def changed(c:Counter):number {
            if (c == null) { return 0; }
            c = null;
            try { return c.value; } catch(e) { return 7; }
        }
        def run():number {
            var a=Link<number>(); var b=Link<number>();
            a.data=12; a.next=a; b.copy(b,a);
            var c=Counter(); c.value=3;
            return b.data + b.next.data + read(c) + read(null) + reverse(c) + twice(c) + changed(c);
        }
    )");
    auto& M = *P.Program;
    auto Link = std::ranges::find(M.Classes, "Link", &ClassLayout::Name);
    Check(Link != M.Classes.end(), "missing generic class");
    auto Copy = Link->Methods.at("copy");
    const auto& Code = M.Constants[Copy].Function->Code;
    Check(std::ranges::count(Code, Op::CheckType, &Instruction::Code) == 2, "generic field rechecked after projection");
    Check(std::ranges::count_if(Code,
                                [](auto I) { return I.Code == Op::StoreSlot && (I.Flags & Instruction::Proven); }) == 2,
          "generic field lost its argument identity");
    auto Guards = [&](const char* Name)
    {
        return std::ranges::count(Function(P, Name).Code, Op::CheckNonNull, &Instruction::Code);
    };
    Check(!Guards("read") && !Guards("reverse") && Guards("twice") == 1, "lost non-null proof");
    Check(!Guards("firstField") &&
              std::ranges::any_of(Function(P, "firstField").Code, [](auto I)
                                  { return I.Code == Op::LoadSlot && (I.Flags & Instruction::CheckReceiver); }),
          "checked field access lost its non-null proof");
    auto Wrong = M;
    auto& Body = Wrong.Constants[P.Functions.at("reverse")].EditFunction();
    auto Test = std::ranges::find_if(Body.Code,
                                     [](auto I) { return I.Code == Op::BranchEqual || I.Code == Op::BranchNotEqual; });
    Check(Test != Body.Code.end(), "missing null test");
    Test->Flags ^= Instruction::Invert;
    Reject([&] { Wrong.Validate(); });
    auto Unsafe = M;
    auto& Store = Site(Unsafe.Constants[Copy].EditFunction(), Op::StoreSlot);
    Store.A = 0; // Erased receiver has no proof of the required application.
    Reject([&] { Unsafe.Validate(); });
    auto Loaded = DeserializeProgram(SerializeProgram(P));
    Vm Machine(Loaded.Program);
    Check(!Loaded.Initialize(Machine).IsError(), "generic test initialization");
    bool Jit = Machine.GetJitMode() != JitMode::Off;
    for (auto Mode : {JitMode::Off, JitMode::Eager})
    {
        if (Mode == JitMode::Eager && !Jit)
            continue;
        Machine.SetJitMode(Mode);
        auto V = Machine.Run(Loaded.Functions.at("run"));
        Check(!V.IsError() && V.AsNumber() == 45, "incorrect branch or generic copy");
    }
}

void InvalidPrograms()
{
    auto Source = Compile(R"(
        export class Box { var x: number; def Hit(y: number): number { return this.x; } }
        def read(b: Box): number { return b.x; }
        def hit(b: Box): number { return b.Hit(3); }
        def concat(n: number, s: string): string { return s + s + s; }
        def pair(s: string): string { return s + s; }
        def octet(s: string): byte { return s.ByteAt(0); }
        def size(n:number, s:string):number { return s.Length; }
        def search(n:number, s:string):bool { return s.StartsWith("x"); }
        def square(n: number): number { return n*n; }
        def append() { var flags:Array<bool>=[]; flags.Add(true); }
        def replace(flags:Array<bool>) { flags[0] = false; }
        def resize(n:number, flags:Array<bool>) { flags.SetLength(n); }
        def call(): number { return square(4); }
        def write(byref n: number) { n = 1; }
    )");
    auto Change = [&](const char* Name, auto Edit)
    {
        auto M = std::make_shared<Module>(*Source.Program);
        auto& F = M->Constants[Source.Functions.at(Name)].EditFunction();
        Edit(F);
        Reject([&] { M->Validate(); });
        Reject([&] { Vm Machine(M); });
    };
    Check(std::ranges::count(Function(Source, "pair").Code, Op::Add, &Instruction::Code) == 1, "pair concat path");
    Change("square", [](auto& F) { F.ParameterTypes.clear(); });
    Change("square", [](auto& F) { F.ParameterTypes[0].clear(); });
    Change("square", [](auto& F) { F.ReturnType.clear(); });
    Change("square",
           [](auto& F)
           {
               Check(F.ProvenResult, "missing verified numeric result");
               Site(F, Op::NumBin) = {Op::LoadBool, 0, Site(F, Op::NumBin).A, {{1, 0}}};
           });
    Change("concat",
           [](auto& F)
           {
               auto& I = Site(F, Op::ConcatStrings);
               Check(I.BC.C == 3, "concat arity");
               I.BC.C = 1;
           });
    Change("concat", [](auto& F) { Site(F, Op::ConcatStrings).BC.B = 0; });
    Change("concat", [](auto& F) { Site(F, Op::ConcatStrings).BC.B = F.MaxRegisters - 1; });
    Change("size", [](auto& F) { Site(F, Op::StringLength).BC.B = 0; });
    Change("search",
           [](auto& F)
           {
               auto Receiver = Site(F, Op::CallStringMethod).BC.B;
               auto It = std::ranges::find_if(F.Code, [&](auto I) { return I.Code == Op::Move && I.A == Receiver; });
               Check(It != F.Code.end(), "missing string receiver");
               It->BC.B = 0;
           });
    Change("octet",
           [](auto& F)
           {
               auto& I = Site(F, Op::StringByteAt);
               I.BC.C = I.BC.B;
           });
    Change("octet",
           [](auto& F)
           {
               auto& I = Site(F, Op::StringByteAt);
               I.BC.B = I.BC.C;
           });
    Change("append",
           [](auto& F)
           {
               auto& Append = Site(F, Op::ArrayAppend);
               Check(Append.Flags == Instruction::Proven, "missing append element proof");
               Append.BC.B = Append.A;
           });
    Change("resize", [](auto& F) { Site(F, Op::CallArrayMethod).Flags = 3; });
    Change("resize",
           [](auto& F)
           {
               auto Self = Site(F, Op::CallArrayMethod).BC.B;
               auto It = std::ranges::find_if(F.Code, [&](auto I) { return I.Code == Op::Move && I.A == Self; });
               Check(It != F.Code.end(), "missing array receiver");
               It->BC.B = 0;
           });
    Change("replace",
           [](auto& F)
           {
               auto& Set = Site(F, Op::ArraySet);
               Check(Set.Flags == Instruction::Proven, "missing array store proof");
               Set.A = Set.BC.B;
           });
    Change("square", [](auto& F) { F.ParameterTypes[0] = "dynamic"; });
    Change("square", [](auto& F) { Site(F, Op::NumBin).Flags = 255; });
    Change("read", [](auto& F) { Site(F, Op::LoadSlot).BC.C = UINT16_MAX; });
    Change("read", [](auto& F) { Site(F, Op::LoadSlot).Flags = 0; });
    Change("read", [](auto& F) { F.ParameterTypes[0] = "dynamic"; });
    Change("square", [](auto& F) { Site(F, Op::NumBin).Code = Op::NumCmp; });
    Change("hit", [](auto& F) { Site(F, Op::CallVirtual).BC.B = UINT16_MAX; });
    Change("call", [](auto& F) { Site(F, Op::CallDirect).BC.B = UINT16_MAX; });
    Change("call", [](auto& F) { Site(F, Op::LoadConst) = {Op::LoadBool, 0, Site(F, Op::LoadConst).A, {{1, 0}}}; });
    Change("write",
           [](auto& F)
           {
               auto& I = Site(F, Op::LoadConst);
               I = {Op::LoadBool, 0, I.A, {}};
           });
    {
        auto M = *Source.Program;
        auto& Box = M.Classes.front();
        M.Constants[Box.Methods.at("Hit")].EditFunction().ParameterTypes[1] = "bool";
        Reject([&] { M.Validate(); });
    }
    auto Bytes = SerializeProgram(Source);
    auto Encoded = std::bit_cast<std::array<std::uint8_t, 8>>(
        *std::ranges::find(Function(Source, "square").Code, Op::NumBin, &Instruction::Code));
    auto Found = std::search(Bytes.begin(), Bytes.end(), Encoded.begin(), Encoded.end());
    Check(Found != Bytes.end(), "missing numeric instruction on wire");
    Found[1] = 255;
    Reject([&] { DeserializeProgram(Bytes); });

    Module M;
    auto N = M.AddNumber(3);
    auto F = std::make_shared<FunctionPrototype>();
    F->ReturnType = "dynamic";
    F->MaxRegisters = 65536;
    F->LocalCount = 2;
    Builder B;
    B.ABx(Op::LoadConst, 0, N);
    B.ABC(Op::LoadBool, 1, 1);
    B.AsBx(Op::JumpIfTrue, 1, 1);
    B.ABC(Op::LoadNull, 0);
    B.ABC(Op::Throw, 1);
    B.ABC(Op::NumNeg, 2, 0);
    B.ABC(Op::Return, 2);
    F->Code = std::move(B).Finish();
    F->Handlers.push_back({4, 5, 5, 1, 0});
    M.AddFunction(F);
    Reject([&] { M.Validate(); });
    F->Code[3] = F->Code.front();
    M.Validate();
    auto V = Bytecode::VerifyFunction(M, *F);
    Check(V.Blocks.back().Entry->at(0).Tag == Bytecode::Kind::Number && V.Blocks.back().Entry->size() <= 4,
          "incorrect sparse catch state");
    F->Handlers[0].CatchLocal = 0;
    Reject([&] { M.Validate(); });
}

void Imports()
{
    auto Library = Compile(R"(
        export class Base { var z:number; def Z():number{return 1;} def A():number{return this.z;} }
        export def update(b:Base,n:number=3):number { b.z=n; return b.A(); }
    )");
    auto Root = Compile(R"(
        import lib from "./lib";
        class Derived : lib.Base { var a:number; override def A():number { return this.z + 2; } }
        def work():number { var d=Derived(); d.a=99; return lib.update(d); }
        def proxy():number { return lib.update(null); }
        def replacement(b:lib.Base,n:number=3):number { return 38+n; }
        def wrong(b:lib.Base,n:number=3):bool { return true; }
        def required(b:lib.Base,n:number):number { return n; }
    )",
                        [&](std::string_view) { return Library; });
    auto Loaded = DeserializeProgram(SerializeProgram(Root));
    Vm M(Loaded.Program);
    Library.LoadInto(M, "lib");
    RegisterModuleImport(M, [&](auto, auto) { return M.GetModuleNamespace("lib"); });
    Check(!Library.InitializeModule(M, "lib").IsError() && !Loaded.Initialize(M).IsError(), "import binding failed");
    Check(M.Run(Loaded.Functions.at("work")).AsNumber() == 5, "cross-module field and method prefixes");
    const auto& Code = Function(Loaded, "work").Code;
    Check(std::ranges::any_of(Code, [](auto& I) { return I.Code == Op::LoadImport; }), "missing bound import load");
    Vm Proxy(Loaded.Program);
    auto Object = Proxy.AddToRoot(Value::FromScript(Proxy.CreateScriptObject()));
    const auto Key = Value::String("update");
    RegisterModuleImport(Proxy,
                         [&](auto, auto)
                         {
                             Object.Get().AsScriptObject()->SetRaw(Key, Proxy.GetGlobal("replacement"));
                             return Object.Get();
                         });
    Check(!Loaded.Initialize(Proxy).IsError(), "declared proxy rejected");
    Check(Object.Get().AsScriptObject()->SetRaw(Key, Proxy.GetGlobal("wrong")).IsError(), "host replaced fixed export");
    Check(!Object.Get().AsScriptObject()->SetRaw(Value::String("data"), Value::Number(2)).IsError(), "data frozen");
    Reject([&] { Proxy.SetGlobal("lib", Value{}); });
    Proxy.CollectGarbage();
    Check(Proxy.Run(Loaded.Functions.at("proxy")).AsNumber() == 41, "bound import proxy call");
    for (auto Bad : {"", "wrong", "required"})
    {
        Vm Other(Loaded.Program);
        RegisterModuleImport(Other,
                             [&](auto, auto)
                             {
                                 auto* O = Other.CreateScriptObject();
                                 if (*Bad)
                                     O->SetRaw(Key, Other.GetGlobal(Bad));
                                 return Value::FromScript(O);
                             });
        bool Failed = false;
        try
        {
            Failed = Loaded.Initialize(Other).IsError();
        }
        catch (const std::runtime_error& E)
        {
            Failed = std::string_view(E.what()).find("lib.update") != std::string_view::npos;
        }
        Check(Failed, "invalid module passed initialization");
    }

    auto Math = Compile("export def step(x:number):number { return x+1; }");
    auto User = Compile(R"(
        import math;
        def plus(x:number):number { return math.step(x)+2; }
        def run():number { var f=math.step; return f(10); }
        def choose(local:bool):number {
            var f=math.step;
            if (local) { f=plus; }
            return f(10);
        }
    )",
                        [&](auto) { return Math; });
    auto& Body = Function(User, "plus");
    auto& Alias = Function(User, "run");
    Check(Alias.ProvenResult &&
              std::ranges::any_of(Alias.Code, [](auto I)
                                  { return I.Code == Op::Call && (I.Flags & Instruction::ArgumentsProven); }),
          "first-class import lost its call proof");
    auto Forged = *User.Program;
    auto& Load = Site(Forged.Constants[User.Functions.at("plus")].EditFunction(), Op::LoadImport);
    Load = {Op::LoadNull, 0, Load.A, {}};
    Reject([&] { Forged.Validate(); });
    auto Mixed = *User.Program;
    auto& Call = Site(Mixed.Constants[User.Functions.at("choose")].EditFunction(), Op::Call);
    Check(!(Call.Flags & Instruction::ArgumentsProven), "branch retained a stale import identity");
    Call.Flags |= Instruction::ArgumentsProven;
    Reject([&] { Mixed.Validate(); });
    Check(Body.ProvenResult && std::ranges::none_of(Body.Code, [](auto I) { return I.Code == Op::CheckType; }) &&
              std::ranges::any_of(Body.Code, [](auto I)
                                  { return I.Code == Op::Call && (I.Flags & Instruction::ArgumentsProven); }),
          "import lost verified parameters or result");
    Vm Consumer(User.Program);
    Math.LoadInto(Consumer, "math");
    RegisterModuleImport(Consumer, [&](auto, auto) { return Consumer.GetModuleNamespace("math"); });
    Check(!Math.InitializeModule(Consumer, "math").IsError() && !User.Initialize(Consumer).IsError() &&
              Consumer.Run(User.Functions.at("run")).AsNumber() == 11,
          "first-class imported function");
    for (bool Local : {false, true})
    {
        Check(Consumer.Run(User.Functions.at("choose"), {Value::Bool(Local)}).AsNumber() == (Local ? 13 : 11),
              "local callback reassignment ignored");
    }
}

void DiamondImports()
{
    auto D = Compile(R"(
        export class Item { def Hit():number {return 7;} def Other():Unused {return null;} }
        export class Unused {}
        export def unused():number {return 0;}
    )");
    DeclarationResolver Leaf = [&](auto)
    {
        return D;
    };
    auto B = Compile(R"(import d from "./d"; export def make():d.Item {return d.Item();})", Leaf);
    auto C = Compile(R"(import d from "./d"; export def read(x:d.Item):number {return x.Hit();})", Leaf);
    auto Root = Compile(R"(
        import b from "./b"; import c from "./c";
        import one from "./d"; import two from "./d";
        def use(f:(two.Item)->number, x:one.Item):number { return f(x); }
        def check():number {
            var x:one.Item = b.make();
            var callback = two.Item.Hit;
            if (!(x is two.Item)) {return 0;}
            return callback.Invoke(x as two.Item) + c.read(x);
        }
    )",
                        [&](auto Path) { return Path == "./b"   ? B
                                                : Path == "./c" ? C
                                                                : D; });
    Check(Root.Program->Classes.size() == 1 && Root.Program->Classes[0].DefinitionName == "Item",
          "diamond retained duplicate or unused classes");
    Check(Root.Program->ImportedFunctions.size() == 2 && Root.Program->Classes[0].MethodReferences.size() == 1,
          "imported function or method reference was not demand driven");
    Check(!Root.Program->Classes[0].Methods.contains("Other"), "unused imported method retained");
    for (const auto& [Name, Id] : Root.Program->Classes[0].Methods)
        Check(Root.Program->Constants.at(Id).Type == Constant::Kind::ImportedMethod &&
                  Root.Program->Constants.at(Id).Function->Code.empty(),
              "executable import forwarder");
    auto Loaded = DeserializeProgram(SerializeProgram(Root));
    auto Symbols = SerializeSymbols(Loaded);
    Check(Symbols.size() == 36, "empty symbol table grew with the function count");
    AttachSymbols(Loaded, Symbols);
    Vm M(Loaded.Program);
    D.LoadInto(M, "./d");
    B.LoadInto(M, "./b");
    C.LoadInto(M, "./c");
    RegisterModuleImport(M, [&](auto, auto Path) { return M.GetModuleNamespace(std::string(Path)); });
    Check(!D.InitializeModule(M, "./d").IsError() && !B.InitializeModule(M, "./b").IsError() &&
              !C.InitializeModule(M, "./c").IsError() && !Loaded.Initialize(M).IsError(),
          "diamond linking");
    Check(M.Run(Loaded.Functions.at("check")).AsNumber() == 14, "diamond method reference or virtual dispatch");
    auto Class = M.GetModuleNamespace("./d").AsNativeObject()->GetMember(Value::String("Item"));
    auto Invoke =
        Class.AsNativeObject()->GetMember(Value::String("Hit")).AsNativeObject()->GetMember(Value::String("Invoke"));
    auto X = M.AddToRoot(M.Call(Class, {}));
    Check(M.Run(Loaded.Functions.at("use"), {Invoke, X.Get()}).AsNumber() == 7,
          "dynamically acquired method reference lost its callback signature");
    auto Native = CompileNativeDeclarations(
        "// Feather native 00112233445566778899aabbccddeeff\nexport class Box { def Get():number {} }");
    Check(Native.Program->Classes.front().Signature->Methods.contains("Get") &&
              std::ranges::count(Native.Program->Constants, Constant::Kind::Function, &Constant::Type) == 1,
          "native method emitted executable code");
}

void Execution()
{
    auto P = Compile(R"(
        interface I { def Hit(n:number):number; }
        def reference(x:I):number { return I.Hit.Invoke(x, 2); }
        class Base : I {
            var z:number;
            def Z():number {return 1;}
            def Hit(n:number):number {this.z = this.z + n; return this.z;}
        }
        class Derived : Base {
            var a:number;
            override def Hit(n:number):number {this.a = n; return super.Hit(n+1);}
        }
        class PrivateTarget {
            private def Hidden(n:number):number {return n;}
            static def Call(p:PrivateTarget):number {return p.Hidden(side());}
        }
        var effects = 0;
        def side():number {effects=effects+1;return 1;}
        def nullPrivate():number {
            try {PrivateTarget.Call(null);} catch(e) {return effects;}
            return -1;
        }
        class Box<T> {var item:T;}
        class Numbers : Box<number> {}
        def make():Base { return Derived(); }
        def replace(items:Array<Base>):number { items[0] = Derived(); return 5; }
        def order():number {
            var old = Base();
            var items:Array<Base> = [old];
            var result = items[0].Hit(replace(items));
            var target:I = items[0];
            return result * 100 + old.z * 10 + target.Hit(1);
        }
        def project():number { var n=Numbers(); n.item = 7; return n.item; }
        def flags():bool { var a:Array<bool>=[]; a.Add(true); a[0]=false; return a[0]; }
        def count(a:Array<Base>):number { return a.Length + a[0].z; }
        def accumulate(item:Base):void { item.z += item.z; }
        def increment(n:number, k:number):number { n += k; return n; }
        def inclusive(n:number, k:number):bool { if (n <= k) { return true; } return false; }
        def inside(n:number, k:number):bool {
            if (!(n < 0 || n >= k) && k > 0) { return true; }
            return false;
        }
        def indexed(a:Array<bool>, n:number):bool { if (a == null) { return false; } return a[n - 1]; }
        def negate(n:number):number { return -n; }
        def bytes(n:byte,m:number):number {return n+m;}
        def less(n:number,m:number):bool {return n<m;}
        def identity(s: string): string { return "" + s + ""; }
        def debug(n:number):number {var v=n; return v*n;}
    )");
    auto Loaded = DeserializeProgram(SerializeProgram(P));
    AttachSymbols(Loaded, SerializeSymbols(P));
    Vm M(Loaded.Program);
    Loaded.Initialize(M);
    auto Run = [&](const char* Name, std::vector<Value> Args = {})
    {
        return M.Run(Loaded.Functions.at(Name), Args);
    };
    auto LongPart = Value::String(std::string(64, 'x'));
    auto Identity = Run("identity", {LongPart});
    Check(Identity.AsString() == LongPart.AsString(), "single nonempty part lost its storage");
    auto& Updates = Function(Loaded, "accumulate").Code;
    Check(std::ranges::count(Updates, Op::CheckNonNull, &Instruction::Code) == 0 &&
              std::ranges::count_if(Updates,
                                    [](auto I)
                                    {
                                        return (I.Code == Op::LoadSlot || I.Code == Op::StoreSlot) &&
                                               (I.Flags & Instruction::CheckReceiver);
                                    }) == 1,
          "compound update must check the receiver on the first field access only");
    auto& Increment = Function(Loaded, "increment").Code;
    Check(std::ranges::none_of(Increment, [](auto I) { return I.Code == Op::Move; }),
          "arithmetic assignment used a redundant register");
    const auto& Indexed = Function(Loaded, "indexed").Code;
    Check(std::ranges::none_of(Indexed, [](auto I) { return I.Code == Op::Move && I.BC.B == 0; }),
          "removed receiver check kept the array copy live");
    const auto& Inside = Function(Loaded, "inside").Code;
    Check(std::ranges::count_if(Inside, [](auto I)
                                { return I.Code == Op::BranchLess || I.Code == Op::BranchLessConst; }) == 3 &&
              std::ranges::none_of(
                  Inside,
                  [](auto I) { return I.Code == Op::NumCmp || I.Code == Op::JumpIfTrue || I.Code == Op::JumpIfFalse; }),
          "short-circuit condition materialized a comparison");
    for (double N : {-1., 0., 2., 3., double(NAN)})
        Check(Run("inside", {Value::Number(N), Value::Number(3)}).AsBool() == !(N < 0 || N >= 3),
              "negated comparison changed unordered semantics");
    auto& Inclusive = Function(Loaded, "inclusive").Code;
    Check(std::ranges::any_of(Inclusive,
                              [](auto I) { return I.Code == Op::BranchLess && (I.Flags & Instruction::Inclusive); }),
          "ordered condition materialized a boolean");
    Check(!Run("flags").AsBool(), "typed array writes");
    const auto& Flags = Function(Loaded, "flags").Code;
    for (auto O : {Op::NewArray, Op::ArrayAppend, Op::ArraySet, Op::ArrayGet})
        Check(std::ranges::find(Flags, O, &Instruction::Code) != Flags.end(), "missing typed array operation");
    const auto& Count = Function(Loaded, "count").Code;
    Check(std::ranges::find(Count, Op::ArrayLength, &Instruction::Code) != Count.end(), "missing array length");
    const auto Read = std::ranges::find(Count, Op::ArrayGet, &Instruction::Code);
    Check(Read != Count.end() && std::none_of(Read, Count.end(), [](auto I) { return I.Code == Op::CheckType; }),
          "array read lost its verified class");
    auto& Replace = Function(Loaded, "replace");
    Check(std::ranges::any_of(Replace.Code,
                              [](auto I) { return I.Code == Op::ArraySet && (I.Flags & Instruction::Proven); }),
          "derived array element store lost its static proof");
    auto ArrayEntry = Bytecode::VerifyFunction(*Loaded.Program, Replace).Blocks.front().Entry->at(0);
    Check(ArrayEntry.Tag == Bytecode::Kind::Contract && Loaded.Program->TypeName(ArrayEntry.Id) == "Array",
          "erased generic parameter lost its raw declaration");
    Vm Other(Loaded.Program);
    Loaded.Initialize(Other);
    auto Local = M.AddToRoot(Run("make"));
    auto Foreign = Other.AddToRoot(Other.Run(Loaded.Functions.at("make")));
    const auto* LocalOwner = Local.Get().AsScriptObject()->GetClassModule();
    Check(LocalOwner->Accepts("Base", Local.Get()) && !LocalOwner->Accepts("Base", Foreign.Get()),
          "same-named class was accepted across VM instances");
    Check(Run("nullPrivate").AsNumber() == 0, "private null receiver evaluated arguments");
    Check(Run("order").AsNumber() == 552, "receiver evaluation or virtual dispatch");
    auto& Interface = *std::ranges::find(Loaded.Program->Classes, "I", &ClassLayout::Name);
    const auto& InterfaceCall = Loaded.Program->Constants.at(Interface.MethodReferences.at("Hit")).Function->Code;
    auto Tail = std::ranges::find(InterfaceCall, Op::CallVirtual, &Instruction::Code);
    Check(Tail != InterfaceCall.end() && (Tail->Flags & Instruction::Tail), "interface wrapper lost virtual tail call");
    Check(Run("project").AsNumber() == 7, "generic field projection");
    Check(std::signbit(Run("negate", {Value::Number(0)}).AsNumber()), "negative zero");
    Check(std::isnan(Run("negate", {Value::Number(NAN)}).AsNumber()), "canonical NaN");
    Check(Run("bytes", {Value::Byte(255), Value::Number(1)}).AsNumber() == 256, "byte promotion");
    Check(!Run("less", {Value::Number(NAN), Value::Number(INFINITY)}).AsBool(), "unordered comparison");
    for (auto [Name, O] : {std::pair{"negate", Op::NumNeg}, {"bytes", Op::ByteToNum}, {"less", Op::NumCmp}})
    {
        const auto& Code = Function(Loaded, Name).Code;
        Check(std::ranges::find(Code, O, &Instruction::Code) != Code.end(), "typed instruction was not emitted");
    }
#if FEATHER_ENABLE_DEBUGGER
    struct Debug final : VmDebugController
    {
        unsigned Pc;
        bool Rejected = false;

        void OnError(const VmDebugContext&, const Value&, DebugErrorOrigin) override
        {
        }

        void OnExecutionFinished(bool) override
        {
        }

        void OnSafePoint(const VmDebugContext& C) override
        {
            if (C.GetFrame(0).Pc != Pc)
                return;
            try
            {
                C.SetLocal(0, 1, Value::String("wrong"));
            }
            catch (const std::invalid_argument&)
            {
                Rejected = true;
            }
        }
    };

    auto Hook = std::make_shared<Debug>();
    auto& Code = Function(Loaded, "debug").Code;
    Hook->Pc = static_cast<unsigned>(std::ranges::find(Code, Op::NumBin, &Instruction::Code) - Code.begin());
    M.SetDebugController(Hook);
    Check(Run("debug", {Value::Number(3)}).AsNumber() == 9 && Hook->Rejected, "debugger invalidated numeric proof");
#endif
    auto Invalid = *P.Program;
    auto& Derived = *std::ranges::find(Invalid.Classes, "Derived", &ClassLayout::Name);
    auto Target = Derived.Methods.at("Hit");
    Derived.Methods.at("Hit") = P.Functions.at("negate");
    Reject([&] { Invalid.Validate(); });
    Derived.Methods.at("Hit") = Target;
    Derived.InheritedFields = 0;
    Reject([&] { Invalid.Validate(); });
    Derived.InheritedFields = 1;
    Derived.DeclaredMethods.front().Override = false;
    Reject([&] { Invalid.Validate(); });
}

void CastConversions()
{
    auto P = DeserializeProgram(SerializeProgram(Compile(R"(
        class Widget {}
        def Test(): bool {
            if ((123 as string) != "123") { return false; }
            if ((3.5 as string) != "3.5") { return false; }
            if ((byte(65) as string) != "65") { return false; }
            if ((true as string) != "true") { return false; }
            if ((false as string) != "false") { return false; }
            if ((null as string) != "") { return false; }

            if ((byte(42) as number) != 42) { return false; }
            if (("12.5" as number) != 12.5) { return false; }
            if ((42 as byte) != byte(42)) { return false; }
            if (("255" as byte) != byte(255)) { return false; }

            if ((null as bool) != false) { return false; }
            if ((0 as bool) != false) { return false; }
            if ((1 as bool) != true) { return false; }
            if ((-5 as bool) != true) { return false; }
            if ((byte(0) as bool) != false) { return false; }
            if ((byte(1) as bool) != true) { return false; }
            if ((Widget() as bool) != true) { return false; }
            if (("" as bool) != false) { return false; }
            if (("false" as bool) != false) { return false; }
            if (("ok" as bool) != true) { return false; }

            var badNum = false;
            try { var x = "abc" as number; } catch (e) { badNum = true; }
            if (!badNum) { return false; }

            var badByte = false;
            try { var b = 300 as byte; } catch (e) { badByte = true; }
            if (!badByte) { return false; }

            var badStr = false;
            try { var s = Widget() as string; } catch (e) { badStr = true; }
            if (!badStr) { return false; }

            var badClass = false;
            var d: dynamic = 123;
            try { var w = d as Widget; } catch (e) { badClass = true; }
            return badClass;
        }
    )")));
    Vm M(P.Program);
    Check(!P.Initialize(M).IsError(), "cast test init failed");
    for (int I = 0; I < 100; ++I)
    {
        auto Result = M.Run(P.Functions.at("Test"));
        Check(!Result.IsError() && Result.AsBool(), "explicit as cast conversions failed");
    }
}
} // namespace

int RunTypedBytecodeTests(int, char**)
{
    try
    {
        LiveTemporaries();
        ReusedWindows();
        CopyPropagation();
        CallProofs();
        EnumProofs();
        FlowProofs();
        InvalidPrograms();
        Execution();
        Imports();
        DiamondImports();
        CastConversions();
    }
    catch (const std::exception& E)
    {
        std::cerr << E.what() << '\n';
        return 1;
    }
    return 0;
}
