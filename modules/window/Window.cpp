// 将窗口子系统的 Window、WindowMetrics、WindowEvent 继承体系与全局函数绑定至 Feather 脚本虚拟机，
// 并实现跨模块查询窗口表面信息的 C ABI 入口 FeatherGetWindowSurfaceV1。
#include "Window.hpp"

#include <cmath>
#include <limits>

namespace Feather
{
namespace
{
using T = NativeValueType;

int Integer(const Value& V, int Minimum)
{
    if (!V.IsNumeric())
        throw std::invalid_argument("expected an integer");
    double N = V.AsNumber();
    if (!(N >= Minimum && N <= std::numeric_limits<int>::max() && std::trunc(N) == N))
        throw std::invalid_argument("window dimension or timeout is out of range");
    return static_cast<int>(N);
}

int SignedInteger(const Value& V)
{
    if (!V.IsNumeric())
        throw std::invalid_argument("expected an integer");
    double N = V.AsNumber();
    if (!(N >= std::numeric_limits<int>::min() && N <= std::numeric_limits<int>::max() && std::trunc(N) == N))
        throw std::invalid_argument("window coordinate is out of range");
    return static_cast<int>(N);
}

std::vector<FileDialogFilter> ParseFilters(const Value& V)
{
    std::vector<FileDialogFilter> Out;
    if (V.GetType() == ValueType::Null)
        return Out;
    if (!V.IsScriptObject() || !V.AsScriptObject()->IsArray())
        throw std::invalid_argument("expected array of file dialog filters");
    auto* Arr = V.AsScriptObject();
    auto Len = Arr->GetArrayLength();
    Out.reserve(Len);
    for (std::size_t I = 0; I < Len; ++I)
    {
        auto Item = Arr->GetArrayElement(I);
        if (!Item.IsScriptObject() || Item.AsScriptObject()->IsArray())
            throw std::invalid_argument("expected filter object with Name and Pattern");
        auto Name = Item.AsScriptObject()->GetRaw(Value::String("Name"));
        auto Pattern = Item.AsScriptObject()->GetRaw(Value::String("Pattern"));
        if (!Name || !Pattern)
            throw std::invalid_argument("filter object requires Name and Pattern");
        Out.push_back({Name->AsString(), Pattern->AsString()});
    }
    return Out;
}

WindowConfig ParseConfig(const Value& V)
{
    WindowConfig C;
    if (V.GetType() == ValueType::Null)
        return C;
    if (!V.IsScriptObject() || V.AsScriptObject()->IsArray())
        throw std::invalid_argument("expected window config object");
    auto Field = [&](const char* Name)
    {
        return V.AsScriptObject()->GetRaw(Value::String(Name));
    };
    if (auto X = Field("Title"))
        C.Title = X->AsString();
    if (auto X = Field("Width"))
        C.Width = Integer(*X, 1);
    if (auto X = Field("Height"))
        C.Height = Integer(*X, 1);
    if (auto X = Field("Resizable"))
        C.Resizable = X->AsBool();
    if (auto X = Field("Fullscreen"))
        C.Fullscreen = X->AsBool();
    if (auto X = Field("HighDpi"))
        C.HighDpi = X->AsBool();
    if (auto X = Field("Hidden"))
        C.Hidden = X->AsBool();
    return C;
}

// 脚本侧 Window 对象包装，持有后端 HostWindow 并维护表面版本号以供 swapchain 感知尺寸/状态变化。
struct Window
{
    std::unique_ptr<HostWindow> Backend;
    WindowSurfaceV1 Previous{};

    explicit Window(std::unique_ptr<HostWindow> B) : Backend(std::move(B))
    {
        if (!Backend)
            throw std::runtime_error("window creation failed");
    }

    HostWindow& Require()
    {
        if (!Backend)
            throw std::runtime_error("window is closed");
        return *Backend;
    }

    // 获取当前窗口表面快照；若表面度量较上次发生变化则递增版本号。
    WindowSurfaceV1 Snapshot()
    {
        auto S = Backend ? Backend->Surface() : WindowSurfaceV1{};
        S.Open = Backend != nullptr;
        S.Version = Previous.Version;
        if (!S.Version || S != Previous)
            ++S.Version;
        return Previous = S;
    }

    void Close()
    {
        Backend.reset();
    }

