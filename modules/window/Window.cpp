#include "Window.hpp"

#include <cmath>
#include <limits>

namespace Feather {
namespace {
using T = NativeValueType;
int Integer(const Value& V, int Minimum) {
    if (!V.IsNumeric()) throw std::invalid_argument("expected an integer");
    double N = V.AsNumber();
    if (!(N >= Minimum && N <= std::numeric_limits<int>::max() && std::trunc(N) == N))
        throw std::invalid_argument("window dimension or timeout is out of range");
    return static_cast<int>(N);
}

WindowConfig ParseConfig(const Value& V) {
    WindowConfig C;
    if (V.GetType() == ValueType::Null) return C;
    if (!V.IsScriptObject() || V.AsScriptObject()->IsArray()) throw std::invalid_argument("expected window config object");
    auto Field = [&](const char* Name) { return V.AsScriptObject()->GetRaw(Value::String(Name)); };
    if (auto X = Field("Title")) C.Title = X->AsString();
    if (auto X = Field("Width")) C.Width = Integer(*X, 1);
    if (auto X = Field("Height")) C.Height = Integer(*X, 1);
    if (auto X = Field("Resizable")) C.Resizable = X->AsBool();
    if (auto X = Field("Fullscreen")) C.Fullscreen = X->AsBool();
    if (auto X = Field("HighDpi")) C.HighDpi = X->AsBool();
    return C;
}

struct Window {
    std::unique_ptr<HostWindow> Backend;
    WindowSurfaceV1 Previous{};

