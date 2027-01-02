// 将窗口子系统的 Window、WindowMetrics、WindowEvent 继承体系与全局函数绑定至 Feather 脚本虚拟机，
// 并实现跨模块查询窗口表面信息的 C ABI 入口 FeatherGetWindowSurfaceV1。
#include "Window.hpp"

#include <algorithm>
#include <chrono>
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

struct Window;

// 每个 VM 实例独立的窗口事件循环状态，管理多窗口注册表、帧调度与回调根引用。
struct WindowLoopState
{
    std::vector<Window*> Windows;
    bool Running = false;
    bool StopRequested = false;
    bool FrameRequested = false;
    bool OnDemand = false;
    bool ExitInvoked = false;
    bool HasOnFrame = false;
    bool HasOnExit = false;
    RootHandle OnFrame;
    RootHandle OnExit;
    Value PendingError;

    void Attach(Window* W)
    {
        if (std::find(Windows.begin(), Windows.end(), W) == Windows.end())
            Windows.push_back(W);
    }

    void Detach(Window* W)
    {
        Windows.erase(std::remove(Windows.begin(), Windows.end(), W), Windows.end());
    }

    bool HasOpenWindow() const;
};

std::shared_ptr<WindowLoopState> GetLoopState(Vm& Machine)
{
    auto& Slot = Machine.ModuleState(WindowModuleGuid);
    if (!Slot.has_value())
        Slot = std::make_shared<WindowLoopState>();
    return std::any_cast<std::shared_ptr<WindowLoopState>>(Slot);
}

// 脚本侧 Window 对象包装，持有后端 HostWindow、事件回调根引用并维护表面版本号。
struct Window
{
    std::unique_ptr<HostWindow> Backend;
    std::weak_ptr<WindowLoopState> Loop;
    RootHandle SelfRoot;
    RootHandle OnEventCallback;
    bool HasOnEvent = false;
    WindowSurfaceV1 Previous{};

    Window(std::unique_ptr<HostWindow> B, std::shared_ptr<WindowLoopState> State)
        : Backend(std::move(B)), Loop(State)
    {
        if (!Backend)
            throw std::runtime_error("window creation failed");
        if (State)
            State->Attach(this);
    }

    ~Window()
    {
        if (auto State = Loop.lock())
            State->Detach(this);
        HasOnEvent = false;
        OnEventCallback = {};
        SelfRoot = {};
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
        if (auto State = Loop.lock())
            State->Detach(this);
        HasOnEvent = false;
        OnEventCallback = {};
        Backend.reset();
        SelfRoot = {};
    }

    bool IsOpen() const
    {
        return Backend != nullptr;
    }
};

bool WindowLoopState::HasOpenWindow() const
{
    for (const auto* W : Windows)
        if (W && W->IsOpen())
            return true;
    return false;
}

struct EventSnapshot
{
    WindowEvent Event;
    Value Metrics;
};
} // namespace

