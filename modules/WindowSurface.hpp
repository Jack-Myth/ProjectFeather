// 定义 window 模块与 render 模块之间共享的原生窗口表面跨模块 ABI（WindowSurfaceV1）。
#pragma once

#include <cstdint>
#include <type_traits>

namespace Feather
{
class Value;

// 底层窗口系统平台标识。
enum class WindowPlatform : std::uint32_t
{
    Unknown,
    Win32,
    Cocoa,
    X11,
    Wayland
};

// V1 布局已冻结。Window 对应 HWND、NSWindow*、X11 XID 或 wl_surface*。
// 句柄为借用语义：调用方需保持 Feather 值与 window 模块存活，在视频线程使用，并在 Close() 前停止引用。
struct WindowSurfaceV1
{
    WindowPlatform Platform{};
    std::uintptr_t Display{}, Window{};
    std::int32_t WindowWidth{}, WindowHeight{}, PixelWidth{}, PixelHeight{};
    float PixelDensity{}, DisplayScale{};
    std::uint32_t Open{}, Minimized{};
    std::uint64_t Version{};
    bool operator==(const WindowSurfaceV1&) const = default;
};

static_assert(std::is_trivially_copyable_v<WindowSurfaceV1> && std::is_standard_layout_v<WindowSurfaceV1>);

// 从已加载的 window.felib 中显式解析该 C 符号以获取窗口表面快照（要求相同的 Feather SDK ABI）。
// 返回 1 表示输出快照有效（包括已关闭窗口），返回 0 表示无效且不修改输出缓冲区。
inline constexpr char WindowSurfaceEntry[] = "FeatherGetWindowSurfaceV1";
using GetWindowSurfaceV1 = std::uint32_t (*)(const Value*, WindowSurfaceV1*, std::uint32_t bytes) noexcept;
} // namespace Feather
