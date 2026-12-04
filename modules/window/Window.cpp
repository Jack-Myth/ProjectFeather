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

Value Metrics(Vm& Machine, const WindowSurfaceV1& S) {
    auto* M = Machine.CreateScriptObject();
    M->SetRaw(Value::String("WindowWidth"), Value::Number(S.WindowWidth));
    M->SetRaw(Value::String("WindowHeight"), Value::Number(S.WindowHeight));
    M->SetRaw(Value::String("PixelWidth"), Value::Number(S.PixelWidth));
    M->SetRaw(Value::String("PixelHeight"), Value::Number(S.PixelHeight));
    M->SetRaw(Value::String("PixelDensity"), Value::Number(S.PixelDensity));
    M->SetRaw(Value::String("DisplayScale"), Value::Number(S.DisplayScale));
    M->SetRaw(Value::String("Minimized"), Value::Bool(S.Minimized));
    return Value::FromScript(M);
}

Value Event(Vm& Machine, const std::optional<WindowEvent>& Input) {
    if (!Input) return {};
    const auto& E = *Input;
    auto* O = Machine.CreateScriptObject();
    auto Set = [&](const char* Key, Value V) { O->SetRaw(Value::String(Key), std::move(V)); };
    using K = WindowEventKind;
    const char* Name;
    switch (E.Kind) {
    case K::Quit: Name = "Quit"; break;
    case K::FocusGained: Name = "FocusGained"; break;
    case K::FocusLost: Name = "FocusLost"; break;
    case K::Resize:
        Name = "Resize";
        Set("Metrics", Metrics(Machine, E.Metrics));
        break;
    case K::KeyDown: case K::KeyUp:
        Name = E.Kind == K::KeyDown ? "KeyDown" : "KeyUp";
        Set("Key", Value::String(E.Text));
        Set("Repeat", Value::Bool(E.Repeat));
        break;
    case K::TextInput:
        Name = "TextInput";
        Set("Text", Value::String(E.Text));
        break;
    case K::MouseMove: case K::MouseWheel:
        Name = E.Kind == K::MouseMove ? "MouseMove" : "MouseWheel";
        Set("X", Value::Number(E.X));
        Set("Y", Value::Number(E.Y));
        Set("DeltaX", Value::Number(E.DeltaX));
        Set("DeltaY", Value::Number(E.DeltaY));
        break;
    case K::MouseDown: case K::MouseUp:
        Name = E.Kind == K::MouseDown ? "MouseDown" : "MouseUp";
        Set("X", Value::Number(E.X));
        Set("Y", Value::Number(E.Y));
        Set("Button", Value::Number(E.Button));
        break;
    default: throw std::logic_error("invalid window event");
    }
    Set("Type", Value::String(Name));
    return Value::FromScript(O);
}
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
    auto W = Registry.Class<Window>("Window");
    auto Key = W.Key;
    Registry.Function("Create", {Key.Id, {{"config", T::Dynamic, Value{}}}}, [Key, Host](NativeCallFrame& F) {
        return Key.In(F.Machine()).New(Host->Create(ParseConfig(F.ArgumentOrDefault(0))));
    });
    W.Method<&Window::IsOpen>("IsOpen");
    W.Method<&Window::Close>("Close");
    auto Method = [&](const char* Name, NativeSignature Signature, Value (*Body)(Window&, NativeCallFrame&)) {
        W.Method(Name, Signature, [Key, Body](NativeCallFrame& F) {
            return Body(Key.In(F.Machine()).Get(F.Receiver()), F);
        });
    };
    Method("GetMetrics", {T::Unspecified, {}}, [](Window& W, NativeCallFrame& F) {
        return Metrics(F.Machine(), W.Snapshot());
    });
    Method("PollEvent", {T::Unspecified, {}}, [](Window& W, NativeCallFrame& F) {
        return Event(F.Machine(), W.Require().NextEvent(0));
    });
    Method("WaitEvent", {T::Unspecified, {{"timeoutMs", T::Number, Value::Number(-1)}}}, [](Window& W, NativeCallFrame& F) {
        return Event(F.Machine(), W.Require().NextEvent(Integer(F.ArgumentOrDefault(0), -1)));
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
