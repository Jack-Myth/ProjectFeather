#pragma once

#include "../WindowSurface.hpp"
#include <Feather/NativeModule.h>

namespace Feather {
inline constexpr NativeModuleGuid WindowModuleGuid{{
    0x97,0x62,0x4e,0xf2,0x99,0x93,0x47,0xb9,0x92,0x01,0x40,0x8d,0x8f,0xba,0x17,0x53}};

struct WindowConfig {
    std::string Title = "Feather";
    int Width = 1280, Height = 720;
    bool Resizable = true, Fullscreen = false, HighDpi = true, Hidden = false;
};

enum class MessageBoxKind { Info, Warning, Error };

enum class CursorKind {
    Default, Text, Wait, Crosshair, Progress, Pointer, Move, NotAllowed,
    ResizeNWSE, ResizeNESW, ResizeEW, ResizeNS
};

struct FileDialogFilter {
    std::string Name;
    std::string Pattern;
};

enum class WindowEventKind {
    Quit, Resize, KeyDown, KeyUp, TextInput, TextEditing,
    MouseMove, MouseDown, MouseUp, MouseWheel, FocusGained, FocusLost,
    DropFile, FileDialog, Wake, MouseEnter, MouseLeave
};
struct WindowEvent {
    WindowEventKind Kind{};
    std::string Text; // Key name, input text, preedit text, drop path, or dialog error
    bool Repeat{};
    bool Ctrl{}, Shift{}, Alt{}, Super{};
    int Start{}, Length{}; // IME composition range
    float X{}, Y{}, DeltaX{}, DeltaY{};
    int Button{}, Clicks{};
    std::uint64_t RequestId{};
    std::vector<std::string> Paths;
    WindowSurfaceV1 Metrics{};
};

// Destruction releases the window. All operations run on the video thread.
class HostWindow {
public:
    virtual ~HostWindow() = default;
    virtual std::string ShowMessageBox(const std::string& Title, const std::string& Message, MessageBoxKind Kind,
                                       const std::vector<std::string>& Buttons = {}) = 0;
    virtual WindowSurfaceV1 Surface() = 0;
    virtual std::optional<WindowEvent> NextEvent(int timeoutMs) = 0;
    virtual void SetTitle(const std::string&) = 0;
    virtual void SetSize(int, int) = 0;
    virtual void SetFullscreen(bool) = 0;
    virtual void SetResizable(bool) = 0;
    virtual void CaptureMouse(bool) = 0;
    virtual void SetCursorVisible(bool) = 0;
    virtual void SetCursor(CursorKind) = 0;
    virtual void StartTextInput() = 0;
    virtual void StopTextInput() = 0;
    virtual void SetTextInputArea(int x, int y, int width, int height, int cursor) = 0;
    virtual std::string GetClipboardText() = 0;
    virtual void SetClipboardText(const std::string&) = 0;
    virtual std::uint64_t OpenFileDialog(const std::vector<FileDialogFilter>&, const std::string& defaultLocation,
                                         bool allowMany) = 0;
    virtual std::uint64_t SaveFileDialog(const std::vector<FileDialogFilter>&, const std::string& defaultLocation) = 0;
    virtual std::uint64_t OpenFolderDialog(const std::string& defaultLocation, bool allowMany) = 0;
    virtual void Wake() = 0;
};

class WindowHost {
public:
    virtual ~WindowHost() = default;
    virtual std::string ShowMessageBox(const std::string& Title, const std::string& Message, MessageBoxKind Kind,
                                       const std::vector<std::string>& Buttons = {}) = 0;
    virtual std::unique_ptr<HostWindow> Create(const WindowConfig&) = 0;
    virtual bool WaitEvents(int timeoutMs) { (void)timeoutMs; return false; }
    virtual void WakeAll() {}
};

std::shared_ptr<WindowHost> CreateSdlWindowHost();
void ExportWindow(NativeRegistry&, std::shared_ptr<WindowHost>);
extern "C" FEATHER_NATIVE_EXPORT std::uint32_t FeatherGetWindowSurfaceV1(
    const Value*, WindowSurfaceV1*, std::uint32_t) noexcept;
}
