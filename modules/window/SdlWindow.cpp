#include "Window.hpp"
#include <SDL3/SDL.h>

#include <deque>
#include <unordered_map>

namespace Feather {
namespace {
void Check(bool Ok) {
    if (!Ok) throw std::runtime_error(SDL_GetError());
}

struct VideoLease {
    VideoLease() { Check(SDL_InitSubSystem(SDL_INIT_VIDEO)); }
    ~VideoLease() { SDL_QuitSubSystem(SDL_INIT_VIDEO); }
};

class SdlWindow final : public HostWindow {
    VideoLease Video;
    std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> Handle{nullptr, SDL_DestroyWindow};
    std::deque<WindowEvent> Events;
    // SDL has one event queue. Route events across module instances and VMs on the video thread.
    static inline std::unordered_map<SDL_Window*, SdlWindow*> Windows;

    void Receive(const SDL_Event& E) {
        using K = WindowEventKind;
        WindowEvent Result{};
        switch (E.type) {
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED: Result.Kind = K::Quit; break;
        case SDL_EVENT_WINDOW_RESIZED: case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED: case SDL_EVENT_WINDOW_MINIMIZED:
        case SDL_EVENT_WINDOW_MAXIMIZED: case SDL_EVENT_WINDOW_RESTORED:
            Result.Kind = K::Resize;
            Result.Metrics = Surface();
            break;
        case SDL_EVENT_WINDOW_FOCUS_GAINED: Result.Kind = K::FocusGained; break;
        case SDL_EVENT_WINDOW_FOCUS_LOST: Result.Kind = K::FocusLost; break;
        case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP:
            Result.Kind = E.type == SDL_EVENT_KEY_DOWN ? K::KeyDown : K::KeyUp;
            Result.Text = SDL_GetKeyName(E.key.key);
            Result.Repeat = E.key.repeat;
            break;
        case SDL_EVENT_TEXT_INPUT:
            Result.Kind = K::TextInput;
            Result.Text = E.text.text;
            break;
        case SDL_EVENT_MOUSE_MOTION:
            Result.Kind = K::MouseMove;
            Result.X = E.motion.x;
            Result.Y = E.motion.y;
            Result.DeltaX = E.motion.xrel;
            Result.DeltaY = E.motion.yrel;
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
            Result.Kind = E.type == SDL_EVENT_MOUSE_BUTTON_DOWN ? K::MouseDown : K::MouseUp;
            Result.Button = E.button.button;
            Result.X = E.button.x;
            Result.Y = E.button.y;
            break;
        case SDL_EVENT_MOUSE_WHEEL: {
            Result.Kind = K::MouseWheel;
            Result.X = E.wheel.mouse_x;
            Result.Y = E.wheel.mouse_y;
            float Sign = E.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1.f : 1.f;
            Result.DeltaX = Sign * E.wheel.x;
            Result.DeltaY = Sign * E.wheel.y;
            break;
        }
        default: return;
        }
        Events.push_back(std::move(Result));
    }

public:
    explicit SdlWindow(const WindowConfig& C) {
        SDL_WindowFlags Flags = 0;
        if (C.Resizable) Flags |= SDL_WINDOW_RESIZABLE;
        if (C.Fullscreen) Flags |= SDL_WINDOW_FULLSCREEN;
        if (C.HighDpi) Flags |= SDL_WINDOW_HIGH_PIXEL_DENSITY;
        Handle.reset(SDL_CreateWindow(C.Title.c_str(), C.Width, C.Height, Flags));
        Check(Handle != nullptr);
        Windows.emplace(Handle.get(), this);
    }
    ~SdlWindow() override { Windows.erase(Handle.get()); }

