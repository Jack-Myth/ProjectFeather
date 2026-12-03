#include "JitEngine.hpp"
namespace Feather::Jit {
const NativeFunction* Engine::Warm(const FunctionRuntime& Runtime, const bool* CollectionPending) {
    if (Runtime.Native || Runtime.CompileAttempted || Mode == JitMode::Off || !Runtime.Rooted)
        return Runtime.Native;
    if (Mode == JitMode::Auto && ++Runtime.Heat < HotThreshold) return nullptr;
    Runtime.CompileAttempted = true;
    if (Runtime.Body->Code.size() > MaxInstructions || CodeBytes >= MaxCodeBytes) return nullptr;
    try {
        if (!Emitter) Emitter = CreateX64Backend();
        auto Compiled = Emitter->Compile(Runtime, CollectionPending, MaxCodeBytes - CodeBytes);
        if (Compiled) {
            Functions.push_back(std::move(Compiled));
            CodeBytes += Functions.back()->Bytes;
            Runtime.Native = Functions.back().get();
            Runtime.Replay = Runtime.Native->Replay;
            Runtime.Pure = Runtime.Native->Pure ? Runtime.Replay : nullptr;
        }
    } catch (const std::bad_alloc&) {
        // Compilation is optional. The bytecode and any warmed ICs remain usable.
    }
    return Runtime.Native;
}
}