    explicit Window(std::unique_ptr<HostWindow> B) : Backend(std::move(B)) {
        if (!Backend) throw std::runtime_error("window creation failed");
    }
    HostWindow& Require() {
        if (!Backend) throw std::runtime_error("window is closed");
        return *Backend;
    }
    WindowSurfaceV1 Snapshot() {
        auto S = Backend ? Backend->Surface() : WindowSurfaceV1{};
        S.Open = Backend != nullptr;
        S.Version = Previous.Version;
        if (!S.Version || S != Previous) ++S.Version;
        return Previous = S;
    }
    void Close() { Backend.reset(); }
    bool IsOpen() const { return Backend != nullptr; }
};

struct EventSnapshot {
    WindowEvent Event;
    Value Metrics;
};
}

extern "C" FEATHER_NATIVE_EXPORT std::uint32_t FeatherGetWindowSurfaceV1(
    const Value* V, WindowSurfaceV1* Out, std::uint32_t Bytes) noexcept {
    if (!V || !Out || Bytes < sizeof(*Out)) return 0;
    try {
        if (V->GetType() != ValueType::Object || V->IsScriptObject()) return 0;
        const auto& Obj = V->AsNativeObject();
        auto* Class = Obj ? Obj->GetInstanceClass() : nullptr;
        if (!Class || Class->GetId() != NativeTypeId{WindowModuleGuid, "Window"}) return 0;
        auto& Type = dynamic_cast<NativeClass<Window>&>(*Class);
        *Out = Type.Get(*V).Snapshot();
        return 1;
    } catch (...) { return 0; }
}

void ExportWindow(NativeRegistry& Registry, std::shared_ptr<WindowHost> Host) {
    auto Metrics = Registry.Class<WindowSurfaceV1>("WindowMetrics");
    Metrics.Property("WindowWidth", T::Number, [](const WindowSurfaceV1& S) { return Value::Number(S.WindowWidth); });
    Metrics.Property("WindowHeight", T::Number, [](const WindowSurfaceV1& S) { return Value::Number(S.WindowHeight); });
    Metrics.Property("PixelWidth", T::Number, [](const WindowSurfaceV1& S) { return Value::Number(S.PixelWidth); });
    Metrics.Property("PixelHeight", T::Number, [](const WindowSurfaceV1& S) { return Value::Number(S.PixelHeight); });
    Metrics.Property("PixelDensity", T::Number, [](const WindowSurfaceV1& S) { return Value::Number(S.PixelDensity); });
    Metrics.Property("DisplayScale", T::Number, [](const WindowSurfaceV1& S) { return Value::Number(S.DisplayScale); });
    Metrics.Property("Minimized", T::Bool, [](const WindowSurfaceV1& S) { return Value::Bool(S.Minimized); });

    using K = WindowEventKind;
    auto Base = Registry.Class<EventSnapshot>("WindowEvent");
    auto Kind = Base.Enum("Kind", {
        {"Quit", static_cast<int>(K::Quit)},
        {"Resize", static_cast<int>(K::Resize)},
        {"KeyDown", static_cast<int>(K::KeyDown)},
        {"KeyUp", static_cast<int>(K::KeyUp)},
        {"TextInput", static_cast<int>(K::TextInput)},
        {"MouseMove", static_cast<int>(K::MouseMove)},
        {"MouseDown", static_cast<int>(K::MouseDown)},
        {"MouseUp", static_cast<int>(K::MouseUp)},
        {"MouseWheel", static_cast<int>(K::MouseWheel)},
        {"FocusGained", static_cast<int>(K::FocusGained)},
        {"FocusLost", static_cast<int>(K::FocusLost)},
    });
    Base.Property("Type", Kind, [](const EventSnapshot& S) { return Value::Number(static_cast<int>(S.Event.Kind)); });
    auto Resize = Registry.DerivedClass("ResizeEvent", Base.Key);
    Resize.Property("Metrics", Metrics.Key.Id, [](const EventSnapshot& S) { return S.Metrics; });
    auto Key = Registry.DerivedClass("KeyEvent", Base.Key);
    Key.Property("Key", T::String, [](const EventSnapshot& S) { return Value::String(S.Event.Text); });
    Key.Property("Repeat", T::Bool, [](const EventSnapshot& S) { return Value::Bool(S.Event.Repeat); });
    auto TextInput = Registry.DerivedClass("TextInputEvent", Base.Key);
    TextInput.Property("Text", T::String, [](const EventSnapshot& S) { return Value::String(S.Event.Text); });
    auto Mouse = Registry.DerivedClass("MouseEvent", Base.Key);
    Mouse.Property("X", T::Number, [](const EventSnapshot& S) { return Value::Number(S.Event.X); });
    Mouse.Property("Y", T::Number, [](const EventSnapshot& S) { return Value::Number(S.Event.Y); });
    Mouse.Property("DeltaX", T::Number, [](const EventSnapshot& S) { return Value::Number(S.Event.DeltaX); });
    Mouse.Property("DeltaY", T::Number, [](const EventSnapshot& S) { return Value::Number(S.Event.DeltaY); });
    Mouse.Property("Button", T::Number, [](const EventSnapshot& S) { return Value::Number(S.Event.Button); });

    auto EventValue = [Base = Base.Key, Resize = Resize.Key, Key = Key.Key, Text = TextInput.Key,
                       Mouse = Mouse.Key, Metrics = Metrics.Key](Vm& M, std::optional<WindowEvent> E) -> Value {
        if (!E) return {};
        EventSnapshot S{std::move(*E), {}};
        switch (S.Event.Kind) {
        case K::Quit: case K::FocusGained: case K::FocusLost:
            return Base.In(M).New(std::move(S));
        case K::Resize:
            S.Metrics = Metrics.In(M).New(S.Event.Metrics);
            return Resize.In(M).New(std::move(S));
        case K::KeyDown: case K::KeyUp:
            return Key.In(M).New(std::move(S));
        case K::TextInput:
            return Text.In(M).New(std::move(S));
        case K::MouseMove: case K::MouseWheel: case K::MouseDown: case K::MouseUp:
            return Mouse.In(M).New(std::move(S));
        }
        throw std::logic_error("invalid window event");
    };
    auto W = Registry.Class<Window>("Window");
    auto WindowKey = W.Key;
    Registry.Function("Create", {WindowKey.Id, {{"config", T::Dynamic, Value{}}}}, [WindowKey, Host](NativeCallFrame& F) {
        return WindowKey.In(F.Machine()).New(Host->Create(ParseConfig(F.ArgumentOrDefault(0))));
    });
    W.Method<&Window::IsOpen>("IsOpen");
    W.Method<&Window::Close>("Close");
    auto Method = [&](const char* Name, NativeSignature Signature, auto Body) {
        W.Method(Name, Signature, [WindowKey, Body](NativeCallFrame& F) {
            return Body(WindowKey.In(F.Machine()).Get(F.Receiver()), F);
        });
    };
    Method("GetMetrics", {Metrics.Key.Id, {}}, [Key = Metrics.Key](Window& W, NativeCallFrame& F) {
        return Key.In(F.Machine()).New(W.Snapshot());
    });
    Method("PollEvent", {Base.Key.Id, {}}, [EventValue](Window& W, NativeCallFrame& F) {
        return EventValue(F.Machine(), W.Require().NextEvent(0));
    });
    Method("WaitEvent", {Base.Key.Id, {{"timeoutMs", T::Number, Value::Number(-1)}}}, [EventValue](Window& W, NativeCallFrame& F) {
        return EventValue(F.Machine(), W.Require().NextEvent(Integer(F.ArgumentOrDefault(0), -1)));
    });
    Method("SetSize", {T::Void, {{"width", T::Number}, {"height", T::Number}}}, [](Window& W, NativeCallFrame& F) {
        W.Require().SetSize(Integer(F.Argument(0), 1), Integer(F.Argument(1), 1));
        return Value{};
    });
    Method("SetTitle", {T::Void, {{"title", T::String}}}, [](Window& W, NativeCallFrame& F) {
        W.Require().SetTitle(F.Argument(0).AsString());
        return Value{};
    });
    Method("SetFullscreen", {T::Void, {{"enabled", T::Bool}}}, [](Window& W, NativeCallFrame& F) {
        W.Require().SetFullscreen(F.Argument(0).AsBool());
        return Value{};
    });
    Method("SetResizable", {T::Void, {{"enabled", T::Bool}}}, [](Window& W, NativeCallFrame& F) {
        W.Require().SetResizable(F.Argument(0).AsBool());
        return Value{};
    });
    Method("CaptureMouse", {T::Void, {{"captured", T::Bool}}}, [](Window& W, NativeCallFrame& F) {
        W.Require().CaptureMouse(F.Argument(0).AsBool());
        return Value{};
    });
    Method("SetCursorVisible", {T::Void, {{"visible", T::Bool}}}, [](Window& W, NativeCallFrame& F) {
        W.Require().SetCursorVisible(F.Argument(0).AsBool());
        return Value{};
    });
    Method("StartTextInput", {T::Void, {}}, [](Window& W, NativeCallFrame&) {
        W.Require().StartTextInput();
        return Value{};
    });
    Method("StopTextInput", {T::Void, {}}, [](Window& W, NativeCallFrame&) {
        W.Require().StopTextInput();
        return Value{};
    });
    Method("GetClipboardText", {T::String, {}}, [](Window& W, NativeCallFrame&) {
        return Value::String(W.Require().GetClipboardText());
    });
    Method("SetClipboardText", {T::Void, {{"text", T::String}}}, [](Window& W, NativeCallFrame& F) {
        W.Require().SetClipboardText(F.Argument(0).AsString());
        return Value{};
    });
}
}
