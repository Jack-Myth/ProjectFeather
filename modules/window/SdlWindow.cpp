// 基于 SDL3 实现窗口子系统后端（SdlWindow / SdlWindowHost），
// 涵盖原生窗口创建、多平台句柄提取、多窗口事件路由与鼠标移动合并、异步文件对话框及系统光标管理。
#include "Window.hpp"
#include <SDL3/SDL.h>

#include <array>
#include <atomic>
#include <deque>
#include <mutex>
#include <unordered_map>

namespace Feather
{
namespace
{
void Check(bool Ok)
{
    if (!Ok)
        throw std::runtime_error(SDL_GetError());
}

std::string ShowSdlMessageBox(SDL_Window* Parent, const std::string& Title, const std::string& Message,
                              MessageBoxKind Kind, const std::vector<std::string>& Buttons)
{
    SDL_MessageBoxFlags Flags = SDL_MESSAGEBOX_INFORMATION;
    if (Kind == MessageBoxKind::Warning)
        Flags = SDL_MESSAGEBOX_WARNING;
    if (Kind == MessageBoxKind::Error)
        Flags = SDL_MESSAGEBOX_ERROR;
    if (Buttons.empty())
    {
        Check(SDL_ShowSimpleMessageBox(Flags, Title.c_str(), Message.c_str(), Parent));
        return "";
    }
    std::vector<SDL_MessageBoxButtonData> SdlButtons;
    SdlButtons.reserve(Buttons.size());
    for (std::size_t I = 0; I < Buttons.size(); ++I)
    {
        SDL_MessageBoxButtonFlags ButtonFlags = 0;
        if (I == 0)
            ButtonFlags |= SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT;
        if (Buttons.size() > 1 && I + 1 == Buttons.size())
            ButtonFlags |= SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT;
        SdlButtons.push_back({ButtonFlags, static_cast<int>(I + 1), Buttons[I].c_str()});
    }
    SDL_MessageBoxData Data{};
    Data.flags = Flags | SDL_MESSAGEBOX_BUTTONS_LEFT_TO_RIGHT;
    Data.window = Parent;
    Data.title = Title.c_str();
    Data.message = Message.c_str();
    Data.numbuttons = static_cast<int>(SdlButtons.size());
    Data.buttons = SdlButtons.data();
    int ButtonId = 0;
    Check(SDL_ShowMessageBox(&Data, &ButtonId));
    if (ButtonId >= 1 && static_cast<std::size_t>(ButtonId) <= Buttons.size())
        return Buttons[static_cast<std::size_t>(ButtonId - 1)];
    return "";
}

std::atomic<Uint32> WakeEventType{0};
std::atomic<std::uint64_t> NextDialogRequestId{1};

// 线程安全地注册一次用于唤醒 SDL_WaitEvent 的自定义用户事件类型。
Uint32 EnsureWakeEventType()
{
    Uint32 Existing = WakeEventType.load(std::memory_order_acquire);
    if (Existing != 0)
        return Existing;
    Uint32 Registered = SDL_RegisterEvents(1);
    if (Registered == 0)
        return 0;
    Uint32 Expected = 0;
    if (WakeEventType.compare_exchange_strong(Expected, Registered, std::memory_order_acq_rel))
        return Registered;
    return Expected;
}

void PushWakeEvent(SDL_WindowID WindowId = 0)
{
    Uint32 Type = EnsureWakeEventType();
    if (Type == 0)
        return;
    SDL_Event E{};
    E.type = Type;
    E.user.windowID = WindowId;
    SDL_PushEvent(&E);
}

// 异步文件/文件夹对话框完成后的线程安全投递队列。
struct DialogInbox
{
    std::mutex Mutex;
    std::deque<WindowEvent> Pending;
};

struct DialogCallbackContext
{
    std::weak_ptr<DialogInbox> Inbox;
    SDL_WindowID WindowId{};
    std::uint64_t RequestId{};
};

// SDL3 文件对话框异步回调（可能在后台线程触发）：将结果写入 Inbox 并推入唤醒事件。
void SDLCALL OnDialogComplete(void* Userdata, const char* const* Filelist, int)
{
    std::unique_ptr<DialogCallbackContext> Ctx(static_cast<DialogCallbackContext*>(Userdata));
    auto Inbox = Ctx->Inbox.lock();
    if (!Inbox)
        return;
    WindowEvent Ev{};
    Ev.Kind = WindowEventKind::FileDialog;
    Ev.RequestId = Ctx->RequestId;
    if (!Filelist)
    {
        const char* Err = SDL_GetError();
        Ev.Text = (Err && *Err) ? Err : "file dialog failed";
    }
    else
    {
        for (const char* const* P = Filelist; *P; ++P)
            Ev.Paths.emplace_back(*P);
    }
    {
        std::lock_guard Lock(Inbox->Mutex);
        Inbox->Pending.push_back(std::move(Ev));
    }
    PushWakeEvent(Ctx->WindowId);
}

SDL_SystemCursor ToSdlCursor(CursorKind Kind)
{
    switch (Kind)
    {
    case CursorKind::Default:
        return SDL_SYSTEM_CURSOR_DEFAULT;
    case CursorKind::Text:
        return SDL_SYSTEM_CURSOR_TEXT;
    case CursorKind::Wait:
        return SDL_SYSTEM_CURSOR_WAIT;
    case CursorKind::Crosshair:
        return SDL_SYSTEM_CURSOR_CROSSHAIR;
    case CursorKind::Progress:
        return SDL_SYSTEM_CURSOR_PROGRESS;
    case CursorKind::Pointer:
        return SDL_SYSTEM_CURSOR_POINTER;
    case CursorKind::Move:
        return SDL_SYSTEM_CURSOR_MOVE;
    case CursorKind::NotAllowed:
        return SDL_SYSTEM_CURSOR_NOT_ALLOWED;
    case CursorKind::ResizeNWSE:
        return SDL_SYSTEM_CURSOR_NWSE_RESIZE;
    case CursorKind::ResizeNESW:
        return SDL_SYSTEM_CURSOR_NESW_RESIZE;
    case CursorKind::ResizeEW:
        return SDL_SYSTEM_CURSOR_EW_RESIZE;
    case CursorKind::ResizeNS:
        return SDL_SYSTEM_CURSOR_NS_RESIZE;
    }
    return SDL_SYSTEM_CURSOR_DEFAULT;
}

// RAII 方式管理 SDL3 视频子系统的引用计数初始化与退出。
struct VideoLease
{
    VideoLease()
    {
        Check(SDL_InitSubSystem(SDL_INIT_VIDEO));
    }

