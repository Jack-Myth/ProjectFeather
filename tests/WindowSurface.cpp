#include "../modules/window/Window.hpp"
#include "../src/Cli/NativeModules.h"
#include <Feather/Compiler.h>
#include <SDL3/SDL.h>

#include <filesystem>
#include <iostream>

using namespace Feather;
namespace {
void Check(bool Ok, const char* Message) {
    if (!Ok) throw std::runtime_error(Message);
}
Value Method(Vm& M, Value& W, const char* Name, const std::vector<Value>& Args = {}) {
    auto& Methods = W.AsNativeObject()->GetInstanceClass()->GetMethods();
    auto V = Methods.at(Name).Call(M, W, Args);
    if (V.IsError()) throw std::runtime_error(static_cast<ErrorObject*>(V.AsObject())->GetMessage());
    return V;
}
}

int main(int Count, char** Args) {
    try {
        Check(Count == 2, "expected native library");
        auto Path = std::filesystem::absolute(Args[1]);
        Cli::NativeModules Modules(std::cin, std::cout);
        auto P = Compile("");
        Vm M(P.Program);
        auto Module = Modules.Resolve(M, "window", {Path.parent_path()}).value();
        std::unique_ptr<SDL_SharedObject, decltype(&SDL_UnloadObject)> Library(SDL_LoadObject(Path.string().c_str()), SDL_UnloadObject);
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
        auto Second = Create->Call({Value{}});
        Method(M, W, "SetSize", {Value::Number(90), Value::Number(60)});
        Check(Query(&W, &S, sizeof S) && S.Version > Initial.Version && S.PixelWidth == 90 &&
              S.PixelHeight == 60, "resized surface");
#ifdef _WIN32
        // On Windows the executable and felib share one SDL event queue.
        SDL_Event Quit{};
        Quit.type = SDL_EVENT_QUIT;
        Check(SDL_PushEvent(&Quit), SDL_GetError());
        for (auto* Target : {&W, &Second}) {
            for (;;) {
                auto E = Method(M, *Target, "WaitEvent", {Value::Number(100)});
                Check(E.GetType() == ValueType::Object && !E.IsScriptObject(), "missing broadcast quit");
                if (E.AsNativeObject()->GetMember(Value::String("Type")).AsNumber() == static_cast<int>(WindowEventKind::Quit)) break;
            }
        }
#endif
        auto BeforeClose = S.Version;
        Method(M, W, "Close");
        Check(Query(&W, &S, sizeof S) && !S.Open && !S.Window && !S.Display &&
              S.Version > BeforeClose, "closed surface");
        Check(Query(&Second, &S, sizeof S) && S.Open, "second window");
        Method(M, Second, "Close");
        Check(!SDL_WasInit(SDL_INIT_VIDEO) && SDL_WasInit(SDL_INIT_AUDIO), "video and audio leases");
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        Modules.ReleaseRoots();
    } catch (const std::exception& E) { std::cerr << E.what() << '\n'; return 1; }
}