    WindowSurfaceV1 Surface() override {
        WindowSurfaceV1 S{};
        SDL_Window* W = Handle.get();
        Check(SDL_GetWindowSize(W, &S.WindowWidth, &S.WindowHeight));
        Check(SDL_GetWindowSizeInPixels(W, &S.PixelWidth, &S.PixelHeight));
        S.Open = 1;
        S.Minimized = (SDL_GetWindowFlags(W) & SDL_WINDOW_MINIMIZED) != 0;
        S.PixelDensity = SDL_GetWindowPixelDensity(W);
        S.DisplayScale = SDL_GetWindowDisplayScale(W);
        auto Props = SDL_GetWindowProperties(W);
        auto Pointer = [&](const char* Key) {
            return reinterpret_cast<std::uintptr_t>(SDL_GetPointerProperty(Props, Key, nullptr));
        };
        if ((S.Window = Pointer(SDL_PROP_WINDOW_WIN32_HWND_POINTER))) S.Platform = WindowPlatform::Win32;
        else if ((S.Window = Pointer(SDL_PROP_WINDOW_COCOA_WINDOW_POINTER))) S.Platform = WindowPlatform::Cocoa;
        else if ((S.Window = Pointer(SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER))) {
            S.Platform = WindowPlatform::Wayland;
            S.Display = Pointer(SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER);
        } else if ((S.Window = static_cast<std::uintptr_t>(SDL_GetNumberProperty(Props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0)))) {
            S.Platform = WindowPlatform::X11;
            S.Display = Pointer(SDL_PROP_WINDOW_X11_DISPLAY_POINTER);
        }
        return S;
    }

    std::optional<WindowEvent> NextEvent(int Timeout) override {
        const auto Start = SDL_GetTicks();
        int Remaining = Timeout;
        while (Events.empty()) {
            SDL_Event E;
            if (Timeout == 0) {
                if (!SDL_PollEvent(&E)) return {};
            } else if (Timeout < 0) {
                Check(SDL_WaitEvent(&E));
            } else if (!SDL_WaitEventTimeout(&E, Remaining)) {
                return {};
            }
            if (E.type == SDL_EVENT_QUIT) {
                for (auto& Entry : Windows) Entry.second->Events.push_back({WindowEventKind::Quit});
            } else if (auto It = Windows.find(SDL_GetWindowFromEvent(&E)); It != Windows.end()) {
                It->second->Receive(E);
            }
            if (Timeout > 0 && Events.empty()) {
                auto Elapsed = SDL_GetTicks() - Start;
                if (Elapsed >= static_cast<Uint64>(Timeout)) return {};
                Remaining = Timeout - static_cast<int>(Elapsed);
            }
        }
        auto E = std::move(Events.front());
        Events.pop_front();
        return E;
    }

    void SetTitle(const std::string& S) override { Check(SDL_SetWindowTitle(Handle.get(), S.c_str())); }
    void SetSize(int W, int H) override { Check(SDL_SetWindowSize(Handle.get(), W, H)); }
    void SetFullscreen(bool V) override { Check(SDL_SetWindowFullscreen(Handle.get(), V)); }
    void SetResizable(bool V) override { Check(SDL_SetWindowResizable(Handle.get(), V)); }
    void CaptureMouse(bool V) override { Check(SDL_CaptureMouse(V)); }
    void SetCursorVisible(bool V) override { Check(V ? SDL_ShowCursor() : SDL_HideCursor()); }
    void StartTextInput() override { Check(SDL_StartTextInput(Handle.get())); }
    void StopTextInput() override { Check(SDL_StopTextInput(Handle.get())); }
    std::string GetClipboardText() override {
        std::unique_ptr<char, decltype(&SDL_free)> Text(SDL_GetClipboardText(), SDL_free);
        Check(Text != nullptr);
        return Text.get();
    }
    void SetClipboardText(const std::string& S) override { Check(SDL_SetClipboardText(S.c_str())); }
};

class SdlWindowHost final : public WindowHost {
public:
    std::unique_ptr<HostWindow> Create(const WindowConfig& C) override {
        return std::make_unique<SdlWindow>(C);
    }
};
}

std::shared_ptr<WindowHost> CreateSdlWindowHost() { return std::make_shared<SdlWindowHost>(); }
}
