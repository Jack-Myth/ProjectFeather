# Native code generation

Configure an x86-64 build with `meson setup build/jit-release --buildtype=release -Djit=enabled`. Meson uses the pinned AsmJit CMake subproject and incorporates its static objects into the runtime archive. The default `-Djit=disabled` configuration builds the interpreter. The `aot` and `llvm_prefix` options reserve the LLVM configuration for Phase 2.

```text
feather run [--jit=off|auto|eager] program.fe
feathervm [--jit=off|auto|eager] program.fbc
```

An enabled VM starts in auto mode. Function entry and taken interpreter back-edges contribute to a heat threshold of 32. Eager mode requests compilation on the first entry. Use `Vm::SetJitMode` while idle to change modes. CLI workers inherit the selected mode and own their executable memory. Each VM retains its existing owner-thread execution contract. Debug controllers and finite instruction budgets select the interpreter for the entire invocation, including nested calls.

## Native execution

Each compiled function has entry addresses indexed by bytecode PC. A region can start at function entry, on a hot back-edge, after an exception handler transfer, or after a runtime operation. Every native exit materializes live values in the VM register window. A self-loop can keep its induction variable in an XMM register between polls. It borrows module constants and per-site caches from the bound function. Code allocation uses separate writable and executable mappings. The per-VM executable-code budget is 64 MiB, with a limit of 65,536 instructions per compiled function. Functions above those limits or rejected by the executable allocator continue in the interpreter.

Native regions are leaf functions. A guard miss returns the original PC before committing the instruction. A successful return supplies the boxed result and the return PC. The VM owns call frames, tail calls, continuations and exception handlers. A runtime exit publishes `SavedIp = Code + Pc + 1`. The collector scans the pre-instruction initialization mask at that PC. Allocation, host calls and collection take place outside native regions. Native loop headers poll the collection flag. The VM services pending collection at the published site before re-entry. A collection that stays pending keeps execution in the interpreter until it clears.

## Runtime ABI version 1

`src/Codegen/RuntimeAbi.hpp` is a C-compatible table for trusted code bound to a verified Feather image. Consumers check `Version` and `StructSize` before using a field. Context pointers are opaque. A site PC and the bound image supply operands, constants, names and call-window information.

- `ExecuteInstruction` executes any opcode. This includes script, method, global and foreign calls, branch outcomes, return continuations and exception propagation.
- `Arithmetic` handles binary arithmetic and its immediate forms. `Member` handles field/index reads and writes and method resolution. `RuntimeOperation` handles global access, object and instance construction, type checks, references, callbacks, FFI, error construction and throw. The opcode-to-helper mapping lives in `RuntimeBridge::Helper`.
- `Safepoint` publishes the site and checks for collection. `NewArray` allocates into a verified destination. `ActiveFrame` reacquires registers and constants after a call or frame change.
- `FeatherContinue` supplies a resume PC in the current top frame. `FeatherReturned` supplies a NaN-boxed result after the outermost return. `FeatherFault` transfers control to the host unwinder. C++ exceptions stay on the host side of the ABI.

`src/Codegen/Analysis.hpp` provides block leaders, branch targets, back-edges, conservative register-use intervals, operand hints and potential safepoints. `.fbc` remains the portable input image.
