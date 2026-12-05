#pragma once
#include <Feather/Runtime.h>

namespace Feather::Bytecode {
enum class Form { ABC, ABx, AsBx };
enum class Role { Zero, Destination, Register, Constant, Boolean, Temporary, String, Numeric, Jump, ShortJump, ConcreteClass, PairDestination, Window, Immediate, Function, Class, Local, ImportedClass, Enum };
enum class Flow { Next, Jump, Branch, Exit };
struct Descriptor {
    Form Layout;
    Role A, B, C;
    std::uint8_t Flags;
    Flow Control;
};

inline constexpr Descriptor Instructions[] = {
    {Form::ABC, Role::Destination, Role::Register, Role::Zero, 0, Flow::Next}, // Move
    {Form::ABx, Role::Destination, Role::Constant, Role::Zero, 0, Flow::Next}, // LoadConst
    {Form::ABC, Role::Destination, Role::Zero, Role::Zero, 0, Flow::Next}, // LoadNull
    {Form::ABC, Role::Destination, Role::Boolean, Role::Zero, 0, Flow::Next}, // LoadBool
    {Form::ABC, Role::Temporary, Role::Temporary, Role::Zero, 0, Flow::Next}, // Clear
    {Form::ABx, Role::Destination, Role::String, Role::Zero, 0, Flow::Next}, // GetGlobal
    {Form::ABx, Role::Register, Role::String, Role::Zero, 0, Flow::Next}, // SetGlobal
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next}, // Add
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next}, // Sub
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next}, // Mul
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next}, // Div
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next}, // Equal
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next}, // NotEqual
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next}, // Less
    {Form::ABC, Role::Destination, Role::Register, Role::Numeric, 0, Flow::Next}, // AddConst
    {Form::ABC, Role::Destination, Role::Register, Role::Numeric, 0, Flow::Next}, // SubConst
    {Form::ABC, Role::Destination, Role::Register, Role::Numeric, 0, Flow::Next}, // MulConst
    {Form::ABC, Role::Destination, Role::Register, Role::Zero, 0, Flow::Next}, // Negate
    {Form::ABC, Role::Destination, Role::Register, Role::Zero, 0, Flow::Next}, // ToByte
    {Form::AsBx, Role::Zero, Role::Jump, Role::Zero, 0, Flow::Jump}, // Jump
    {Form::AsBx, Role::Register, Role::Jump, Role::Zero, 0, Flow::Branch}, // JumpIfFalse
    {Form::AsBx, Role::Register, Role::Jump, Role::Zero, 0, Flow::Branch}, // JumpIfTrue
    {Form::ABC, Role::Register, Role::Register, Role::ShortJump, Instruction::Invert, Flow::Branch}, // BranchLess
    {Form::ABC, Role::Register, Role::Numeric, Role::ShortJump, Instruction::Invert, Flow::Branch}, // BranchLessConst
    {Form::ABC, Role::Register, Role::Register, Role::ShortJump, Instruction::Invert | Instruction::ReleaseA | Instruction::ReleaseB, Flow::Branch}, // BranchEqual
    {Form::ABC, Role::Register, Role::Register, Role::ShortJump, Instruction::Invert | Instruction::ReleaseA | Instruction::ReleaseB, Flow::Branch}, // BranchNotEqual
    {Form::ABC, Role::Destination, Role::Zero, Role::Zero, 0, Flow::Next}, // NewObject
    {Form::ABx, Role::Destination, Role::ConcreteClass, Role::Zero, 0, Flow::Next}, // NewInstance
    {Form::ABC, Role::Destination, Role::Register, Role::String, 0, Flow::Next}, // GetField
    {Form::ABC, Role::Destination, Role::Register, Role::String, Instruction::Discard, Flow::Next}, // SetField
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next}, // GetIndex
    {Form::ABC, Role::Destination, Role::Register, Role::Register, Instruction::Discard, Flow::Next}, // SetIndex
    {Form::ABC, Role::PairDestination, Role::Register, Role::String, Instruction::VirtualOnly, Flow::Next}, // ResolveMethod
    {Form::ABC, Role::Destination, Role::Window, Role::Immediate, Instruction::Discard | Instruction::Tail, Flow::Next}, // Call
    {Form::ABC, Role::Destination, Role::Window, Role::Immediate, Instruction::Discard, Flow::Next}, // CallMethod
    {Form::ABx, Role::Destination, Role::Function, Role::Zero, 0, Flow::Next}, // MethodRef
    {Form::ABx, Role::Destination, Role::Class, Role::Zero, 0, Flow::Next}, // ClassValue
    {Form::ABC, Role::Register, Role::Zero, Role::Zero, 0, Flow::Exit}, // Return
    {Form::ABC, Role::Destination, Role::Local, Role::Zero, 0, Flow::Next}, // LocalRef
    {Form::ABC, Role::Destination, Role::Register, Role::Zero, 0, Flow::Next}, // ReadRef
    {Form::ABC, Role::Register, Role::Register, Role::Zero, 0, Flow::Next}, // WriteRef
    {Form::ABx, Role::Register, Role::String, Role::Zero, 0, Flow::Next}, // CheckType
    {Form::ABx, Role::Destination, Role::String, Role::Zero, 0, Flow::Next}, // MakeCallback
    {Form::ABC, Role::Destination, Role::ImportedClass, Role::Immediate, 0, Flow::Next}, // ForeignFunction
    {Form::ABx, Role::Destination, Role::String, Role::Zero, 0, Flow::Next}, // FfiBind
    {Form::ABC, Role::Register, Role::Zero, Role::Zero, 0, Flow::Exit}, // Throw
    {Form::ABC, Role::Destination, Role::Register, Role::Zero, 0, Flow::Next}, // MakeError
    {Form::ABC, Role::Destination, Role::Numeric, Role::ShortJump, 0, Flow::Branch}, // IncrementBranchLessConst
    {Form::ABC, Role::Destination, Role::Register, Role::Register, UINT8_MAX, Flow::Next}, // GetIndexOffset
    {Form::ABC, Role::Destination, Role::Register, Role::Zero, 0, Flow::Next}, // MinAssign
    {Form::ABC, Role::Zero, Role::Zero, Role::Zero, 0, Flow::Exit}, // ReturnNull
    {Form::ABx, Role::Destination, Role::String, Role::Zero, 0, Flow::Next}, // IsType
    {Form::ABx, Role::Destination, Role::Enum, Role::Zero, 0, Flow::Next}, // EnumValue
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next}, // LessEqual
    {Form::ABC, Role::Window, Role::String, Role::Immediate, Instruction::Discard | Instruction::Tail, Flow::Next}, // CallGlobal
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next}, // Mod
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next}, // BitAnd
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next}, // BitOr
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next}, // BitXor
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next}, // ShiftLeft
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next}, // ShiftRight
    {Form::ABC, Role::Destination, Role::Function, Role::Temporary, 0, Flow::Next}, // MakeClosure
};
inline const Descriptor& Describe(Op Code) {
    const auto Index = static_cast<unsigned>(Code);
    if (Index >= std::size(Instructions)) throw std::invalid_argument("invalid opcode");
    return Instructions[Index];
}
} // namespace Feather::Bytecode
