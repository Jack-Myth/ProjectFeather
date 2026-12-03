#pragma once
// Versioned DLL entry point. Both the argument storage and strings belong to featherc.
using FeatherAotCompile = int(int Count, const wchar_t* const* Arguments) noexcept;
