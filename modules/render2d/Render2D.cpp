#include <Feather/NativeModule.hpp>
#include "Render2D.hpp"
#include <Feather/Utf8.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <functional>
#include <limits>
#include <span>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Feather {
namespace {


struct LibraryState {
    LibraryState(Vm& InputMachine, std::shared_ptr<Render2DHost> InputHost)
        : Machine(InputMachine), Host(std::move(InputHost)) {}
    Vm& Machine;
    std::shared_ptr<Render2DHost> Host;
    std::uint64_t NextContextId = 1;
    std::uint64_t ActiveContextId = 0;
};

bool ExactInteger(const Value& Input, std::uint32_t& Output, std::uint32_t Minimum,
                  std::uint32_t Maximum) {
    if (!Input.IsNumeric()) return false;
    auto Number = Input.AsNumber();
    if (!std::isfinite(Number) || std::trunc(Number) != Number ||
        Number < Minimum || Number > Maximum) return false;
    Output = static_cast<std::uint32_t>(Number);
    return true;
}

float FiniteFloat(const Value& Input, const char* Name) {
    if (!Input.IsNumeric() || !std::isfinite(Input.AsNumber()) ||
        Input.AsNumber() < -std::numeric_limits<float>::max() ||
        Input.AsNumber() > std::numeric_limits<float>::max())
        throw std::invalid_argument(std::string(Name) + " must be a finite number");
    return static_cast<float>(Input.AsNumber());
}

Render2DColor Color(std::span<const Value> A, std::size_t At) {
    Render2DColor Result{FiniteFloat(A[At], "red"), FiniteFloat(A[At + 1], "green"),
                         FiniteFloat(A[At + 2], "blue"), FiniteFloat(A[At + 3], "alpha")};
    if (Result.Red < 0 || Result.Red > 1 || Result.Green < 0 || Result.Green > 1 ||
        Result.Blue < 0 || Result.Blue > 1 || Result.Alpha < 0 || Result.Alpha > 1)
        throw std::invalid_argument("color components must be between 0 and 1");
    return Result;
}

std::optional<Value> Property(const ScriptObject& Object, std::string_view Name) {
    return Object.GetRaw(Value::String(std::string(Name)));
}

Render2DConfig Config(const Value& Input) {
    if (!Input.IsScriptObject()) throw std::invalid_argument("CreateRenderContext expects a config object");
    auto& Object = *Input.AsScriptObject();
    Render2DConfig Result;
    if (auto Value = Property(Object, "Title")) {
        if (Value->GetType() != ValueType::String) throw std::invalid_argument("Title must be a string");
        Result.Title = Value->AsString();
    }
    auto ReadDimension = [&](const char* Name, std::uint32_t& Target) {
        if (auto Value = Property(Object, Name))
            if (!ExactInteger(*Value, Target, 1, 16384))
                throw std::invalid_argument(std::string(Name) + " must be an integer from 1 to 16384");
    };
    ReadDimension("WindowWidth", Result.WindowWidth);
    ReadDimension("WindowHeight", Result.WindowHeight);
    ReadDimension("RenderWidth", Result.RenderWidth);
    ReadDimension("RenderHeight", Result.RenderHeight);
    auto ReadBool = [&](const char* Name, bool& Target) {
        if (auto Value = Property(Object, Name)) {
            if (Value->GetType() != ValueType::Bool)
                throw std::invalid_argument(std::string(Name) + " must be a bool");
            Target = Value->AsBool();
        }
    };
    ReadBool("VSync", Result.VSync);
    ReadBool("Resizable", Result.Resizable);
    return Result;
}

std::string NormalizeResourcePath(std::string_view Input) {
    if (Input.empty()) throw std::invalid_argument("resource path must not be empty");
    std::u8string Utf8;
    Utf8.reserve(Input.size());
    for (unsigned char Byte : Input) Utf8.push_back(static_cast<char8_t>(Byte));
    auto Normalized = std::filesystem::path(Utf8).lexically_normal().generic_u8string();
    std::string Result;
    Result.reserve(Normalized.size());
    for (char8_t Byte : Normalized) Result.push_back(static_cast<char>(Byte));
    ValidateUtf8(Result);
    return Result;
}

class ContextObject final : public NativeClassInstance {
public:
    ContextObject(NativeObjectType& Type, std::shared_ptr<LibraryState> State,
                  std::uint64_t Id, Render2DConfig Config, bool WasOpen)
        : NativeClassInstance(static_cast<NativeClassBase&>(Type)), State(std::move(State)), Id(Id), Options(std::move(Config)),
          ShouldOpen(WasOpen) {}
    ~ContextObject() override { CloseNoThrow(); }
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    std::uint64_t GetId() const { return Id; }
    const Render2DConfig& GetConfig() const { return Options; }
    bool IsFrameOpen() const { return FrameOpen; }
    bool IsOpen() const { return Backend && Backend->IsOpen(); }
    Render2DContext& RequireOpen() const {
        if (!IsOpen()) throw std::runtime_error("render context is closed");
        return *Backend;
    }
    void Open() {
        if (!ShouldOpen) return;
        if (State->ActiveContextId != 0 && State->ActiveContextId != Id)
            throw std::runtime_error("only one render context may be open");
        Backend = State->Host->Create(Options);
        if (!Backend || !Backend->IsOpen()) {
            Backend.reset();
            throw std::runtime_error("render backend did not create an open context");
        }
        State->ActiveContextId = Id;
    }
    void Close() {
        if (Backend) Backend->Close();
        Backend.reset();
        FrameOpen = false;
        ShouldOpen = false;
        if (State->ActiveContextId == Id) State->ActiveContextId = 0;
    }
    void Begin(Render2DColor Clear) {
        if (FrameOpen) throw std::logic_error("a render frame is already open");
        RequireOpen().BeginRender(Clear);
        FrameOpen = true;
    }
    void End() {
        if (!FrameOpen) throw std::logic_error("no render frame is open");
        RequireOpen().EndRender();
        FrameOpen = false;
    }
private:
    void CloseNoThrow() noexcept { try { Close(); } catch (...) {} }
    std::shared_ptr<LibraryState> State;
    std::uint64_t Id;
    Render2DConfig Options;
    bool ShouldOpen = true;
    bool FrameOpen = false;
    std::shared_ptr<Render2DContext> Backend;
};

class ContextType final : public NativeClassBase {
public:
    using NativeClassBase::NativeClassBase;
    std::shared_ptr<ContextObject> Create(Render2DConfig Config, bool OpenNow) {
        auto Id = State->NextContextId;
        if (Id == std::numeric_limits<std::uint64_t>::max())
            throw std::length_error("render context id space is exhausted");
        State->NextContextId = std::max(State->NextContextId, Id + 1);
        auto Result = CreateObject<ContextObject>(State, Id, std::move(Config), true);
        if (OpenNow) Result->Open();
        return Result;
    }

