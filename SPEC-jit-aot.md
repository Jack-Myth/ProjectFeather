# Native code generation

Configure an x86-64 build with `meson setup build/jit-release --buildtype=release -Djit=enabled`. Meson uses the pinned AsmJit CMake subproject and incorporates its static objects into the runtime archive. The default `-Djit=disabled` configuration builds the interpreter. The independent `-Daot=enabled` switch builds the LLVM compiler and native image loader. Both switches default to disabled.

```text
feather run [--jit=off|auto|eager] program.fe
feathervm [--jit=off|auto|eager] program.fbc
```

An enabled VM starts in auto mode. Function entry and taken interpreter back-edges contribute to a heat threshold of 32. Eager mode requests compilation on the first entry. Use `Vm::SetJitMode` while idle to change modes. CLI workers inherit the selected mode and own their executable memory. Each VM retains its existing owner-thread execution contract. Debug controllers and finite instruction budgets select the interpreter for the entire invocation, including nested calls.

## JIT execution

Each compiled function has entry addresses indexed by bytecode PC. A region can start at function entry, on a hot back-edge, after an exception handler transfer, or after a runtime operation. Every native exit materializes live values in the VM register window. Straight-line numeric regions use up to three volatile XMM registers for frequently accessed slots. Entry guards check each input read before its first definition. An internal back-edge targets the poll after these guards because every definition in the region produces a number. A resume into the middle single-steps at its bytecode PC. Exits spill written residents and canonicalize arithmetic NaNs before exposing their bits to the VM. The native code borrows constants and per-site caches from its bound function. Code allocation uses separate writable and executable mappings. The per-VM executable-code budget is 64 MiB, with a limit of 65,536 instructions per compiled function. Functions above those limits or rejected by the executable allocator continue in the interpreter.

A call through a global cell, a register, or a resolved method can enter a compiled script leaf directly. The current VM-local callable supplies its entry and exact simple arity. A method-cache hit can forward the target into an adjacent call. The resolved pair remains in the caller window for fallback. Each eligible callee executes with a private window containing its arguments. The shared leaf analysis bounds the body and window to 32 instructions and slots, excludes allocation and nested calls, and allows an observable store only before infallible clears and a void return. A miss discards the private window and replays the call, letting the VM report faults in the actual callee frame. Execution at the VM frame limit uses the normal frame checks.

A guard miss returns the original PC before committing the instruction. A successful return supplies the boxed result and the return PC. The VM owns call frames, tail calls, continuations and exception handlers. A runtime exit publishes `SavedIp = Code + Pc + 1`. The collector scans the pre-instruction initialization mask at that PC. Allocation, host calls and collection take place outside native regions. Native loop headers poll the collection flag. The VM services pending collection at the published site before re-entry. A collection that stays pending keeps execution in the interpreter until it clears.

## Runtime ABI version 1

`src/Codegen/RuntimeAbi.hpp` is a C-compatible table for trusted code bound to a verified Feather image. Consumers check `Version` and `StructSize` before using a field. Context pointers are opaque. A site PC and the bound image supply operands, constants, names and call-window information.

- `ExecuteInstruction` executes any opcode. This includes script, method, global and foreign calls, branch outcomes, return continuations and exception propagation.
- `Arithmetic` handles binary arithmetic and its immediate forms. `Member` handles field/index reads and writes and method resolution. `RuntimeOperation` handles global access, object and instance construction, type checks, references, callbacks, FFI, error construction and throw. The opcode-to-helper mapping lives in `RuntimeBridge::Helper`.
- `Safepoint` publishes the site and checks for collection. `NewArray` allocates into a verified destination. `ActiveFrame` reacquires registers and constants after a call or frame change.
- `FeatherContinue` supplies a resume PC in the current top frame. `FeatherReturned` supplies a NaN-boxed result after the outermost return. `FeatherFault` transfers control to the host unwinder. C++ exceptions stay on the host side of the ABI.

`src/Codegen/Analysis.hpp` provides block leaders, branch targets, back-edges, conservative register-use intervals, operand hints, potential safepoints, numeric live-ins, ranked register candidates and the replayable-leaf predicate. `.fbc` remains the portable input image.

