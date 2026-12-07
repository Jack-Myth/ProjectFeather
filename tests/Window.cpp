#include "../modules/window/Window.hpp"
#include <Feather/Compiler.h>
#include <Feather/Config.h>
#if FEATHER_ENABLE_AOT
#include <Feather/Aot.h>
#endif
#include <Feather/Import.h>

#include <fstream>
#include <iostream>

using namespace Feather;
namespace {
void Check(bool Ok, const char* Message) {
    if (!Ok) throw std::runtime_error(Message);
}
struct State {
    int Created{}, Destroyed{}, TextSteps{};
    bool Renamed{}, FullscreenChanged{}, ResizableChanged{}, Captured{}, CursorHidden{};
    std::vector<int> Waits;
    std::string Clipboard;
};

class MockWindow final : public HostWindow {
    State& Calls;
    int Width, Height;
    std::size_t Index{};
public:
    MockWindow(State& S, const WindowConfig& C) : Calls(S), Width(C.Width), Height(C.Height) {}
    ~MockWindow() override { ++Calls.Destroyed; }
    WindowSurfaceV1 Surface() override {
        return {WindowPlatform::X11, 42, 57, Width, Height, Width*2, Height*2, 2, 1.5f, 1, 1};
    }
    std::optional<WindowEvent> NextEvent(int Timeout) override {
        using K = WindowEventKind;
        constexpr K Sequence[] = {K::Quit, K::Resize, K::KeyDown, K::KeyUp, K::TextInput, K::MouseMove,
                                  K::MouseDown, K::MouseUp, K::MouseWheel, K::FocusGained, K::FocusLost};
        Calls.Waits.push_back(Timeout);
        if (Index == std::size(Sequence)) return {};
        auto Kind = Sequence[Index++];
        return WindowEvent{Kind, Kind == K::TextInput ? "输入" : "Escape", Kind == K::KeyDown,
                           12, 14, -1, 2, 3, Surface()};
    }
    void SetSize(int W, int H) override { Width = W; Height = H; }
    void SetTitle(const std::string& V) override { Calls.Renamed = V == "Updated"; }
    void SetFullscreen(bool V) override { Calls.FullscreenChanged = !V; }
    void SetResizable(bool V) override { Calls.ResizableChanged = V; }
    void CaptureMouse(bool V) override { Calls.Captured = V; }
    void SetCursorVisible(bool V) override { Calls.CursorHidden = !V; }
    void StartTextInput() override { Check(Calls.TextSteps++ == 0, "start text"); }
    void StopTextInput() override { Check(Calls.TextSteps++ == 1, "stop text"); }
    std::string GetClipboardText() override { return Calls.Clipboard; }
    void SetClipboardText(const std::string& S) override { Calls.Clipboard = S; }
};
class MockHost final : public WindowHost {
public:
    State Calls;
    std::unique_ptr<HostWindow> Create(const WindowConfig& C) override {
        if (Calls.Created++ != 1) {
            Check(C.Title == "Feather" && C.Width == 1280 && C.Height == 720 && C.Resizable &&
                  !C.Fullscreen && C.HighDpi, "default options");
        } else {
            Check(C.Title == "Example" && C.Width == 80 && C.Height == 60 && !C.Resizable &&
                  C.Fullscreen && !C.HighDpi, "config options");
        }
        return std::make_unique<MockWindow>(Calls, C);
    }
};
}

int RunWindowTests(int Count, char** Args) {
    try {
        Check(Count == 2 || Count == 3, "expected compiled window fixture");
        std::string_view Mode = Count == 3 ? Args[2] : "";
        CompiledProgram P;
#if FEATHER_ENABLE_AOT
        auto Native = Mode == "--aot" ? Aot::NativeImage::Load(Args[1]) : nullptr;
        if (Native) P = Native->Program;
        else
#endif
        {
            std::ifstream File(Args[1], std::ios::binary);
            Check(File.good(), "cannot open window fixture");
            std::vector<std::uint8_t> Bytes{std::istreambuf_iterator<char>(File), {}};
            P = DeserializeProgram(Bytes);
        }
        auto Host = std::make_shared<MockHost>();
        NativeRegistry R(WindowModuleGuid, "window");
        ExportWindow(R, Host);
        Vm M(P.Program);
        M.SetJitMode(Mode == "--jit" ? JitMode::Eager : JitMode::Off);
#if FEATHER_ENABLE_AOT
        if (Native) Native->Bind(M);
#endif
        auto Module = R.Install(M);
        RegisterModuleImport(M, [Module](auto, auto) { return Module; });
        auto Init = P.Initialize(M);
        if (Init.IsError()) throw std::runtime_error(static_cast<ErrorObject*>(Init.AsObject())->GetMessage());
        auto Result = M.Run(P.Functions.at("Exercise"));
        if (Result.IsError()) throw std::runtime_error(static_cast<ErrorObject*>(Result.AsObject())->GetMessage());
        auto& S = Host->Calls;
        Check(Result.AsBool() && S.Created == 2 && S.Destroyed == 2 && S.Renamed &&
              S.FullscreenChanged && S.ResizableChanged && S.Captured && S.CursorHidden &&
              S.TextSteps == 2, "host operations");
        Check(S.Waits == std::vector<int>{-1,0,0,0,0,0,0,0,0,0,0,17,0}, "wait timeouts");
        auto Factory = Module.AsNativeObject()->GetMember(Value::String("Create")).AsNativeObject();
        auto Window = Factory->Call({});
        WindowSurfaceV1 Snapshot{};
        Check(FeatherGetWindowSurfaceV1(&Window, &Snapshot, sizeof Snapshot) &&
              Snapshot.Platform == WindowPlatform::X11 && Snapshot.Display == 42 && Snapshot.Window == 57 &&
              Snapshot.WindowWidth == 1280 && Snapshot.PixelWidth == 2560 && Snapshot.Minimized &&
              Snapshot.Open && Snapshot.Version, "mock native surface");
        Window = {};
        Check(S.Destroyed == 3, "implicit close on last reference");
    } catch (const std::exception& E) { std::cerr << E.what() << '\n'; return 1; }
    return 0;
}
