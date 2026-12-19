// 字节码指令编码格式（ABC/ABx/AsBx）、操作数语义角色、控制流类型与静态指令描述符表。
#pragma once
#include <Feather/Runtime.h>

namespace Feather::Bytecode
{
// 指令二进制布局：ABC（三操作数）、ABx（无符号 32 位扩展）、AsBx（有符号 32 位偏移）。
enum class Form
{
    ABC,
    ABx,
    AsBx
};
// 操作数在验证器与序列化中的语义角色。
enum class Role
{
    Zero,
    Destination,
    Register,
    Constant,
    Boolean,
    Temporary,
    String,
    Numeric,
    Jump,
    ShortJump,
    ConcreteClass,
    PairDestination,
    Window,
    Immediate,
    Function,
    Class,
    Local,
    ImportedClass,
    Enum,
    Type,
    FieldRef,
    MethodRef,
    ImportRef
};
// 指令执行后的基本控制流转移类别。
enum class Flow
{
    Next,
    Jump,
    Branch,
    Exit
};

// 单条操作码的静态元数据，包含布局、三操作数角色、允许标志位掩码与控制流类别。
struct Descriptor
{
    Form Layout;
    Role A, B, C;
    std::uint8_t Flags;
    Flow Control;
};

// 与 Op 枚举一一对应的全局指令描述符表，供验证器、构建器与序列化器查询。
inline constexpr Descriptor Instructions[] = {
    {Form::ABC, Role::Destination, Role::Register, Role::Zero, 0, Flow::Next},     // Move
    {Form::ABx, Role::Destination, Role::Constant, Role::Zero, 0, Flow::Next},     // LoadConst
    {Form::ABC, Role::Destination, Role::Zero, Role::Zero, 0, Flow::Next},         // LoadNull
    {Form::ABC, Role::Destination, Role::Boolean, Role::Zero, 0, Flow::Next},      // LoadBool
    {Form::ABx, Role::Destination, Role::String, Role::Zero, 0, Flow::Next},       // GetGlobal
    {Form::ABx, Role::Register, Role::String, Role::Zero, 0, Flow::Next},          // SetGlobal
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next}, // Add
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next}, // Sub
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next}, // Mul
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next}, // Div
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next}, // Equal
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next}, // NotEqual
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next}, // Less
    {Form::ABC, Role::Destination, Role::Register, Role::Numeric, 0, Flow::Next},  // AddConst
    {Form::ABC, Role::Destination, Role::Register, Role::Numeric, 0, Flow::Next},  // SubConst
    {Form::ABC, Role::Destination, Role::Register, Role::Numeric, 0, Flow::Next},  // MulConst
    {Form::ABC, Role::Destination, Role::Register, Role::Zero, 0, Flow::Next},     // Negate
    {Form::ABC, Role::Destination, Role::Register, Role::Zero, 0, Flow::Next},     // ToByte
    {Form::AsBx, Role::Zero, Role::Jump, Role::Zero, 0, Flow::Jump},               // Jump
    {Form::AsBx, Role::Register, Role::Jump, Role::Zero, 0, Flow::Branch},         // JumpIfFalse
    {Form::AsBx, Role::Register, Role::Jump, Role::Zero, 0, Flow::Branch},         // JumpIfTrue
    {Form::ABC, Role::Register, Role::Register, Role::ShortJump, Instruction::Invert | Instruction::Inclusive,
     Flow::Branch}, // BranchLess
    {Form::ABC, Role::Register, Role::Numeric, Role::ShortJump, Instruction::Invert | Instruction::Inclusive,
     Flow::Branch},                                                                                   // BranchLessConst
    {Form::ABC, Role::Register, Role::Register, Role::ShortJump, Instruction::Invert, Flow::Branch},  // BranchEqual
    {Form::ABC, Role::Register, Role::Register, Role::ShortJump, Instruction::Invert, Flow::Branch},  // BranchNotEqual
    {Form::ABC, Role::Destination, Role::Zero, Role::Zero, 0, Flow::Next},                            // NewObject
    {Form::ABx, Role::Destination, Role::ConcreteClass, Role::Zero, 0, Flow::Next},                   // NewInstance
    {Form::ABC, Role::Destination, Role::Register, Role::String, 0, Flow::Next},                      // GetField
    {Form::ABC, Role::Destination, Role::Register, Role::String, Instruction::Discard, Flow::Next},   // SetField
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next},                    // GetIndex
    {Form::ABC, Role::Destination, Role::Register, Role::Register, Instruction::Discard, Flow::Next}, // SetIndex
    {Form::ABC, Role::PairDestination, Role::Register, Role::String, Instruction::VirtualOnly,
     Flow::Next}, // ResolveMethod
    {Form::ABC, Role::Destination, Role::Window, Role::Immediate,
     Instruction::Discard | Instruction::Tail | Instruction::ArgumentsProven, Flow::Next},           // Call
    {Form::ABC, Role::Destination, Role::Window, Role::Immediate, Instruction::Discard, Flow::Next}, // CallMethod
    {Form::ABx, Role::Destination, Role::Function, Role::Zero, 0, Flow::Next},                       // MethodRef
    {Form::ABx, Role::Destination, Role::Class, Role::Zero, 0, Flow::Next},                          // ClassValue
    {Form::ABC, Role::Register, Role::Zero, Role::Zero, 0, Flow::Exit},                              // Return
    {Form::ABC, Role::Destination, Role::Local, Role::Type, 0, Flow::Next},                          // LocalRef
    {Form::ABC, Role::Destination, Role::Register, Role::Zero, 0, Flow::Next},                       // ReadRef
    {Form::ABC, Role::Register, Role::Register, Role::Zero, 0, Flow::Next},                          // WriteRef
    {Form::ABx, Role::Register, Role::Type, Role::Zero, 0, Flow::Next},                              // CheckType
    {Form::ABx, Role::Destination, Role::String, Role::Zero, 0, Flow::Next},                         // MakeCallback
    {Form::ABC, Role::Destination, Role::ImportedClass, Role::Immediate, 0, Flow::Next},             // ForeignFunction
    {Form::ABC, Role::Temporary, Role::String, Role::Immediate, 1,
     Flow::Next}, // CallForeign (result followed by arguments, flag for local cells)
    {Form::ABC, Role::Register, Role::Zero, Role::Zero, 0, Flow::Exit},                    // Throw
    {Form::ABC, Role::Destination, Role::Register, Role::Zero, 0, Flow::Next},             // MakeError
    {Form::ABC, Role::Destination, Role::Numeric, Role::ShortJump, 0, Flow::Branch},       // IncrementBranchLessConst
    {Form::ABC, Role::Destination, Role::Register, Role::Register, UINT8_MAX, Flow::Next}, // GetIndexOffset
    {Form::ABC, Role::Destination, Role::Register, Role::Zero, 0, Flow::Next},             // MinAssign
    {Form::ABC, Role::Zero, Role::Zero, Role::Zero, 0, Flow::Exit},                        // ReturnNull
    {Form::ABx, Role::Destination, Role::Type, Role::Zero, 0, Flow::Next},                 // IsType
    {Form::ABx, Role::Destination, Role::Enum, Role::Zero, 0, Flow::Next},                 // EnumValue
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next},         // LessEqual
    {Form::ABC, Role::Window, Role::String, Role::Immediate, Instruction::Discard | Instruction::Tail,
     Flow::Next},                                                                          // CallGlobal
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next},         // Mod
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next},         // BitAnd
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next},         // BitOr
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next},         // BitXor
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next},         // ShiftLeft
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next},         // ShiftRight
    {Form::ABC, Role::Destination, Role::Function, Role::Temporary, 0, Flow::Next},        // MakeClosure
    {Form::ABx, Role::Zero, Role::String, Role::Zero, 0, Flow::Next},                      // PublishDef
    {Form::ABx, Role::Destination, Role::Type, Role::Zero, 0, Flow::Next},                 // NewTypedInstance
    {Form::ABx, Role::Register, Role::Type, Role::Zero, 0, Flow::Next},                    // BindFactory
    {Form::ABx, Role::Destination, Role::Type, Role::Zero, 0, Flow::Next},                 // NewArray
    {Form::ABC, Role::Destination, Role::Register, Role::Register, UINT8_MAX, Flow::Next}, // NumBin
    {Form::ABC, Role::Destination, Role::Register, Role::Register, UINT8_MAX, Flow::Next}, // NumCmp
    {Form::ABC, Role::Destination, Role::Register, Role::Zero, 0, Flow::Next},             // NumNeg
    {Form::ABC, Role::Destination, Role::Register, Role::Zero, 0, Flow::Next},             // ByteToNum
    {Form::ABC, Role::Register, Role::Zero, Role::Zero, 0, Flow::Next},                    // CheckNonNull
    {Form::ABC, Role::Destination, Role::Register, Role::FieldRef, Instruction::CheckReceiver, Flow::Next}, // LoadSlot
    {Form::ABC, Role::Register, Role::Register, Role::FieldRef, Instruction::CheckReceiver | Instruction::Proven,
     Flow::Next}, // StoreSlot (value, receiver, reference)
    {Form::ABC, Role::Window, Role::Function, Role::Immediate,
     Instruction::Discard | Instruction::Tail | Instruction::ArgumentsProven, Flow::Next}, // CallDirect
    {Form::ABC, Role::Window, Role::MethodRef, Role::Immediate,
     Instruction::Discard | Instruction::Tail | Instruction::ArgumentsProven, Flow::Next}, // CallVirtual
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next},         // ArrayGet
    {Form::ABC, Role::Register, Role::Register, Role::Register, Instruction::Proven,
     Flow::Next},                                                              // ArraySet (value, receiver, index)
    {Form::ABC, Role::Destination, Role::Register, Role::Zero, 0, Flow::Next}, // ArrayLength
    {Form::ABC, Role::Register, Role::Register, Role::Zero, Instruction::Proven,
     Flow::Next},                                                                    // ArrayAppend (receiver, value)
    {Form::ABx, Role::Register, Role::String, Role::Zero, 0, Flow::Next},            // BindImport
    {Form::ABx, Role::Destination, Role::ImportRef, Role::Zero, 0, Flow::Next},      // LoadImport
    {Form::ABC, Role::Destination, Role::Register, Role::Zero, 0, Flow::Next},       // StringLength
    {Form::ABC, Role::Destination, Role::Register, Role::String, 0, Flow::Next},     // ByteBufferLength
    {Form::ABC, Role::Register, Role::Zero, Role::Zero, 0, Flow::Next},              // CheckStringReceiver
    {Form::ABC, Role::Destination, Role::Register, Role::Zero, 0, Flow::Next},       // IsBuiltinBuffer
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next},   // ByteBufferGet
    {Form::ABC, Role::Register, Role::Register, Role::Register, 0, Flow::Next},      // ByteBufferSet
    {Form::ABC, Role::Destination, Role::Temporary, Role::Immediate, 3, Flow::Next}, // CallStringMethod
    {Form::ABC, Role::Destination, Role::Temporary, Role::Immediate, 7, Flow::Next}, // CallBufferMethod
    {Form::ABC, Role::Destination, Role::Register, Role::Register, 0, Flow::Next},   // StringByteAt
    {Form::ABC, Role::Destination, Role::Register, Role::Immediate, 0, Flow::Next},  // ConcatStrings
    {Form::ABx, Role::Destination, Role::Type, Role::Zero, 0, Flow::Next},           // Cast
    {Form::ABC, Role::PairDestination, Role::Register, Role::String, 0, Flow::Next}, // ResolveNative
    {Form::ABC, Role::Window, Role::Immediate, Role::Immediate, Instruction::Discard, Flow::Next}, // CallScalar
    {Form::ABC, Role::Destination, Role::Temporary, Role::Immediate, 3, Flow::Next},               // CallArrayMethod
};

inline constexpr bool IsNumericBinary(Op OpCode)
{
    return (OpCode >= Op::Add && OpCode <= Op::Div) || (OpCode >= Op::Mod && OpCode <= Op::ShiftRight);
}

inline constexpr bool IsNumericCompare(Op OpCode)
{
    return OpCode == Op::Equal || OpCode == Op::NotEqual || OpCode == Op::Less || OpCode == Op::LessEqual;
}

inline constexpr bool IsFixedCall(Op OpCode)
{
    return OpCode == Op::CallDirect || OpCode == Op::CallVirtual;
}

inline const Descriptor& Describe(Op Code)
{
    const auto Index = static_cast<unsigned>(Code);
    if (Index >= std::size(Instructions))
        throw std::invalid_argument("invalid opcode");
    return Instructions[Index];
}
} // namespace Feather::Bytecode
