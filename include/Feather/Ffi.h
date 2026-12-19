#pragma once
// 提供面向脚本字节缓冲区的 FFI 指针构造、读写与比较辅助接口。

#include <Feather/Runtime.h>

namespace Feather::Foreign
{
// 由缓冲区派生的指针会持有定长存储的生命周期；写入缓冲区的指针字段会持有其目标对象直至被覆写。
FEATHER_API Value BufferPointer(Vm& Machine, const Value& Buffer, double Offset);
FEATHER_API Value ReadPointer(Vm& Machine, const Value& Buffer, double Offset);
FEATHER_API void WritePointer(const Value& Buffer, double Offset, const Value& Pointer);
FEATHER_API bool SamePointer(const Value& Left, const Value& Right);
FEATHER_API bool IsPointer(const Value& Input);
} // namespace Feather::Foreign