void WindowHost::RunLoop(WindowLoopDriver Driver)
{
    using Clock = std::chrono::steady_clock;
    auto Last = Clock::now();
    while (!Driver.ShouldStop())
    {
        bool HadEvents = Driver.PumpEvents();
        if (Driver.ShouldStop())
            break;
        bool RunFrame = !Driver.OnDemand || Driver.IsFrameRequested() || HadEvents;
        if (RunFrame)
        {
            auto Now = Clock::now();
            double Dt = std::chrono::duration<double>(Now - Last).count();
            Last = Now;
            if (!Driver.TickFrame(Dt))
                break;
        }
        if (Driver.ShouldStop())
            break;
        if (Driver.OnDemand && !Driver.IsFrameRequested())
        {
            if (!WaitEvents(-1) && !Driver.IsFrameRequested() && !Driver.ShouldStop())
            {
                // 若宿主不支持阻塞等待（如测试桩），再尝试一次事件分发后退出空转。
                if (!Driver.PumpEvents())
                    break;
            }
        }
        else
        {
            WaitEvents(0);
        }
    }
    Driver.Exit();
}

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
    Registry.Function("Create", {WindowKey.Id, {{"config", T::Dynamic, Value{}}}},
                      [WindowKey, Host](NativeCallFrame& F)
                      {
                          auto State = GetLoopState(F.Machine());
                          auto& Class = WindowKey.In(F.Machine());
                          auto V = Class.New(Host->Create(ParseConfig(F.ArgumentOrDefault(0))), std::move(State));
                          Class.Get(V).SelfRoot = F.Machine().AddToRoot(V);
                          return V;
                      });
    Registry.Function("Wake", {T::Void, {}},
                      [Host](NativeCallFrame&)
                      {
                          Host->WakeAll();
                          return Value{};
                      });
    Registry.Function("RequestFrame", {T::Void, {}},
                      [Host](NativeCallFrame& F)
                      {
                          auto State = GetLoopState(F.Machine());
                          State->FrameRequested = true;
                          Host->RequestFrame();
                          return Value{};
                      });
    Registry.Function("Stop", {T::Void, {}},
                      [Host](NativeCallFrame& F)
                      {
                          auto State = GetLoopState(F.Machine());
                          State->StopRequested = true;
                          Host->StopLoop();
                          return Value{};
                      });
    Registry.Function(
        "Run", {T::Void, {{"config", T::Dynamic, Value{}}}},
        [Host, EventValue](NativeCallFrame& F) -> Value
        {
            auto& Machine = F.Machine();
            auto State = GetLoopState(Machine);
            if (State->Running)
                throw std::runtime_error("window event loop is already running");

            const auto& Config = F.ArgumentOrDefault(0);
            bool OnDemand = false;
            Value OnFrameVal;
            Value OnExitVal;
            if (Config.GetType() != ValueType::Null)
            {
                if (!Config.IsScriptObject() || Config.AsScriptObject()->IsArray())
                    throw std::invalid_argument("expected window.Run config object");
                auto* Obj = Config.AsScriptObject();
                if (auto V = Obj->GetRaw(Value::String("OnDemand")))
                    OnDemand = V->AsBool();
                if (auto V = Obj->GetRaw(Value::String("OnFrame")); V && V->GetType() != ValueType::Null)
                    OnFrameVal = *V;
                if (auto V = Obj->GetRaw(Value::String("OnExit")); V && V->GetType() != ValueType::Null)
                    OnExitVal = *V;
            }

            State->Running = true;
            State->StopRequested = false;
            State->OnDemand = OnDemand;
            State->FrameRequested = true; // 首帧总是触发一次
            State->ExitInvoked = false;
            State->PendingError = Value{};
            State->HasOnFrame = false;
            State->HasOnExit = false;
            State->OnFrame = {};
            State->OnExit = {};
            if (OnFrameVal.GetType() != ValueType::Null)
            {
                State->OnFrame = Machine.AddToRoot(OnFrameVal);
                State->HasOnFrame = true;
            }
            if (OnExitVal.GetType() != ValueType::Null)
            {
                State->OnExit = Machine.AddToRoot(OnExitVal);
                State->HasOnExit = true;
            }

            WindowLoopDriver Driver;
            Driver.OnDemand = OnDemand;
            Driver.ShouldStop = [State]() -> bool
            {
                return State->StopRequested || State->PendingError.IsError() || !State->HasOpenWindow();
            };
            Driver.IsFrameRequested = [State]() -> bool { return State->FrameRequested; };
            Driver.PumpEvents = [State, &Machine, EventValue]() -> bool
            {
                bool Any = false;
                auto Snapshot = State->Windows;
                for (Window* Win : Snapshot)
                {
                    if (!Win || !Win->IsOpen())
                        continue;
                    for (int Count = 0; Count < 256 && Win->IsOpen() && !State->StopRequested; ++Count)
                    {
                        auto Ev = Win->Backend->NextEvent(0);
                        if (!Ev)
                            break;
                        Any = true;
                        if (Win->HasOnEvent)
                        {
                            Value Cb = Win->OnEventCallback.Get();
                            if (Cb.GetType() != ValueType::Null)
                            {
                                auto EvVal = EventValue(Machine, std::move(Ev));
                                auto Res = Machine.Call(Cb, {std::move(EvVal)});
                                if (Res.IsError())
                                {
                                    State->PendingError = std::move(Res);
                                    State->StopRequested = true;
                                    return Any;
                                }
                            }
                        }
                    }
                    if (State->StopRequested)
                        break;
                }
                return Any;
            };
            Driver.TickFrame = [State, &Machine](double Dt) -> bool
            {
                State->FrameRequested = false;
                if (State->HasOnFrame)
                {
                    Value Cb = State->OnFrame.Get();
                    if (Cb.GetType() != ValueType::Null)
                    {
                        auto Res = Machine.Call(Cb, {Value::Number(Dt)});
                        if (Res.IsError())
                        {
                            State->PendingError = std::move(Res);
                            State->StopRequested = true;
                            return false;
                        }
                    }
                }
                Machine.CollectGarbageAtHostSafepoint();
                return !State->StopRequested && State->HasOpenWindow();
            };
            Driver.Exit = [State, &Machine]()
            {
                if (State->ExitInvoked)
                    return;
                State->ExitInvoked = true;
                Value ExitCb;
                if (State->HasOnExit)
                    ExitCb = State->OnExit.Get();
                State->HasOnFrame = false;
                State->HasOnExit = false;
                State->OnFrame = {};
                State->OnExit = {};
                State->Running = false;
                if (ExitCb.GetType() != ValueType::Null)
                {
                    auto Res = Machine.Call(ExitCb, {});
                    if (Res.IsError() && !State->PendingError.IsError())
                        State->PendingError = std::move(Res);
                }
            };

            Host->RunLoop(std::move(Driver));
            if (State->PendingError.IsError())
                return State->PendingError;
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
    Method("OnEvent", {T::Void, {{"callback", T::Dynamic}}},
           [](Window& W, NativeCallFrame& F)
           {
               W.Require();
               const auto& Cb = F.Argument(0);
               if (Cb.GetType() == ValueType::Null)
               {
                   W.HasOnEvent = false;
                   W.OnEventCallback = {};
               }
               else
               {
                   W.OnEventCallback = F.Machine().AddToRoot(Cb);
                   W.HasOnEvent = true;
               }
               return Value{};
           });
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