    bool IsOpen() const
    {
        return Backend != nullptr;
    }
};

struct EventSnapshot
{
    WindowEvent Event;
    Value Metrics;
};
} // namespace

// C ABI 导出入口：验证脚本 Value 为 Window 原生实例后填充 WindowSurfaceV1。
extern "C" FEATHER_NATIVE_EXPORT std::uint32_t FeatherGetWindowSurfaceV1(const Value* V, WindowSurfaceV1* Out,
                                                                         std::uint32_t Bytes) noexcept
{
    if (!V || !Out || Bytes < sizeof(*Out))
        return 0;
    try
    {
        if (V->GetType() != ValueType::Object || V->IsScriptObject())
            return 0;
        const auto& Obj = V->AsNativeObject();
        auto* Class = Obj ? Obj->GetInstanceClass() : nullptr;
        if (!Class || Class->GetId() != NativeTypeId{WindowModuleGuid, "Window"})
            return 0;
        auto& Type = dynamic_cast<NativeClass<Window>&>(*Class);
        *Out = Type.Get(*V).Snapshot();
        return 1;
    }
    catch (...)
    {
        return 0;
    }
}

// 向 NativeRegistry 注册 WindowMetrics、WindowEvent 及其派生事件类、Window 类与模块级函数。
void ExportWindow(NativeRegistry& Registry, std::shared_ptr<WindowHost> Host)
{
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
                                      {"TextEditing", static_cast<int>(K::TextEditing)},
                                      {"MouseMove", static_cast<int>(K::MouseMove)},
                                      {"MouseDown", static_cast<int>(K::MouseDown)},
                                      {"MouseUp", static_cast<int>(K::MouseUp)},
                                      {"MouseWheel", static_cast<int>(K::MouseWheel)},
                                      {"FocusGained", static_cast<int>(K::FocusGained)},
                                      {"FocusLost", static_cast<int>(K::FocusLost)},
                                      {"DropFile", static_cast<int>(K::DropFile)},
                                      {"FileDialog", static_cast<int>(K::FileDialog)},
                                      {"MouseEnter", static_cast<int>(K::MouseEnter)},
                                      {"MouseLeave", static_cast<int>(K::MouseLeave)},
                                      {"Wake", static_cast<int>(K::Wake)},
                                  });
    Base.Property("Type", Kind, [](const EventSnapshot& S) { return Value::Number(static_cast<int>(S.Event.Kind)); });
    auto Resize = Registry.DerivedClass("ResizeEvent", Base.Key);
    Resize.Property("Metrics", Metrics.Key.Id, [](const EventSnapshot& S) { return S.Metrics; });
    auto Key = Registry.DerivedClass("KeyEvent", Base.Key);
    Key.Property("Key", T::String, [](const EventSnapshot& S) { return Value::String(S.Event.Text); });
    Key.Property("Repeat", T::Bool, [](const EventSnapshot& S) { return Value::Bool(S.Event.Repeat); });
    Key.Property("Ctrl", T::Bool, [](const EventSnapshot& S) { return Value::Bool(S.Event.Ctrl); });
    Key.Property("Shift", T::Bool, [](const EventSnapshot& S) { return Value::Bool(S.Event.Shift); });
    Key.Property("Alt", T::Bool, [](const EventSnapshot& S) { return Value::Bool(S.Event.Alt); });
    Key.Property("Super", T::Bool, [](const EventSnapshot& S) { return Value::Bool(S.Event.Super); });
    auto TextInput = Registry.DerivedClass("TextInputEvent", Base.Key);
    TextInput.Property("Text", T::String, [](const EventSnapshot& S) { return Value::String(S.Event.Text); });
    auto TextEditing = Registry.DerivedClass("TextEditingEvent", Base.Key);
    TextEditing.Property("Text", T::String, [](const EventSnapshot& S) { return Value::String(S.Event.Text); });
    TextEditing.Property("Start", T::Number, [](const EventSnapshot& S) { return Value::Number(S.Event.Start); });
    TextEditing.Property("Length", T::Number, [](const EventSnapshot& S) { return Value::Number(S.Event.Length); });
    auto Mouse = Registry.DerivedClass("MouseEvent", Base.Key);
    Mouse.Property("X", T::Number, [](const EventSnapshot& S) { return Value::Number(S.Event.X); });
    Mouse.Property("Y", T::Number, [](const EventSnapshot& S) { return Value::Number(S.Event.Y); });
    Mouse.Property("DeltaX", T::Number, [](const EventSnapshot& S) { return Value::Number(S.Event.DeltaX); });
    Mouse.Property("DeltaY", T::Number, [](const EventSnapshot& S) { return Value::Number(S.Event.DeltaY); });
    Mouse.Property("Button", T::Number, [](const EventSnapshot& S) { return Value::Number(S.Event.Button); });
    Mouse.Property("Clicks", T::Number, [](const EventSnapshot& S) { return Value::Number(S.Event.Clicks); });
    auto DropFile = Registry.DerivedClass("DropFileEvent", Base.Key);
    DropFile.Property("Path", T::String, [](const EventSnapshot& S) { return Value::String(S.Event.Text); });
    DropFile.Property("X", T::Number, [](const EventSnapshot& S) { return Value::Number(S.Event.X); });
    DropFile.Property("Y", T::Number, [](const EventSnapshot& S) { return Value::Number(S.Event.Y); });
    auto FileDialog = Registry.DerivedClass("FileDialogEvent", Base.Key);
    FileDialog.Property("RequestId", T::Number,
                        [](const EventSnapshot& S) { return Value::Number(static_cast<double>(S.Event.RequestId)); });
    FileDialog.Property("Error", T::String, [](const EventSnapshot& S) { return Value::String(S.Event.Text); });
    FileDialog.Method("GetPaths", {FileDialog.Type("Array<string>"), {}},
                      [DialogKey = FileDialog.Key](NativeCallFrame& F)
                      {
                          const auto& S = DialogKey.In(F.Machine()).Get(F.Receiver());
                          auto* Arr = F.Machine().CreateArray(F.Machine().PrimitiveDescriptor(ValueType::String));
                          for (const auto& P : S.Event.Paths)
                              Arr->AppendArray(Value::String(P));
                          return Value::FromScript(Arr);
                      });

    // 根据事件类型将底层 WindowEvent 包装为对应派生类的脚本对象。
    auto EventValue = [Base = Base.Key, Resize = Resize.Key, Key = Key.Key, Text = TextInput.Key,
                       Editing = TextEditing.Key, Mouse = Mouse.Key, Drop = DropFile.Key, Dialog = FileDialog.Key,
                       Metrics = Metrics.Key](Vm& M, std::optional<WindowEvent> E) -> Value
    {
        if (!E)
            return {};
        EventSnapshot S{std::move(*E), {}};
        switch (S.Event.Kind)
        {
        case K::MouseEnter:
        case K::MouseLeave:
        case K::Quit:
        case K::FocusGained:
        case K::FocusLost:
        case K::Wake:
            return Base.In(M).New(std::move(S));
        case K::Resize:
            S.Metrics = Metrics.In(M).New(S.Event.Metrics);
            return Resize.In(M).New(std::move(S));
        case K::KeyDown:
        case K::KeyUp:
            return Key.In(M).New(std::move(S));
        case K::TextInput:
            return Text.In(M).New(std::move(S));
        case K::TextEditing:
            return Editing.In(M).New(std::move(S));
        case K::MouseMove:
        case K::MouseWheel:
        case K::MouseDown:
        case K::MouseUp:
            return Mouse.In(M).New(std::move(S));
        case K::DropFile:
            return Drop.In(M).New(std::move(S));
        case K::FileDialog:
            return Dialog.In(M).New(std::move(S));
        }
        throw std::logic_error("invalid window event");
    };
    auto W = Registry.Class<Window>("Window");
    auto Cursor = W.Enum("Cursor", {
                                       {"Default", static_cast<int>(CursorKind::Default)},
                                       {"Text", static_cast<int>(CursorKind::Text)},
                                       {"Wait", static_cast<int>(CursorKind::Wait)},
                                       {"Crosshair", static_cast<int>(CursorKind::Crosshair)},
                                       {"Progress", static_cast<int>(CursorKind::Progress)},
                                       {"Pointer", static_cast<int>(CursorKind::Pointer)},
                                       {"Move", static_cast<int>(CursorKind::Move)},
                                       {"NotAllowed", static_cast<int>(CursorKind::NotAllowed)},
                                       {"ResizeNWSE", static_cast<int>(CursorKind::ResizeNWSE)},
                                       {"ResizeNESW", static_cast<int>(CursorKind::ResizeNESW)},
                                       {"ResizeEW", static_cast<int>(CursorKind::ResizeEW)},
                                       {"ResizeNS", static_cast<int>(CursorKind::ResizeNS)},
                                   });
    auto WindowKey = W.Key;
    Registry.Function("Create", {WindowKey.Id, {{"config", T::Dynamic, Value{}}}}, [WindowKey, Host](NativeCallFrame& F)
                      { return WindowKey.In(F.Machine()).New(Host->Create(ParseConfig(F.ArgumentOrDefault(0)))); });
    Registry.Function("WaitEvents", {T::Bool, {{"timeoutMs", T::Number, Value::Number(-1)}}}, [Host](NativeCallFrame& F)
                      { return Value::Bool(Host->WaitEvents(Integer(F.ArgumentOrDefault(0), -1))); });
    Registry.Function("Wake", {T::Void, {}},
                      [Host](NativeCallFrame&)
                      {
                          Host->WakeAll();
                          return Value{};
                      });
    W.Method<&Window::IsOpen>("IsOpen");
    W.Method<&Window::Close>("Close");
    auto Method = [&](const char* Name, NativeSignature Signature, auto Body)
    {
        W.Method(Name, Signature, [WindowKey, Body](NativeCallFrame& F)
                 { return Body(WindowKey.In(F.Machine()).Get(F.Receiver()), F); });
    };
    NativeSignature MessageBoxSignature{T::String,
                                        {{"title", T::String},
                                         {"message", T::String},
                                         {"kind", T::String, Value::String("info")},
                                         {"buttons", W.Type("Array<string>"), Value{}}}};
    auto ParseMessageBoxKind = [](const std::string& Name)
    {
        if (Name == "info")
            return MessageBoxKind::Info;
        if (Name == "warning")
            return MessageBoxKind::Warning;
        if (Name == "error")
            return MessageBoxKind::Error;
        throw std::invalid_argument("expected message box kind info, warning or error");
    };
    auto ParseMessageBoxButtons = [](const Value& V) -> std::vector<std::string>
    {
        std::vector<std::string> Out;
        if (V.GetType() == ValueType::Null)
            return Out;
        if (!V.IsScriptObject() || !V.AsScriptObject()->IsArray())
            throw std::invalid_argument("expected array of button labels");
        auto* Arr = V.AsScriptObject();
        auto Len = Arr->GetArrayLength();
        Out.reserve(Len);
        for (std::size_t I = 0; I < Len; ++I)
        {
            auto Item = Arr->GetArrayElement(I);
            if (Item.GetType() != ValueType::String)
                throw std::invalid_argument("expected button label string");
            Out.push_back(Item.AsString());
        }
        return Out;
    };
    auto ShowMessageBox = [ParseMessageBoxKind, ParseMessageBoxButtons](auto& Target, NativeCallFrame& F)
    {
        auto Result = Target.ShowMessageBox(F.Argument(0).AsString(), F.Argument(1).AsString(),
                                            ParseMessageBoxKind(F.ArgumentOrDefault(2).AsString()),
                                            ParseMessageBoxButtons(F.ArgumentOrDefault(3)));
        return Value::String(std::move(Result));
    };
    Registry.Function("ShowMessageBox", MessageBoxSignature,
                      [Host, ShowMessageBox](NativeCallFrame& F) { return ShowMessageBox(*Host, F); });
    Method("ShowMessageBox", MessageBoxSignature,
           [ShowMessageBox](Window& W, NativeCallFrame& F) { return ShowMessageBox(W.Require(), F); });
    Method("GetMetrics", {Metrics.Key.Id, {}},
           [Key = Metrics.Key](Window& W, NativeCallFrame& F) { return Key.In(F.Machine()).New(W.Snapshot()); });
    Method("PollEvent", {Base.Key.Id, {}},
           [EventValue](Window& W, NativeCallFrame& F) { return EventValue(F.Machine(), W.Require().NextEvent(0)); });
    Method("WaitEvent", {Base.Key.Id, {{"timeoutMs", T::Number, Value::Number(-1)}}},
           [EventValue](Window& W, NativeCallFrame& F)
           { return EventValue(F.Machine(), W.Require().NextEvent(Integer(F.ArgumentOrDefault(0), -1))); });
    Method("SetSize", {T::Void, {{"width", T::Number}, {"height", T::Number}}},
           [](Window& W, NativeCallFrame& F)
           {
               W.Require().SetSize(Integer(F.Argument(0), 1), Integer(F.Argument(1), 1));
               return Value{};
           });
    Method("SetTitle", {T::Void, {{"title", T::String}}},
           [](Window& W, NativeCallFrame& F)
           {
               W.Require().SetTitle(F.Argument(0).AsString());
               return Value{};
           });
    Method("SetFullscreen", {T::Void, {{"enabled", T::Bool}}},
           [](Window& W, NativeCallFrame& F)
           {
               W.Require().SetFullscreen(F.Argument(0).AsBool());
               return Value{};
           });
    Method("SetResizable", {T::Void, {{"enabled", T::Bool}}},
           [](Window& W, NativeCallFrame& F)
           {
               W.Require().SetResizable(F.Argument(0).AsBool());
               return Value{};
           });
    Method("CaptureMouse", {T::Void, {{"captured", T::Bool}}},
           [](Window& W, NativeCallFrame& F)
           {
               W.Require().CaptureMouse(F.Argument(0).AsBool());
               return Value{};
           });
    Method("SetCursorVisible", {T::Void, {{"visible", T::Bool}}},
           [](Window& W, NativeCallFrame& F)
           {
               W.Require().SetCursorVisible(F.Argument(0).AsBool());
               return Value{};
           });
    Method("SetCursor", {T::Void, {{"cursor", Cursor}}},
           [](Window& W, NativeCallFrame& F)
           {
               int Raw = Integer(F.Argument(0), 0);
               if (Raw > static_cast<int>(CursorKind::ResizeNS))
                   throw std::invalid_argument("invalid cursor kind");
               W.Require().SetCursor(static_cast<CursorKind>(Raw));
               return Value{};
           });
    Method("StartTextInput", {T::Void, {}},
           [](Window& W, NativeCallFrame&)
           {
               W.Require().StartTextInput();
               return Value{};
           });
    Method("StopTextInput", {T::Void, {}},
           [](Window& W, NativeCallFrame&)
           {
               W.Require().StopTextInput();
               return Value{};
           });
    Method("SetTextInputArea",
           {T::Void,
            {{"x", T::Number},
             {"y", T::Number},
             {"width", T::Number},
             {"height", T::Number},
             {"cursor", T::Number, Value::Number(0)}}},
           [](Window& W, NativeCallFrame& F)
           {
               W.Require().SetTextInputArea(SignedInteger(F.Argument(0)), SignedInteger(F.Argument(1)),
                                            Integer(F.Argument(2), 0), Integer(F.Argument(3), 0),
                                            SignedInteger(F.ArgumentOrDefault(4)));
               return Value{};
           });
    Method("GetClipboardText", {T::String, {}},
           [](Window& W, NativeCallFrame&) { return Value::String(W.Require().GetClipboardText()); });
    Method("SetClipboardText", {T::Void, {{"text", T::String}}},
           [](Window& W, NativeCallFrame& F)
           {
               W.Require().SetClipboardText(F.Argument(0).AsString());
               return Value{};
           });
    Method("OpenFileDialog",
           {T::Number,
            {{"filters", T::Dynamic, Value{}},
             {"defaultLocation", T::String, Value::String("")},
             {"allowMany", T::Bool, Value::Bool(false)}}},
           [](Window& W, NativeCallFrame& F)
           {
               auto Id = W.Require().OpenFileDialog(ParseFilters(F.ArgumentOrDefault(0)),
                                                    F.ArgumentOrDefault(1).AsString(), F.ArgumentOrDefault(2).AsBool());
               return Value::Number(static_cast<double>(Id));
           });
    Method("SaveFileDialog",
           {T::Number, {{"filters", T::Dynamic, Value{}}, {"defaultLocation", T::String, Value::String("")}}},
           [](Window& W, NativeCallFrame& F)
           {
               auto Id =
                   W.Require().SaveFileDialog(ParseFilters(F.ArgumentOrDefault(0)), F.ArgumentOrDefault(1).AsString());
               return Value::Number(static_cast<double>(Id));
           });
    Method("OpenFolderDialog",
           {T::Number, {{"defaultLocation", T::String, Value::String("")}, {"allowMany", T::Bool, Value::Bool(false)}}},
           [](Window& W, NativeCallFrame& F)
           {
               auto Id =
                   W.Require().OpenFolderDialog(F.ArgumentOrDefault(0).AsString(), F.ArgumentOrDefault(1).AsBool());
               return Value::Number(static_cast<double>(Id));
           });
    Method("Wake", {T::Void, {}},
           [](Window& W, NativeCallFrame&)
           {
               W.Require().Wake();
               return Value{};
           });
}
} // namespace Feather
