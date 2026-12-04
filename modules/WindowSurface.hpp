#pragma once

#include <cstdint>
#include <type_traits>

namespace Feather {
class Value;

enum class WindowPlatform : std::uint32_t { Unknown, Win32, Cocoa, X11, Wayland };

// V1 is frozen. Window is an HWND, NSWindow*, X11 XID, or wl_surface*.
// Handles are borrowed. Keep the Feather value and provider loaded, use on
// the video thread and stop using handles before Close().
struct WindowSurfaceV1 {
    WindowPlatform Platform{};
    std::uintptr_t Display{}, Window{};
    std::int32_t WindowWidth{}, WindowHeight{}, PixelWidth{}, PixelHeight{};
    float PixelDensity{}, DisplayScale{};
    std::uint32_t Open{}, Minimized{};
    std::uint64_t Version{};
    bool operator==(const WindowSurfaceV1&) const = default;
};
static_assert(std::is_trivially_copyable_v<WindowSurfaceV1> && std::is_standard_layout_v<WindowSurfaceV1>);

// Resolve this C symbol explicitly in the loaded window.felib. The provider
// interprets the opaque Feather value (same Feather SDK ABI). Returns 1 for
// a valid snapshot, including a closed window, or 0 with output untouched.
inline constexpr char WindowSurfaceEntry[] = "FeatherGetWindowSurfaceV1";
using GetWindowSurfaceV1 = std::uint32_t (*)(const Value*, WindowSurfaceV1*, std::uint32_t bytes) noexcept;
}