## LLVM AOT on Windows x64

Configure from an x64 Native Tools prompt with a matching LLVM 21 installation. The Release configuration below uses the MSVC DLL CRT. A debug build against the same Release LLVM installation also needs `-Db_vscrt=md`. The build queries `llvm-config` only when AOT is enabled. Only `featherc` links LLVM. The runners use the platform dynamic loader.

```text
meson setup build/native --buildtype=release -Daot=enabled -Dllvm_prefix=C:/path/to/llvm
meson compile -C build/native
featherc --aot main.fe
featherc --aot main.fbc -o compiled.fnc
feathervm main.fnc
feather run main.fnc
feather debug --listen localhost:4567 --wait-debugger main.fnc
featherc --aot --exe main.fe -o app.exe
featherc --aot --standalone main.fe extra.fe -o app.exe
```

### Native module

A `.fnc` is a trusted PE DLL with a C export named `FeatherAotQueryModule`. Its immutable descriptor records the FNC1 magic, format version, platform ABI, required runtime ABI version and minimum table size. Each module record supplies a logical path, the serialized bytecode, available debug symbols, and an ordered table of function constant indices, instruction counts and entry pointers. The loader verifies the embedded Feather image and its bindings. VM-local function instances retain the mapping. Load a native image with the same trust you would give a native Feather extension.

Each entry accepts a bytecode PC, a register window, bound constants, per-VM cache views, a collection flag and the host ABI. Instruction analysis supplies branch destinations and loop headers. A single LLVM module passes through the new pass manager's O3 pipeline before TargetMachine emits a COFF object for LLD. Target selection, object writing and linking live in `src/Aot/Linker.cpp`. The linker searches the configured LLVM bin directory, then PATH for LLD or the MSVC linker. MSVC LTCG runtime archives use the MSVC linker.

Generated regions execute guarded boxed arithmetic, comparisons, branches, array indexing, cached fields, globals and method lookup. Loop headers poll for collection. Up to four frequently used virtual registers start in private scalar allocas. Every native entry imports their boxed bits. LLVM promotes the allocas to SSA, keeping numeric recurrences in floating-point registers. Numeric regions can defer NaN boxing until their outgoing edges. A cold return publishes the promoted slots before the VM can collect, call or single-step. A successfully inlined leaf operates on private arguments and cannot inspect its caller’s registers. The register window, constant pool and site descriptor have disjoint storage. Heap objects reached through boxed values can alias. Cold exits materialize registers and return the exact unexecuted PC. The host publishes the pre-instruction root map and uses the ABI single-step operation or its call/return trampoline. Exceptions, allocating operations, FFI and general calls retain the VM's frame and continuation semantics.

### Standalone executable

`--exe` collects relative static imports from each initializer, including imports in bytecode-only projects. Extra arguments add modules to the image and can satisfy bare script imports. Every collected script shares one LLVM optimization unit. Statically identified short leaf calls can inline across modules after a VM-local target and arity guard. A speculative callee uses a private register window. An observable store is eligible only when the remaining instructions can complete without another guard.

The generated C entry calls the standalone host with the in-memory bundle. Module initialization, export visibility, class links, worker VMs and error propagation use the CLI module loader. The build places `libfeather-standalone.a` beside `featherc` with the runtime, CLI host, stdio and configured static dependencies. Only the compiler needs that archive, the linker and the Windows SDK. The resulting executable uses the configured CRT and can run in an empty directory. Applications using optional native libraries deploy those libraries in the usual module paths.

### Verification

Run `meson test -C build/native --print-errorlogs` for VM equivalence, debugger and budget fallback, malformed image rejection and isolated multi-script executables. From the repository root, `node benchmarks/aot.mjs build/native` measures the eleven script execution workloads from the runtime benchmark through the two runners and a standalone executable. It rotates execution order, checks every result and reports median milliseconds per workload over seven warmed samples of four executions. Timing includes one pipe round trip per sample and excludes startup and compilation. The C++ runtime benchmark also accepts `--aot workload.fnc` for in-process measurements with both the root and imported module bound to the native image.
