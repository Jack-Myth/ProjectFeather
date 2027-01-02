#include "../modules/window/Window.hpp"
#include "../src/Cli/NativeModules.h"
#include <Feather/Compiler.h>
#include <SDL3/SDL.h>

#include <filesystem>
#include <iostream>

using namespace Feather;

namespace
{
void Check(bool Ok, const char* Message)
{
    if (!Ok)
        throw std::runtime_error(Message);
}

Value Method(Vm& M, Value& W, const char* Name, const std::vector<Value>& Args = {})
{
    auto& Methods = W.AsNativeObject()->GetInstanceClass()->GetMethods();
    auto V = Methods.at(Name).Call(M, W, Args);
    if (V.IsError())
        throw std::runtime_error(static_cast<ErrorObject*>(V.AsObject())->GetMessage());
    return V;
}
} // namespace

int main(int Count, char** Args)
{
    try
    {
        Check(Count == 2, "expected native library");
        auto Path = std::filesystem::absolute(Args[1]);
        Cli::NativeModules Modules(std::cin, std::cout);
        auto P = Compile("");
        Vm M(P.Program);
        auto Module = Modules.Resolve(M, "window", {Path.parent_path()}).value();
        std::unique_ptr<SDL_SharedObject, decltype(&SDL_UnloadObject)> Library(SDL_LoadObject(Path.string().c_str()),
                                                                               SDL_UnloadObject);
        Check(Library != nullptr, SDL_GetError());
        auto Query = reinterpret_cast<GetWindowSurfaceV1>(SDL_LoadFunction(Library.get(), WindowSurfaceEntry));
        Check(Query != nullptr, "surface entry");
        WindowSurfaceV1 S{};
        Check(!Query(&Module, &S, sizeof S) && !Query(nullptr, &S, sizeof S), "reject other objects");
        Check(SDL_InitSubSystem(SDL_INIT_AUDIO), SDL_GetError());
        auto Create = Module.AsNativeObject()->GetMember(Value::String("Create")).AsNativeObject();
        auto W = Create->Call({});
        Check(Query(&W, &S, sizeof S) && S.Open && S.WindowWidth == 1280 && S.PixelHeight == 720, "open surface");
        auto Initial = S;
#ifdef _WIN32
        if (std::string_view(SDL_GetCurrentVideoDriver()) == "windows")
            Check(S.Platform == WindowPlatform::Win32 && S.Window && !S.Display, "native HWND");
#endif
        Check(Query(&W, &S, sizeof S) && Initial == S, "stable snapshot");
        Check(!Query(&W, &S, sizeof S - 1) && Initial == S, "undersized buffer");
        const Value NullArgument[] = {Value{}};
        auto Second = Create->Call(NullArgument);
        Method(M, W, "SetSize", {Value::Number(90), Value::Number(60)});
        Check(Query(&W, &S, sizeof S) && S.Version > Initial.Version && S.PixelWidth == 90 && S.PixelHeight == 60,
              "resized surface");
#ifdef _WIN32
        // On Windows the executable and felib share one SDL event queue.
        int WindowCount{};
        auto* OpenWindows = SDL_GetWindows(&WindowCount);
        Check(OpenWindows && WindowCount == 2, "two SDL windows");
        auto Id = SDL_GetWindowID(OpenWindows[0]);
        SDL_free(OpenWindows);
        SDL_Event Motion{};
        Motion.type = SDL_EVENT_MOUSE_MOTION;
        Motion.motion.windowID = Id;
        Motion.motion.xrel = 2;
        Motion.motion.yrel = -3;
        auto PushMove = [&](float X)
        {
            Motion.motion.x = X;
            Motion.motion.y = X + 1;
            Check(SDL_PushEvent(&Motion), SDL_GetError());
        };
        PushMove(40);
        PushMove(42);
        SDL_Event Leave{};
        Leave.type = SDL_EVENT_WINDOW_MOUSE_LEAVE;
        Leave.window.windowID = Id;
        Check(SDL_PushEvent(&Leave), SDL_GetError());
        PushMove(44);
        SDL_Event Quit{};
        Quit.type = SDL_EVENT_QUIT;
        Check(SDL_PushEvent(&Quit), SDL_GetError());
        int Moves = 0;
        bool SawLeave = false;
        int Quits = 0;
        auto MakeHandler = [&](bool CheckMotion)
        {
            return M.CreateNativeFunction(
                [&, CheckMotion](NativeCallFrame& Frame) -> Value
                {
                    const auto& E = Frame.Argument(0);
                    Check(E.GetType() == ValueType::Object && !E.IsScriptObject(), "expected WindowEvent");
                    auto Field = [&](const char* Name)
                    {
                        return E.AsNativeObject()->GetMember(Value::String(Name)).AsNumber();
                    };
                    auto Kind = static_cast<WindowEventKind>(static_cast<int>(Field("Type")));
                    if (Kind == WindowEventKind::Quit)
                    {
                        if (++Quits >= 2)
                            Method(M, WinMod, "Stop");
                        return Value{};
                    }
                    if (!CheckMotion)
                        return Value{};
                    if (Kind == WindowEventKind::MouseLeave && Moves == 1)
                        SawLeave = true;
                    if (Kind == WindowEventKind::MouseMove)
                    {
                        bool First = Moves++ == 0;
                        Check(First || SawLeave, "leave must separate motion batches");
                        Check(Field("X") == (First ? 42 : 44) && Field("Y") == (First ? 43 : 45) &&
                                  Field("DeltaX") == (First ? 4 : 2) && Field("DeltaY") == (First ? -6 : -3),
                              "coalesced mouse position and deltas");
                    }
                    return Value{};
                });
        };
        Method(M, W, "OnEvent", {MakeHandler(true)});
        Method(M, Second, "OnEvent", {MakeHandler(false)});
        Method(M, WinMod, "Run");
        Check(Moves == 2 && SawLeave && Quits == 2, "expected two motion batches and broadcast quit");
#endif
        auto BeforeClose = S.Version;
        Method(M, W, "Close");
        Check(Query(&W, &S, sizeof S) && !S.Open && !S.Window && !S.Display && S.Version > BeforeClose,
              "closed surface");
        Check(Query(&Second, &S, sizeof S) && S.Open, "second window");
        Method(M, Second, "Close");
        Check(!SDL_WasInit(SDL_INIT_VIDEO) && SDL_WasInit(SDL_INIT_AUDIO), "video and audio leases");
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        Modules.ReleaseRoots();
    }
    catch (const std::exception& E)
    {
        std::cerr << E.what() << '\n';
        return 1;
    }
}