    ~VideoLease()
    {
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
    }
};

class SdlWindow final : public HostWindow
{
    VideoLease Video;
    std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> Handle{nullptr, SDL_DestroyWindow};
    std::deque<WindowEvent> Events;
    std::shared_ptr<DialogInbox> Inbox = std::make_shared<DialogInbox>();
    std::array<SDL_Cursor*, 12> Cursors{};
    // SDL 仅维护单一全局事件队列，需按 SDL_Window* 映射将事件路由到视频线程上的各窗口实例。
    static inline std::unordered_map<SDL_Window*, SdlWindow*> Windows;

    void DrainInbox()
    {
        std::lock_guard Lock(Inbox->Mutex);
        while (!Inbox->Pending.empty())
        {
            Events.push_back(std::move(Inbox->Pending.front()));
            Inbox->Pending.pop_front();
        }
    }

    void Receive(const SDL_Event& E)
    {
        using K = WindowEventKind;
        WindowEvent Result{};
        switch (E.type)
        {
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
            Result.Kind = K::Quit;
            break;
        case SDL_EVENT_WINDOW_RESIZED:
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
        case SDL_EVENT_WINDOW_MINIMIZED:
        case SDL_EVENT_WINDOW_MAXIMIZED:
        case SDL_EVENT_WINDOW_RESTORED:
            Result.Kind = K::Resize;
            Result.Metrics = Surface();
            break;
        case SDL_EVENT_WINDOW_MOUSE_ENTER:
            Result.Kind = K::MouseEnter;
            break;
        case SDL_EVENT_WINDOW_MOUSE_LEAVE:
            Result.Kind = K::MouseLeave;
            break;
        case SDL_EVENT_WINDOW_FOCUS_GAINED:
            Result.Kind = K::FocusGained;
            break;
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            Result.Kind = K::FocusLost;
            break;
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP:
            Result.Kind = E.type == SDL_EVENT_KEY_DOWN ? K::KeyDown : K::KeyUp;
            Result.Text = SDL_GetKeyName(E.key.key);
            Result.Repeat = E.key.repeat;
            Result.Ctrl = (E.key.mod & SDL_KMOD_CTRL) != 0;
            Result.Shift = (E.key.mod & SDL_KMOD_SHIFT) != 0;
            Result.Alt = (E.key.mod & SDL_KMOD_ALT) != 0;
            Result.Super = (E.key.mod & SDL_KMOD_GUI) != 0;
            break;
        case SDL_EVENT_TEXT_INPUT:
            Result.Kind = K::TextInput;
            Result.Text = E.text.text ? E.text.text : "";
            break;
        case SDL_EVENT_TEXT_EDITING:
            Result.Kind = K::TextEditing;
            Result.Text = E.edit.text ? E.edit.text : "";
            Result.Start = E.edit.start;
            Result.Length = E.edit.length;
            break;
        case SDL_EVENT_MOUSE_MOTION:
            // 合并连续的鼠标移动事件，避免高频移动在队列中堆积。
            if (!Events.empty() && Events.back().Kind == K::MouseMove)
            {
                auto& Last = Events.back();
                Last.X = E.motion.x;
                Last.Y = E.motion.y;
                Last.DeltaX += E.motion.xrel;
                Last.DeltaY += E.motion.yrel;
                return;
            }
            Result.Kind = K::MouseMove;
            Result.X = E.motion.x;
            Result.Y = E.motion.y;
            Result.DeltaX = E.motion.xrel;
            Result.DeltaY = E.motion.yrel;
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
            Result.Kind = E.type == SDL_EVENT_MOUSE_BUTTON_DOWN ? K::MouseDown : K::MouseUp;
            Result.Button = E.button.button;
            Result.Clicks = E.button.clicks;
            Result.X = E.button.x;
            Result.Y = E.button.y;
            break;
        case SDL_EVENT_MOUSE_WHEEL:
        {
            Result.Kind = K::MouseWheel;
            Result.X = E.wheel.mouse_x;
            Result.Y = E.wheel.mouse_y;
            float Sign = E.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1.f : 1.f;
            Result.DeltaX = Sign * E.wheel.x;
            Result.DeltaY = Sign * E.wheel.y;
            break;
        }
        case SDL_EVENT_DROP_FILE:
            Result.Kind = K::DropFile;
            Result.Text = E.drop.data ? E.drop.data : "";
            Result.X = E.drop.x;
            Result.Y = E.drop.y;
            break;
        default:
            return;
        }
        Events.push_back(std::move(Result));
    }

public:
    explicit SdlWindow(const WindowConfig& C)
    {
        EnsureWakeEventType();
        SDL_WindowFlags Flags = 0;
        if (C.Resizable)
            Flags |= SDL_WINDOW_RESIZABLE;
        if (C.Fullscreen)
            Flags |= SDL_WINDOW_FULLSCREEN;
        if (C.HighDpi)
            Flags |= SDL_WINDOW_HIGH_PIXEL_DENSITY;
        // 创建时即隐藏窗口，避免离屏/后台渲染窗口闪烁或抢占焦点。
        if (C.Hidden)
            Flags |= SDL_WINDOW_HIDDEN;
        Handle.reset(SDL_CreateWindow(C.Title.c_str(), C.Width, C.Height, Flags));
        Check(Handle != nullptr);
        Windows.emplace(Handle.get(), this);
    }

