#pragma once

namespace Feather::ReflectionTypes {
struct Builtin { const char* Member; const char* Name; };
inline constexpr Builtin Builtins[] = {
    {"Null", "null"}, {"Bool", "bool"}, {"Byte", "byte"}, {"Number", "number"}, {"String", "string"},
    {"Array", "Array"}, {"Object", "ScriptObject"}, {"Function", "Function"}, {"Error", "Error"},
    {"ByteBuffer", "ByteBuffer"}, {"NativeObject", "NativeObject"}
};
}
