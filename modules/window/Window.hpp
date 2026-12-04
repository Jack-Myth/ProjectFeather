#pragma once

#include "../WindowSurface.hpp"
#include <Feather/NativeModule.h>

namespace Feather {
inline constexpr NativeModuleGuid WindowModuleGuid{{
    0x97,0x62,0x4e,0xf2,0x99,0x93,0x47,0xb9,0x92,0x01,0x40,0x8d,0x8f,0xba,0x17,0x53}};

struct WindowConfig {
    std::string Title = "Feather";
    int Width = 1280, Height = 720;
    bool Resizable = true, Fullscreen = false, HighDpi = true;
};

enum class WindowEventKind { Quit, Resize, KeyDown, KeyUp, TextInput, MouseMove, MouseDown,
                             MouseUp, MouseWheel, FocusGained, FocusLost };
struct WindowEvent {
    WindowEventKind Kind;
    std::string Text; // Key name or input text
    bool Repeat{};
    float X{}, Y{}, DeltaX{}, DeltaY{};
    int Button{};
    WindowSurfaceV1 Metrics{};
};

// Destruction releases the window. All operations run on the video thread.
class HostWindow {
public:
    virtual ~HostWindow() = default;
    virtual WindowSurfaceV1 Surface() = 0;
    virtual std::optional<WindowEvent> NextEvent(int timeoutMs) = 0;
    virtual void SetTitle(const std::string&) = 0;
    virtual void SetSize(int, int) = 0;
    virtual void SetFullscreen(bool) = 0;
    virtual void SetResizable(bool) = 0;
    virtual void CaptureMouse(bool) = 0;
    virtual void SetCursorVisible(bool) = 0;
    virtual void StartTextInput() = 0;
    virtual void StopTextInput() = 0;
    virtual std::string GetClipboardText() = 0;
    virtual void SetClipboardText(const std::string&) = 0;
};

class WindowHost {
public:
    virtual ~WindowHost() = default;
    virtual std::unique_ptr<HostWindow> Create(const WindowConfig&) = 0;
};

std::shared_ptr<WindowHost> CreateSdlWindowHost();
void ExportWindow(NativeRegistry&, std::shared_ptr<WindowHost>);
extern "C" FEATHER_NATIVE_EXPORT std::uint32_t FeatherGetWindowSurfaceV1(
    const Value*, WindowSurfaceV1*, std::uint32_t) noexcept;
}