    ~SdlWindow() override
    {
        for (SDL_Cursor* C : Cursors)
            if (C)
                SDL_DestroyCursor(C);
        Windows.erase(Handle.get());
    }

    // 查询窗口逻辑/像素尺寸、DPI 缩放及底层平台原生句柄（Win32/Cocoa/Wayland/X11）。
    WindowSurfaceV1 Surface() override
    {
        WindowSurfaceV1 S{};
        SDL_Window* W = Handle.get();
        Check(SDL_GetWindowSize(W, &S.WindowWidth, &S.WindowHeight));
        Check(SDL_GetWindowSizeInPixels(W, &S.PixelWidth, &S.PixelHeight));
        S.Open = 1;
        S.Minimized = (SDL_GetWindowFlags(W) & SDL_WINDOW_MINIMIZED) != 0;
        S.PixelDensity = SDL_GetWindowPixelDensity(W);
        S.DisplayScale = SDL_GetWindowDisplayScale(W);
        auto Props = SDL_GetWindowProperties(W);
        auto Pointer = [&](const char* Key)
        {
            return reinterpret_cast<std::uintptr_t>(SDL_GetPointerProperty(Props, Key, nullptr));
        };
        if ((S.Window = Pointer(SDL_PROP_WINDOW_WIN32_HWND_POINTER)))
            S.Platform = WindowPlatform::Win32;
        else if ((S.Window = Pointer(SDL_PROP_WINDOW_COCOA_WINDOW_POINTER)))
            S.Platform = WindowPlatform::Cocoa;
        else if ((S.Window = Pointer(SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER)))
        {
            S.Platform = WindowPlatform::Wayland;
            S.Display = Pointer(SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER);
        }
        else if ((S.Window =
                      static_cast<std::uintptr_t>(SDL_GetNumberProperty(Props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0))))
        {
            S.Platform = WindowPlatform::X11;
            S.Display = Pointer(SDL_PROP_WINDOW_X11_DISPLAY_POINTER);
        }
        return S;
    }

