// 定义 Feather 窗口子系统的配置、事件类型、原生窗口抽象接口（HostWindow / WindowHost）
// 以及跨模块共享窗口表面信息的导出声明。
#pragma once

#include "../WindowSurface.hpp"
#include <Feather/NativeModule.h>

namespace Feather
{
inline constexpr NativeModuleGuid WindowModuleGuid{
    {0x97, 0x62, 0x4e, 0xf2, 0x99, 0x93, 0x47, 0xb9, 0x92, 0x01, 0x40, 0x8d, 0x8f, 0xba, 0x17, 0x53}};

// 窗口创建配置参数（标题、尺寸、DPI 与显示模式等）。
struct WindowConfig
{
    std::string Title = "Feather";
    int Width = 1280, Height = 720;
    bool Resizable = true, Fullscreen = false, HighDpi = true, Hidden = false;
};

enum class MessageBoxKind
{
    Info,
    Warning,
    Error
};

enum class CursorKind
{
    Default,
    Text,
    Wait,
    Crosshair,
    Progress,
    Pointer,
    Move,
    NotAllowed,
    ResizeNWSE,
    ResizeNESW,
    ResizeEW,
    ResizeNS
};

struct FileDialogFilter
{
    std::string Name;
    std::string Pattern;
};

enum class WindowEventKind
{
    Quit,
    Resize,
    KeyDown,
    KeyUp,
    TextInput,
    TextEditing,
    MouseMove,
    MouseDown,
    MouseUp,
    MouseWheel,
    FocusGained,
    FocusLost,
    DropFile,
    FileDialog,
    Wake,
    MouseEnter,
    MouseLeave
};

// 窗口系统产生的事件负载，依据 Kind 字段使用对应的有效成员。
struct WindowEvent
{
    WindowEventKind Kind{};
    std::string Text; // 按键名、输入文本、IME 预编辑文本、拖放路径或文件对话框错误信息
    bool Repeat{};
    bool Ctrl{}, Shift{}, Alt{}, Super{};
    int Start{}, Length{}; // IME 组合输入区间
    float X{}, Y{}, DeltaX{}, DeltaY{};
    int Button{}, Clicks{};
    std::uint64_t RequestId{};
    std::vector<std::string> Paths;
    WindowSurfaceV1 Metrics{};
};

// 原生窗口后端接口；析构即释放窗口，所有操作均需在视频线程上执行。
class HostWindow
{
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

// 跨平台事件循环驱动回调，由 WindowHost::RunLoop 在桌面阻塞循环或浏览器 rAF 中驱动。
struct WindowLoopDriver
{
    // 分发全部存活窗口的待处理事件；返回本次是否处理了至少一个事件。
    std::function<bool()> PumpEvents;
    // 执行一帧回调（传入距上一帧的秒数 dt）；返回 false 表示请求退出循环。
    std::function<bool(double)> TickFrame;
    // 主循环结束时统一触发清理回调（保证桌面与 Web 生命周期一致）。
    std::function<void()> Exit;
    // 查询是否已请求停止或已无存活窗口。
    std::function<bool()> ShouldStop;
    // 查询 OnDemand 模式下是否请求了下一帧。
    std::function<bool()> IsFrameRequested;
    bool OnDemand = false;
};

// 窗口宿主工厂接口，负责创建窗口、全局等待事件与驱动事件循环。
class WindowHost
{
public:
    virtual ~WindowHost() = default;
    virtual std::string ShowMessageBox(const std::string& Title, const std::string& Message, MessageBoxKind Kind,
                                       const std::vector<std::string>& Buttons = {}) = 0;
    virtual std::unique_ptr<HostWindow> Create(const WindowConfig&) = 0;

    virtual bool WaitEvents(int timeoutMs)
    {
        (void)timeoutMs;
        return false;
    }

    virtual void WakeAll()
    {
    }

    // 启动主事件循环：默认桌面实现阻塞等待事件并驱动帧回调；Web 宿主可覆写为非阻塞 rAF 驱动。
    virtual void RunLoop(WindowLoopDriver Driver);

    virtual void RequestFrame()
    {
        WakeAll();
    }

    virtual void StopLoop()
    {
        WakeAll();
    }
};

// 创建基于 SDL3 的窗口宿主实现，并将窗口 API 导出到脚本注册表。
std::shared_ptr<WindowHost> CreateSdlWindowHost();
void ExportWindow(NativeRegistry&, std::shared_ptr<WindowHost>);
// 供渲染等外部原生模块通过符号解析查询窗口原生句柄与表面度量（WindowSurfaceV1）。
extern "C" FEATHER_NATIVE_EXPORT std::uint32_t FeatherGetWindowSurfaceV1(const Value*, WindowSurfaceV1*,
                                                                         std::uint32_t) noexcept;
} // namespace Feather
