#pragma once

#include <Feather/Runtime.h>

namespace Feather::Foreign {
// Buffer pointers retain their fixed-size storage. Stored pointer fields retain their target.
FEATHER_API Value BufferPointer(Vm& Machine, const Value& Buffer, double Offset);
FEATHER_API Value ReadPointer(Vm& Machine, const Value& Buffer, double Offset);
FEATHER_API void WritePointer(const Value& Buffer, double Offset, const Value& Pointer);
FEATHER_API bool SamePointer(const Value& Left, const Value& Right);
FEATHER_API bool IsPointer(const Value& Input);
}