    // 将从 SDL 全局队列取出的单个事件分发到对应的 SdlWindow（Quit 与全局 Wake 广播至所有窗口）。
    static void RouteSdlEvent(const SDL_Event& E)
    {
        const Uint32 WakeType = WakeEventType.load(std::memory_order_acquire);
        if (E.type == SDL_EVENT_QUIT)
        {
            for (auto& Entry : Windows)
                Entry.second->Events.push_back({WindowEventKind::Quit});
        }
        else if (WakeType != 0 && E.type == WakeType)
        {
            if (E.user.windowID == 0)
            {
                for (auto& Entry : Windows)
                {
                    Entry.second->DrainInbox();
                    if (Entry.second->Events.empty())
                        Entry.second->Events.push_back({WindowEventKind::Wake});
                }
            }
            else if (auto* Target = SDL_GetWindowFromID(E.user.windowID))
            {
                if (auto It = Windows.find(Target); It != Windows.end())
                {
                    It->second->DrainInbox();
                    if (It->second->Events.empty())
                        It->second->Events.push_back({WindowEventKind::Wake});
                }
            }
        }
        else if (auto It = Windows.find(SDL_GetWindowFromEvent(&E)); It != Windows.end())
        {
            It->second->Receive(E);
        }
    }

    static bool HasAnyPendingEvents()
    {
        for (auto& Entry : Windows)
        {
            Entry.second->DrainInbox();
            if (!Entry.second->Events.empty())
                return true;
        }
        return false;
    }