    std::shared_ptr<LibraryState> State;
};

template<class BackendResource>
class ResourceObject final : public NativeClassInstance {
public:
    ResourceObject(NativeObjectType& Type, std::uint64_t ContextId, std::string Path)
        : NativeClassInstance(static_cast<NativeClassBase&>(Type)), ContextId(ContextId), Path(std::move(Path)) {}
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    std::uint64_t GetContextId() const { return ContextId; }
    const std::string& GetPath() const { return Path; }
    std::shared_ptr<BackendResource>& GetLoaded() { return Loaded; }
private:
    std::uint64_t ContextId;
    std::string Path;
    std::shared_ptr<BackendResource> Loaded;
};

template<class BackendResource>
class ResourceType final : public NativeClassBase {
public:
    using NativeClassBase::NativeClassBase;
    std::shared_ptr<ResourceObject<BackendResource>> Create(std::uint64_t ContextId,
                                                             std::string Path) {
        return CreateObject<ResourceObject<BackendResource>>(ContextId, std::move(Path));
    }

};

using TextureObject = ResourceObject<Render2DTexture>;
using FontObject = ResourceObject<Render2DFont>;

ContextObject& ContextArgument(const Value& Input) {
    if (Input.GetType() != ValueType::Object || Input.IsScriptObject())
        throw std::invalid_argument("expected RenderContext");
    auto* Result = dynamic_cast<ContextObject*>(Input.AsObject());
    if (!Result) throw std::invalid_argument("expected RenderContext");
    return *Result;
}

template<class Resource>
Resource& ResourceArgument(const Value& Input, std::uint64_t ContextId, const char* Name) {
    if (Input.GetType() != ValueType::Object || Input.IsScriptObject())
        throw std::invalid_argument(std::string("expected ") + Name);
    auto* Result = dynamic_cast<Resource*>(Input.AsObject());
    if (!Result) throw std::invalid_argument(std::string("expected ") + Name);
    if (Result->GetContextId() != ContextId)
        throw std::invalid_argument(std::string(Name) + " belongs to another RenderContext");
    return *Result;
}

struct EventSnapshot {
    Render2DEvent Event;
    Value Metrics;
};

} // namespace

