#pragma once

#include <Feather/Runtime.hpp>
#include <stdexcept>

namespace Feather {
inline std::size_t OperandWidth(Op Instruction) {
    switch (Instruction) {
    case Op::FfiBind:
#ifdef FEATHER_ENABLE_FFI
        return 4;
#else
        throw std::invalid_argument("FFI is disabled in this build");
#endif
    case Op::LocalRef: case Op::ReadRef: case Op::WriteRef:
    case Op::ForeignFunction: case Op::ClassValue: case Op::PrepareCallField: case Op::GetCallField: case Op::MakeCallback: case Op::MethodRef: case Op::NewInstance: case Op::ResolveMethod: case Op::CheckType:
    case Op::Const: case Op::GetLocal: case Op::GetGlobal:
    case Op::AddToLocal: case Op::AddConstToLocal:
    case Op::AddConst: case Op::SubConst: case Op::MulConst: case Op::GetField:
    case Op::SetLocal: case Op::StoreLocal: case Op::SetGlobal: case Op::Try: case Op::Jump: case Op::JumpIf: return 4;
    case Op::CallField: case Op::Call: return 2;
    case Op::Null: case Op::True: case Op::False: case Op::Pop:
    case Op::NewObject: case Op::GetMember: case Op::SetMember:
    case Op::Add: case Op::Sub: case Op::Mul: case Op::Div:
    case Op::ToByte: case Op::Negate: case Op::NotEqual: case Op::Equal: case Op::Less: case Op::Throw: case Op::MakeError: case Op::Return: return 0;
    }
    throw std::invalid_argument("unknown opcode");
}
} // namespace Feather