    static bool WaitAnyEvent(int Timeout)
    {
        if (HasAnyPendingEvents())
            return true;
        const auto Start = SDL_GetTicks();
        int Remaining = Timeout;
        while (!HasAnyPendingEvents())
        {
            SDL_Event E;
            if (Timeout == 0)
            {
                if (!SDL_PollEvent(&E))
                    return false;
            }
            else if (Timeout < 0)
            {
                Check(SDL_WaitEvent(&E));
            }
            else if (!SDL_WaitEventTimeout(&E, Remaining))
            {
                return HasAnyPendingEvents();
            }
            RouteSdlEvent(E);
            if (Timeout > 0 && !HasAnyPendingEvents())
            {
                auto Elapsed = SDL_GetTicks() - Start;
                if (Elapsed >= static_cast<Uint64>(Timeout))
                    return false;
                Remaining = Timeout - static_cast<int>(Elapsed);
            }
        }
        return true;
    }

    std::optional<WindowEvent> NextEvent(int Timeout) override
    {
        DrainInbox();
        const auto Start = SDL_GetTicks();
        int Remaining = Timeout;
        while (Events.empty())
        {
            SDL_Event E;
            if (Timeout == 0)
            {
                if (!SDL_PollEvent(&E))
                    return {};
            }
            else if (Timeout < 0)
            {
                Check(SDL_WaitEvent(&E));
            }
            else if (!SDL_WaitEventTimeout(&E, Remaining))
            {
                DrainInbox();
                if (!Events.empty())
                    break;
                return {};
            }
            RouteSdlEvent(E);
            DrainInbox();
            if (Timeout > 0 && Events.empty())
            {
                auto Elapsed = SDL_GetTicks() - Start;
                if (Elapsed >= static_cast<Uint64>(Timeout))
                    return {};
                Remaining = Timeout - static_cast<int>(Elapsed);
            }
        }
        // NextEvent 通常在收到单个 SDL 事件后即返回；若队首为鼠标移动则向前预读至多 64 条，
        // 使当前活跃窗口也能享受连续移动事件的合并优化。
        if (Events.front().Kind == WindowEventKind::MouseMove)
        {
            SDL_Event Next;
            for (int I = 0; I < 64 && Events.size() == 1 && SDL_PollEvent(&Next); ++I)
                RouteSdlEvent(Next);
        }
        auto E = std::move(Events.front());
        Events.pop_front();
        return E;
    }

    std::string ShowMessageBox(const std::string& Title, const std::string& Message, MessageBoxKind Kind,
                               const std::vector<std::string>& Buttons) override
    {
        return ShowSdlMessageBox(Handle.get(), Title, Message, Kind, Buttons);
    }

    void SetTitle(const std::string& S) override
    {
        Check(SDL_SetWindowTitle(Handle.get(), S.c_str()));
    }

    void SetSize(int W, int H) override
    {
        Check(SDL_SetWindowSize(Handle.get(), W, H));
    }

    void SetFullscreen(bool V) override
    {
        Check(SDL_SetWindowFullscreen(Handle.get(), V));
    }

    void SetResizable(bool V) override
    {
        Check(SDL_SetWindowResizable(Handle.get(), V));
    }

    void CaptureMouse(bool V) override
    {
        Check(SDL_CaptureMouse(V));
    }

    void SetCursorVisible(bool V) override
    {
        Check(V ? SDL_ShowCursor() : SDL_HideCursor());
    }

    void SetCursor(CursorKind Kind) override
    {
        auto Index = static_cast<std::size_t>(Kind);
        if (Index >= Cursors.size())
            throw std::invalid_argument("invalid cursor kind");
        if (!Cursors[Index])
        {
            Cursors[Index] = SDL_CreateSystemCursor(ToSdlCursor(Kind));
            Check(Cursors[Index] != nullptr);
        }
        Check(SDL_SetCursor(Cursors[Index]));
    }

    void StartTextInput() override
    {
        Check(SDL_StartTextInput(Handle.get()));
    }

    void StopTextInput() override
    {
        Check(SDL_StopTextInput(Handle.get()));
    }