void InitRender2D(Vm& Machine, std::shared_ptr<Render2DHost> Host) {
    if (!Host) throw std::invalid_argument("render2d requires a host backend");
    auto& Contexts = static_cast<ContextType&>(*Machine.FindNativeObjectType({Render2DModuleGuid, "RenderContext"}));
    Contexts.State = std::make_shared<LibraryState>(Machine, std::move(Host));
}
void ExportRender2D(NativeRegistry& Registry) {
    using T = NativeValueType;
    auto Context = Registry.ResourceClass<ContextType>("RenderContext");
    auto Texture = Registry.ResourceClass<ResourceType<Render2DTexture>>("Texture");
    auto Font = Registry.ResourceClass<ResourceType<Render2DFont>>("Font");
    auto Metrics = Registry.Class<Render2DWindowMetrics>("WindowMetrics");
    Metrics.Property("WindowWidth", T::Number, [](const Render2DWindowMetrics& M) { return Value::Number(M.WindowWidth); });
    Metrics.Property("WindowHeight", T::Number, [](const Render2DWindowMetrics& M) { return Value::Number(M.WindowHeight); });
    Metrics.Property("PixelWidth", T::Number, [](const Render2DWindowMetrics& M) { return Value::Number(M.PixelWidth); });
    Metrics.Property("PixelHeight", T::Number, [](const Render2DWindowMetrics& M) { return Value::Number(M.PixelHeight); });
    Metrics.Property("PixelDensity", T::Number, [](const Render2DWindowMetrics& M) { return Value::Number(M.PixelDensity); });
    Metrics.Property("DisplayScale", T::Number, [](const Render2DWindowMetrics& M) { return Value::Number(M.DisplayScale); });
    Metrics.Property("Minimized", T::Bool, [](const Render2DWindowMetrics& M) { return Value::Bool(M.Minimized); });
    auto Base = Registry.Class<EventSnapshot>("EventBase");
    Base.Property("Type", T::String, [](const EventSnapshot& E) { return Value::String(E.Event.Type); });
    auto Mouse = Registry.DerivedClass("MouseEvent", Base.Key);
    Mouse.Property("X", T::Number, [](const EventSnapshot& E) { return Value::Number(E.Event.X); });
    Mouse.Property("Y", T::Number, [](const EventSnapshot& E) { return Value::Number(E.Event.Y); });
    Mouse.Property("WindowX", T::Number, [](const EventSnapshot& E) { return Value::Number(E.Event.WindowX); });
    Mouse.Property("WindowY", T::Number, [](const EventSnapshot& E) { return Value::Number(E.Event.WindowY); });
    Mouse.Property("InsideViewport", T::Bool, [](const EventSnapshot& E) { return Value::Bool(E.Event.InsideViewport); });
    Mouse.Property("Button", T::Number, [](const EventSnapshot& E) { return Value::Number(E.Event.Button); });
    auto Key = Registry.DerivedClass("KeyEvent", Base.Key);
    Key.Property("Key", T::String, [](const EventSnapshot& E) { return Value::String(E.Event.Key); });
    auto Window = Registry.DerivedClass("WindowEvent", Base.Key);
    Window.Property("Metrics", Metrics.Key.Id, [](const EventSnapshot& E) { return E.Metrics; });

    auto EventValue = [Base = Base.Key, Mouse = Mouse.Key, Key = Key.Key, Window = Window.Key,
                       Metrics = Metrics.Key](Vm& Machine, std::optional<Render2DEvent> Input) -> Value {
        if (!Input) return {};
        EventSnapshot Snapshot{std::move(*Input), {}};
        const auto& Type = Snapshot.Event.Type;
        auto Class = Base;
        if (Type == "PointerDown" || Type == "PointerUp" || Type == "PointerMove")
            Class = Mouse;
        else if (Type == "KeyDown" || Type == "KeyUp")
            Class = Key;
        else if (Type == "WindowResized" || Type == "PixelSizeChanged" || Type == "DisplayScaleChanged" ||
                 Type == "Minimized" || Type == "Restored") {
            Class = Window;
            if (Snapshot.Event.Metrics) Snapshot.Metrics = Metrics.In(Machine).New(*Snapshot.Event.Metrics);
        }
        return Class.In(Machine).New(std::move(Snapshot));
    };
    Registry.Function("CreateRenderContext", {Context, {{"config", T::Dynamic}}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        auto& Contexts = static_cast<ContextType&>(*Frame.Machine().FindNativeObjectType({Render2DModuleGuid, "RenderContext"}));
        if (A.size() != 1) return Value::Error("CreateRenderContext expects one config object");
        return Value::FromObject(Contexts.Create(Config(A[0]), true));
    });
    Registry.Function("Close", {T::Bool, {{"context", Context}}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        if (A.size() != 1) return Value::Error("Close expects one RenderContext");
        ContextArgument(A[0]).Close();
        return Value::Bool(true);
    });
    Registry.Function("IsOpen", {T::Bool, {{"context", Context}}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        if (A.size() != 1) return Value::Error("IsOpen expects one RenderContext");
        return Value::Bool(ContextArgument(A[0]).IsOpen());
    });
    Registry.Function("GetWindowMetrics", {Metrics.Key.Id, {{"context", Context}}}, [Metrics = Metrics.Key](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        auto& Machine = Frame.Machine();
        if (A.size() != 1) return Value::Error("GetWindowMetrics expects context");
        return Metrics.In(Machine).New(ContextArgument(A[0]).RequireOpen().GetWindowMetrics());
    });
    Registry.Function("SetViewport", {T::Void, {{"context", Context}, {"xOrNull", T::Dynamic}}, NativeParameter{"rectangle", T::Number}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        if (A.size() != 2 && A.size() != 5) return Value::Error("SetViewport expects context, null or x,y,width,height");
        auto& Context = ContextArgument(A[0]);
        if (Context.IsFrameOpen()) return Value::Error("SetViewport must precede BeginRender");
        std::optional<Render2DRect> View;
        if (A.size() == 2) {
            if (A[1].GetType() != ValueType::Null) return Value::Error("viewport reset requires null");
        } else {
            View = Render2DRect{FiniteFloat(A[1], "x"), FiniteFloat(A[2], "y"),
                               FiniteFloat(A[3], "width"), FiniteFloat(A[4], "height")};
            if (View->X < 0 || View->Y < 0 || View->Width < 0 || View->Height < 0)
                return Value::Error("viewport values must be non-negative");
        }
        Context.RequireOpen().SetViewport(View);
        return Value{};
    });
    Registry.Function("WindowToCanvas", {T::Unspecified, {{"context", Context}, {"x", T::Number}, {"y", T::Number}}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        auto& Machine = Frame.Machine();
        if (A.size() != 3) return Value::Error("WindowToCanvas expects context,x,y");
        auto P = ContextArgument(A[0]).RequireOpen().WindowToCanvas(
            FiniteFloat(A[1], "x"), FiniteFloat(A[2], "y"));
        auto* Result = Machine.CreateScriptObject();
        Result->SetRaw(Value::String("X"), Value::Number(P.X));
        Result->SetRaw(Value::String("Y"), Value::Number(P.Y));
        Result->SetRaw(Value::String("InsideViewport"), Value::Bool(P.Inside));
        return Value::FromScript(Result);
    });
    Registry.Function("LoadTexture", {Texture, {{"context", Context}, {"path", T::String}}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        auto& Textures = static_cast<ResourceType<Render2DTexture>&>(*Frame.Machine().FindNativeObjectType({Render2DModuleGuid, "Texture"}));
        if (A.size() != 2 || A[1].GetType() != ValueType::String)
            return Value::Error("LoadTexture expects RenderContext and path");
        auto& Context = ContextArgument(A[0]); Context.RequireOpen();
        return Value::FromObject(Textures.Create(Context.GetId(), NormalizeResourcePath(A[1].AsString())));
    });
    Registry.Function("LoadFont", {Font, {{"context", Context}, {"path", T::String}}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        auto& Fonts = static_cast<ResourceType<Render2DFont>&>(*Frame.Machine().FindNativeObjectType({Render2DModuleGuid, "Font"}));
        if (A.size() != 2 || A[1].GetType() != ValueType::String)
            return Value::Error("LoadFont expects RenderContext and path");
        auto& Context = ContextArgument(A[0]); Context.RequireOpen();
        return Value::FromObject(Fonts.Create(Context.GetId(), NormalizeResourcePath(A[1].AsString())));
    });
    Registry.Function("BeginRender", {T::Bool, {{"context", Context}, {"r", T::Number}, {"g", T::Number}, {"b", T::Number}, {"a", T::Number}}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        if (A.size() != 5) return Value::Error("BeginRender expects context and RGBA");
        ContextArgument(A[0]).Begin(Color(A, 1));
        return Value::Bool(true);
    });
    Registry.Function("DrawTexture", {T::Bool, {{"context", Context}, {"texture", Texture}, {"x", T::Number}, {"y", T::Number}, {"width", T::Number}, {"height", T::Number}, {"r", T::Number}, {"g", T::Number}, {"b", T::Number}, {"a", T::Number}}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        if (A.size() != 10) return Value::Error("DrawTexture expects context, texture, rectangle, and RGBA");
        auto& Context = ContextArgument(A[0]);
        if (!Context.IsFrameOpen()) return Value::Error("DrawTexture requires an open render frame");
        auto& Texture = ResourceArgument<TextureObject>(A[1], Context.GetId(), "Texture");
        auto& Loaded = Texture.GetLoaded();
        if (!Loaded) Loaded = Context.RequireOpen().LoadTexture(Texture.GetPath());
        Render2DRect Rect{FiniteFloat(A[2], "x"), FiniteFloat(A[3], "y"),
                          FiniteFloat(A[4], "width"), FiniteFloat(A[5], "height")};
        Context.RequireOpen().DrawTexture(*Loaded, Rect, Color(A, 6));
        return Value::Bool(true);
    });
    Registry.Function("DrawLine", {T::Bool, {{"context", Context}, {"x1", T::Number}, {"y1", T::Number}, {"x2", T::Number}, {"y2", T::Number}, {"width", T::Number}, {"r", T::Number}, {"g", T::Number}, {"b", T::Number}, {"a", T::Number}}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        if (A.size() != 10) return Value::Error("DrawLine expects context, x1,y1,x2,y2,width, and RGBA");
        auto& Context = ContextArgument(A[0]);
        if (!Context.IsFrameOpen()) return Value::Error("DrawLine requires an open render frame");
        const float X1 = FiniteFloat(A[1], "x1"), Y1 = FiniteFloat(A[2], "y1");
        const float X2 = FiniteFloat(A[3], "x2"), Y2 = FiniteFloat(A[4], "y2");
        const float Width = FiniteFloat(A[5], "width");
        if (Width <= 0) return Value::Error("line width must be positive");
        Context.RequireOpen().DrawLine(X1, Y1, X2, Y2, Width, Color(A, 6));
        return Value::Bool(true);
    });
    Registry.Function("DrawText", {T::Bool, {{"context", Context}, {"font", Font}, {"text", T::String}, {"x", T::Number}, {"y", T::Number}, {"size", T::Number}, {"r", T::Number}, {"g", T::Number}, {"b", T::Number}, {"a", T::Number}}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        if (A.size() != 10 || A[2].GetType() != ValueType::String)
            return Value::Error("DrawText expects context, font, text, position, size, and RGBA");
        auto& Context = ContextArgument(A[0]);
        if (!Context.IsFrameOpen()) return Value::Error("DrawText requires an open render frame");
        auto& Font = ResourceArgument<FontObject>(A[1], Context.GetId(), "Font");
        auto& Loaded = Font.GetLoaded();
        if (!Loaded) Loaded = Context.RequireOpen().LoadFont(Font.GetPath());
        auto Size = FiniteFloat(A[5], "size");
        if (Size <= 0) return Value::Error("text size must be positive");
        Context.RequireOpen().DrawText(*Loaded, A[2].AsString(), FiniteFloat(A[3], "x"),
            FiniteFloat(A[4], "y"), Size, Color(A, 6));
        return Value::Bool(true);
    });
    Registry.Function("EndRender", {T::Bool, {{"context", Context}}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        if (A.size() != 1) return Value::Error("EndRender expects one RenderContext");
        ContextArgument(A[0]).End();
        return Value::Bool(true);
    });
    Registry.Function("MeasureText", {T::Unspecified, {{"context", Context}, {"font", Font}, {"text", T::String}, {"size", T::Number}}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        auto& Machine = Frame.Machine();
        if (A.size() != 4 || A[2].GetType() != ValueType::String)
            return Value::Error("MeasureText expects context, font, text, size");
        auto& Context = ContextArgument(A[0]); Context.RequireOpen();
        auto& Font = ResourceArgument<FontObject>(A[1], Context.GetId(), "Font");
        auto& Loaded = Font.GetLoaded();
        if (!Loaded) Loaded = Context.RequireOpen().LoadFont(Font.GetPath());
        auto Size = FiniteFloat(A[3], "size");
        if (Size <= 0) return Value::Error("text size must be positive");
        auto M = Context.RequireOpen().MeasureText(*Loaded, A[2].AsString(), Size);
        auto* Result = Machine.CreateScriptObject();
        Result->SetRaw(Value::String("Width"), Value::Number(M.Width));
        Result->SetRaw(Value::String("Height"), Value::Number(M.Height));
        Result->SetRaw(Value::String("Baseline"), Value::Number(M.Baseline));
        Result->SetRaw(Value::String("LineHeight"), Value::Number(M.LineHeight));
        return Value::FromScript(Result);
    });
    Registry.Function("FillRect", {T::Bool, {{"context", Context}, {"x", T::Number}, {"y", T::Number}, {"width", T::Number}, {"height", T::Number}, {"r", T::Number}, {"g", T::Number}, {"b", T::Number}, {"a", T::Number}}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        if (A.size() != 9) return Value::Error("FillRect expects context, rectangle, RGBA");
        auto& Context = ContextArgument(A[0]);
        if (!Context.IsFrameOpen()) return Value::Error("FillRect requires an open render frame");
        Render2DRect Rect{FiniteFloat(A[1], "x"), FiniteFloat(A[2], "y"),
            FiniteFloat(A[3], "width"), FiniteFloat(A[4], "height")};
        if (Rect.Width < 0 || Rect.Height < 0) return Value::Error("rectangle size must be non-negative");
        Context.RequireOpen().FillRect(Rect, Color(A, 5));
        return Value::Bool(true);
    });
    Registry.Function("SetClipRect", {T::Bool, {{"context", Context}, {"xOrNull", T::Dynamic}}, NativeParameter{"rectangle", T::Number}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        if (A.size() != 2 && A.size() != 5) return Value::Error("SetClipRect expects context, null or rectangle");
        auto& Context = ContextArgument(A[0]);
        if (!Context.IsFrameOpen()) return Value::Error("SetClipRect requires an open render frame");
        std::optional<Render2DRect> Rect;
        if (A.size() == 2) {
            if (A[1].GetType() != ValueType::Null) return Value::Error("clip reset requires null");
        } else {
            Rect = Render2DRect{FiniteFloat(A[1], "x"), FiniteFloat(A[2], "y"),
                FiniteFloat(A[3], "width"), FiniteFloat(A[4], "height")};
            if (Rect->Width < 0 || Rect->Height < 0) return Value::Error("clip size must be non-negative");
        }
        Context.RequireOpen().SetClipRect(Rect);
        return Value::Bool(true);
    });
    Registry.Function("CaptureMouse", {T::Bool, {{"context", Context}, {"capture", T::Bool}}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        if (A.size() != 2 || A[1].GetType() != ValueType::Bool)
            return Value::Error("CaptureMouse expects context, bool");
        ContextArgument(A[0]).RequireOpen().CaptureMouse(A[1].AsBool());
        return Value::Bool(true);
    });
    Registry.Function("PollEvent", {Base.Key.Id, {{"context", Context}}}, [EventValue](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        auto& Machine = Frame.Machine();
        if (A.size() != 1) return Value::Error("PollEvent expects one RenderContext");
        return EventValue(Machine, ContextArgument(A[0]).RequireOpen().PollEvent());
    });
    Registry.Function("WaitEvent", {Base.Key.Id, {{"context", Context}, {"timeoutMs", T::Number}}}, [EventValue](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        auto& Machine = Frame.Machine();
        std::uint32_t Timeout = 0;
        if (A.size() != 2 || !ExactInteger(A[1], Timeout, 0,
                static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())))
            return Value::Error("WaitEvent expects RenderContext and a non-negative integer timeout");
        return EventValue(Machine, ContextArgument(A[0]).RequireOpen().WaitEvent(
            static_cast<std::int32_t>(Timeout)));
    });
}

Render2DLibrary::Render2DLibrary(Vm& Machine, std::shared_ptr<Render2DHost> Host) {
    NativeRegistry Registry(Render2DModuleGuid, "render2d");
    ExportRender2D(Registry);
    ModuleObject = Registry.Install(Machine).AsNativeObject();
    InitRender2D(Machine, std::move(Host));
}

Render2DLibrary::~Render2DLibrary() = default;
Value Render2DLibrary::GetModule() const { return Value::FromObject(ModuleObject); }

} // namespace Feather
