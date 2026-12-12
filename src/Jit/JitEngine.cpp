#include "JitEngine.h"
#include "../Codegen/Ir.h"
#include "../TypeParameters.hpp"
namespace Feather::Jit {
const NativeFunction* Engine::Warm(const FunctionRuntime& Runtime, const bool* CollectionPending) {
    if (Runtime.Sites.Native || Runtime.CompileAttempted || Mode == JitMode::Off || !Runtime.Rooted)
        return Runtime.Sites.Native;
    if (Mode == JitMode::Auto && ++Runtime.Heat < HotThreshold) return nullptr;
    Runtime.CompileAttempted = true;
    if (Runtime.Body->Code.size() > MaxInstructions || CodeBytes >= MaxCodeBytes) return nullptr;
    try {
        if (!Emitter) Emitter = CreateX64Backend();
        auto Compiled = Emitter->Compile(Runtime, CollectionPending, MaxCodeBytes - CodeBytes);
        if (Compiled) {
            Compiled->Constants = Runtime.Constants;
            if (auto Id = EntrySignature(*Runtime.Function->GetOwner(), *Runtime.Body))
                Compiled->EntrySignature = *Id;
            Functions.push_back(std::move(Compiled));
            CodeBytes += Functions.back()->Bytes;
            Runtime.Sites.Native = Functions.back().get();
            if (Runtime.Sites.Native->Replayable) Runtime.CallbackEntry = Runtime.Sites.Native->DirectEntry;
        }
    } catch (const std::bad_alloc&) {
        // Compilation is optional. The bytecode and any warmed ICs remain usable.
    }
    return Runtime.Sites.Native;
}
}