    void SetTextInputArea(int X, int Y, int W, int H, int Cursor) override
    {
        SDL_Rect Rect{X, Y, W, H};
        Check(SDL_SetTextInputArea(Handle.get(), &Rect, Cursor));
    }

    std::string GetClipboardText() override
    {
        std::unique_ptr<char, decltype(&SDL_free)> Text(SDL_GetClipboardText(), SDL_free);
        Check(Text != nullptr);
        return Text.get();
    }

    void SetClipboardText(const std::string& S) override
    {
        Check(SDL_SetClipboardText(S.c_str()));
    }

    std::uint64_t OpenFileDialog(const std::vector<FileDialogFilter>& Filters, const std::string& DefaultLocation,
                                 bool AllowMany) override
    {
        auto Id = NextDialogRequestId.fetch_add(1, std::memory_order_relaxed);
        std::vector<SDL_DialogFileFilter> SdlFilters;
        SdlFilters.reserve(Filters.size());
        for (const auto& F : Filters)
            SdlFilters.push_back({F.Name.c_str(), F.Pattern.c_str()});
        auto* Ctx = new DialogCallbackContext{Inbox, SDL_GetWindowID(Handle.get()), Id};
        SDL_ShowOpenFileDialog(OnDialogComplete, Ctx, Handle.get(), SdlFilters.empty() ? nullptr : SdlFilters.data(),
                               static_cast<int>(SdlFilters.size()),
                               DefaultLocation.empty() ? nullptr : DefaultLocation.c_str(), AllowMany);
        return Id;
    }

    std::uint64_t SaveFileDialog(const std::vector<FileDialogFilter>& Filters,
                                 const std::string& DefaultLocation) override
    {
        auto Id = NextDialogRequestId.fetch_add(1, std::memory_order_relaxed);
        std::vector<SDL_DialogFileFilter> SdlFilters;
        SdlFilters.reserve(Filters.size());
        for (const auto& F : Filters)
            SdlFilters.push_back({F.Name.c_str(), F.Pattern.c_str()});
        auto* Ctx = new DialogCallbackContext{Inbox, SDL_GetWindowID(Handle.get()), Id};
        SDL_ShowSaveFileDialog(OnDialogComplete, Ctx, Handle.get(), SdlFilters.empty() ? nullptr : SdlFilters.data(),
                               static_cast<int>(SdlFilters.size()),
                               DefaultLocation.empty() ? nullptr : DefaultLocation.c_str());
        return Id;
    }

    std::uint64_t OpenFolderDialog(const std::string& DefaultLocation, bool AllowMany) override
    {
        auto Id = NextDialogRequestId.fetch_add(1, std::memory_order_relaxed);
        auto* Ctx = new DialogCallbackContext{Inbox, SDL_GetWindowID(Handle.get()), Id};
        SDL_ShowOpenFolderDialog(OnDialogComplete, Ctx, Handle.get(),
                                 DefaultLocation.empty() ? nullptr : DefaultLocation.c_str(), AllowMany);
        return Id;
    }

    void Wake() override
    {
        PushWakeEvent(SDL_GetWindowID(Handle.get()));
    }
};

class SdlWindowHost final : public WindowHost
{
public:
    std::unique_ptr<HostWindow> Create(const WindowConfig& C) override
    {
        return std::make_unique<SdlWindow>(C);
    }

    bool WaitEvents(int Timeout) override
    {
        return SdlWindow::WaitAnyEvent(Timeout);
    }

    std::string ShowMessageBox(const std::string& Title, const std::string& Message, MessageBoxKind Kind,
                               const std::vector<std::string>& Buttons) override
    {
        return ShowSdlMessageBox(nullptr, Title, Message, Kind, Buttons);
    }

    void WakeAll() override
    {
        PushWakeEvent(0);
    }
};
} // namespace

std::shared_ptr<WindowHost> CreateSdlWindowHost()
{
    return std::make_shared<SdlWindowHost>();
}
} // namespace Feather
