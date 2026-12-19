#pragma once
#include <Feather/Compiler.h>
#include <fstream>

namespace Feather
{
// A bytecode producer can issue a generic lookup or call on an explicitly dynamic
// argument. Exercise those VM instruction contracts in both native backends.
inline CompiledProgram NativeGuardFixture(const char* SourceFile)
{
    std::ifstream Input(SourceFile);
    if (!Input)
        throw std::runtime_error("cannot read native guard fixture");
    auto P = Compile(std::string(std::istreambuf_iterator<char>(Input), {}));
    auto Body = [&](const char* Name, unsigned Registers, Builder Code)
    {
        auto& F = P.Program->Constants.at(P.Functions.at(Name)).EditFunction();
        auto Location = F.Locations.at(0).Source;
        F.MaxRegisters = Registers;
        F.Code = std::move(Code).Finish();
        F.LocalCount = F.ParameterCount;
        F.LocalVariables.clear();
        F.Locations.clear();
        for (unsigned Pc = 0; Pc < F.Code.size(); ++Pc)
            F.Locations.push_back({Pc, Location});
        F.ProvenResult = false;
    };
    auto Field = [&](const char* Name, const char* Key)
    {
        Builder B;
        auto Id = P.Program->AddString(Key);
        B.ABC(Op::SetField, 1, 0, Id);
        B.ABC(Op::GetField, 2, 0, Id);
        B.ABC(Op::Return, 2);
        Body(Name, 3, std::move(B));
    };
    Field("StoreChild", "child");
    Field("WriteCell", "x");
    Builder Read;
    Read.ABC(Op::GetField, 1, 0, P.Program->AddString("x"));
    Read.ABx(Op::Cast, 1, P.Program->AddType("number"));
    Read.ABC(Op::MulConst, 1, 1, P.Program->AddNumber(2));
    Read.ABC(Op::Return, 1);
    Body("ReadCell", 2, std::move(Read));
    Builder Index;
    Index.ABC(Op::SetIndex, 2, 0, 1);
    Index.ABC(Op::GetIndex, 3, 0, 1);
    Index.ABC(Op::Return, 3);
    Body("StoreAndRead", 4, std::move(Index));
    auto Method = [&](const char* Name, const char* Key, unsigned Args)
    {
        Builder B;
        B.ABC(Op::ResolveMethod, 2, 0, P.Program->AddString(Key));
        if (Args)
            B.ABC(Op::Move, 4, 1);
        B.ABC(Op::CallMethod, 0, 2, Args);
        B.ABC(Op::Return, 0);
        Body(Name, 4 + Args, std::move(B));
    };
    Method("ReadNative", "ReadValue", 0);
    Method("AddResult", "Add", 1);
    Method("PassPredicate", "AcceptPredicate", 1);
    Builder Invoke;
    Invoke.ABC(Op::Move, 2, 0);
    Invoke.ABC(Op::Move, 3, 1);
    Invoke.ABC(Op::Call, 0, 2, 1);
    Invoke.ABC(Op::Return, 0);
    Body("ParseWith", 4, Invoke);
    Body("UncheckedArgument", 4, Invoke);
    // A producer's structural declaration need not describe the executable ABI.
    P.Program->Constants.at(P.Functions.at("MismatchedEntry")).EditFunction().ParameterTypes[0] = "number";
    Body("CallValue", 4, std::move(Invoke));
    Builder Square;
    Square.ABC(Op::Mul, 1, 0, 0);
    Square.ABC(Op::Return, 1);
    Body("SquareValue", 2, std::move(Square));
    Builder Tail;
    Tail.ABx(Op::LoadConst, 2, P.Program->AddNumber(0));
    Tail.ABC(Op::BranchNotEqual, 1, 2, 2);
    Tail.ABx(Op::LoadConst, 2, P.Program->AddNumber(17));
    Tail.ABC(Op::Return, 2);
    Tail.ABC(Op::Move, 3, 0);
    Tail.ABC(Op::Move, 4, 0);
    Tail.ABC(Op::SubConst, 5, 1, P.Program->AddNumber(1));
    Tail.ABC(Op::Call, 2, 3, 2, Instruction::Tail);
    Tail.ABC(Op::Return, 2);
    Body("TailThroughValue", 6, std::move(Tail));
    Builder Scalar;
    Scalar.ABC(Op::ResolveNative, 3, 0, P.Program->AddString("Select"));
    Scalar.ABC(Op::Move, 5, 1);
    Scalar.ABC(Op::Move, 6, 2);
    Scalar.ABx(Op::LoadConst, 7, P.Program->AddNumber(3));
    Scalar.ABC(Op::LoadBool, 8, 0);
    Scalar.ABx(Op::LoadConst, 9, P.Program->AddNumber(5));
    Scalar.ABx(Op::LoadConst, 10, P.Program->AddNumber(7));
    Scalar.ABC(Op::CallScalar, 3, NativeScalarAbi::Encode(6, (1u << 1) | (1u << 4)), 6);
    Scalar.ABC(Op::Return, 3);
    Body("NativeScalarProbe", 11, std::move(Scalar));
    return P;
}
} // namespace Feather
