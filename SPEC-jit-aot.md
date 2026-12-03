# Native code generation

Configure an x86-64 build with `meson setup build/jit-release --buildtype=release -Djit=enabled`. Meson uses the pinned AsmJit CMake subproject and incorporates its static objects into the runtime archive. The default `-Djit=disabled` configuration builds the interpreter. The independent `-Daot=enabled` switch builds the LLVM compiler and native image loader. Both switches default to disabled.

```text
feather run [--jit=off|auto|eager] program.fe
feathervm [--jit=off|auto|eager] program.fbc
```

An enabled VM starts in auto mode. Function entry and taken interpreter back-edges contribute to a heat threshold of 32. Eager mode requests compilation on the first entry. Use `Vm::SetJitMode` while idle to change modes. CLI workers inherit the selected mode and own their executable memory. Each VM retains its existing owner-thread execution contract. Debug controllers and finite instruction budgets select the interpreter for the entire invocation, including nested calls.

## JIT execution

Each compiled function has entry addresses indexed by bytecode PC. A region can start at function entry, on a hot back-edge, after an exception handler transfer, or after a runtime operation. Every native exit materializes live values in the VM register window. Straight-line numeric regions use up to three volatile XMM registers for frequently accessed slots. Entry guards check each input read before its first definition. An internal back-edge targets the poll after these guards because every definition in the region produces a number. A resume into the middle single-steps at its bytecode PC. Exits spill written residents and canonicalize arithmetic NaNs before exposing their bits to the VM. The native code borrows constants and per-site caches from its bound function. Code allocation uses separate writable and executable mappings. The per-VM executable-code budget is 64 MiB, with a limit of 65,536 instructions per compiled function. Functions above those limits or rejected by the executable allocator continue in the interpreter.

### Block-local guards

A successful field access proves the receiver register holds a shaped script object and resolves its field storage base (inline or overflow). Each new binding checks the VM-owned site against that shape. A subsequent read of the same field can reuse the validated binding. A store of a proven number can also use that binding’s primitive mask. An array hit proves indexed storage and supplies the data pointer and count. Every index still passes the integer and bounds checks. Both backends reuse these layout facts and numeric tag proofs along straight-line native execution. They load the current cell value at each read, including after a store through another register.

A destination write or clear kills the corresponding register facts. Control-flow joins, calls and instructions that can resize storage or transition a shape start a fresh set of facts. Inline native stores overwrite existing slots. A VM resume inside a dependent sequence enters a shared suffix that checks its own operands before joining the ordinary instruction stream.

A field store site records the receiver shape, field index, primitive type mask and an optional accepted value shape. On a successful checked store the VM records null acceptance from the field's declared contract. It may also record the actual shape of a matching local class or subclass whose identity is stable across module binding. The native store accepts a matching cached shape or an allowed null. A miss returns the unexecuted store PC for the VM's normal check and refill.

### Replayable native calls

A call through a global cell, register or resolved method can enter a rooted VM-local script function with the exact argument count. Shared analysis limits the private register window to 32 slots and distinguishes two kinds of body.

- **Pure functions** can contain up to 128 instructions, including guarded reads, numeric operations, branches, loops and calls. Every nested call must resolve to a pure entry. Global reads require a bound cell. Loop headers and private tail transfers poll the collection flag.
- **Single-store leaves** can contain up to 32 straight-line instructions. Guards run before the sole field or index store. Only infallible clears and a void return can follow it. An ordinary native region can call these setters directly.

Replay entries take a 32-bit depth budget and a pointer to the collection flag. They return the boxed result on success and the reserved word `UINT64_MAX` on a miss. A missing entry, failed operand or arity guard, pending loop collection or exhausted depth budget discards the private window. A nested miss propagates to the first caller backed by a VM frame. Its arguments and roots remain intact. That caller can enter the target through the real-frame helper or return the call PC to the VM.

At each entry from the VM trampoline the depth budget is the smaller of 64 and the number of frames remaining below the 1,024-frame limit. Replay and real-frame entries share this budget. Each private entry requires a positive budget and passes one less to its children. AsmJit loops back for guarded self tail calls. LLVM forwards the argument window with a guaranteed tail call. Both consume the same budget, so the VM decides frame reuse and reports overflow at the exact bytecode site.

Both backends probe the VM's four-entry method and local-class cast caches from newest to oldest. A method hit selects that entry's callable for an adjacent guarded call. The VM owns the storage, roots method targets and refills misses. Bound code reads the current sparse cast table through the function's site view.

Primitive `CheckType` instructions test boxed ranges directly for number, byte, bool, null (including void), string and dynamic. Equality instructions and their branch forms use IEEE equality for two numbers and boxed identity when either checked operand is bool or null. Branch release flags clear only marked string and object operands after comparison. Other pairs use the VM's equality rules, including mixed byte/number equality and string content comparison.

### Calls with VM frames

On a replay miss, ordinary code can enter an exact-arity compiled script target through a global, register or resolved method. Both backends materialize the caller's registers before the transfer. The host publishes `SavedIp = Code + Pc + 1`, which selects the pre-instruction root map. The callee borrows the argument suffix. While it is active, the collector scans the suspended caller only up to the beginning of the consumed call window.

Native calls, interpreter calls and tail transfers use the same VM frame operations. A regular call consumes one unit of native depth. Tail reuse preserves the parent continuation and restarts the native entry at constant C-stack depth. A zero budget exits at the unexecuted call. The iterative VM can then reuse a frame, push another one or report overflow at the 1,025th frame.

A normal return validates the value, completes the frame's result or discard continuation, and clears the consumed suffix according to the caller's initialization map. The helper returns the caller's current register address, since either VM stack can relocate. AsmJit jumps to the next instruction. The LLVM entry invokes its native region at that PC with the refreshed window. The region imports its promoted registers on entry. LLVM optimizes loops with a guarded monomorphic replay target separately from the frame driver so those loops can keep their register allocation.

Allocation, error creation, throws and pending collection can use the published real frames inside a native call. Other cold exits transfer the active frame and its exact unexecuted PC to the VM. The host completes member continuations and unwinds faults using the same saved call sites as interpreted execution. A pending collection that cannot be serviced keeps execution in the interpreter.

## Runtime ABI version 6

`src/Codegen/RuntimeAbi.hpp` is a C-compatible table for trusted code bound to a verified Feather image. Consumers check `Version` and `StructSize` before using a field. Context pointers are opaque. A site PC and the bound image supply operands, constants, names and call-window information.

The `Sites` table takes an activation and bytecode PC. Framed native code publishes its register window before invoking a site. The helper sets `SavedIp = Code + Pc + 1` so GC sees the pre-instruction roots, services pending collection and reads the operands from that frame. On success it returns the current register window and native execution continues at `Pc + 1` through a checked entry. Array data pointers, bounds and other block-local proofs must be reacquired. Private replay frames cannot invoke site operations.

- `FeatherCall` resolves the callable from the published call window or global and enters a real script frame.
- `FeatherNewInstance` uses the VM's default class construction and literal field initializers. `FeatherConcat` joins two boxed strings through the interpreter's string allocator.
- `FeatherStringIndexGet` and `FeatherStringIndexSet` use the boxed key's cached hash for a dictionary lookup. The setter checks its input before inserting or overwriting. A missing dictionary key on a read raises the ordinary member error at that PC.
- `FeatherArrayAdd` checks the prepared callable, receiver and arity. Success appends once, consumes the call window and honors the result or discard flag.

A null window transfers control to the host. A guard miss leaves the instruction unexecuted at its original PC. A fault records the exception for the host unwinder. A committed operation can only advance or fault. Each VM recycles swept script-object storage in fixed-size slabs. Allocation IDs, heap order and reachability continue to determine ownership and lifetime.

The ABI also provides these frame operations.

- `ExecuteInstruction` executes any opcode. This includes script, method, global and foreign calls, branch outcomes, return continuations and exception propagation.
- `Safepoint` publishes the site and checks for collection. `NewArray` allocates into a verified destination. `ActiveFrame` reacquires registers and constants after a call or frame change.
- `FeatherContinue` supplies a resume PC in the current top frame. `FeatherReturned` supplies a NaN-boxed result after the outermost return. `FeatherFault` transfers control to the host unwinder. C++ exceptions stay on the host side of the ABI.

`src/Codegen/Analysis.hpp` provides block leaders, branch targets, back-edges, conservative register-use intervals, operand hints, potential safepoints, numeric live-ins, ranked register candidates, replay eligibility and guarded call-target hints. `.fbc` remains the portable input image.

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

A `.fnc` is a trusted PE DLL with a C export named `FeatherAotQueryModule`. Its immutable descriptor records the FNC1 magic, format version 6, platform ABI, required runtime ABI version and minimum table size. Each module record supplies a logical path, the serialized bytecode, available debug symbols, and an ordered table of function constant indices, instruction counts, region entries and optional replay entries. The loader verifies the embedded Feather image and its bindings. VM-local function instances retain the mapping. Load a native image with the same trust you would give a native Feather extension.

Each entry accepts a bytecode PC, a register window, bound constants, per-VM cache views, a collection flag, a native activation and the host ABI. Instruction analysis supplies branch destinations and loop headers. A single LLVM module passes through the new pass manager's O3 pipeline before TargetMachine emits a COFF object for LLD. Target selection, object writing and linking live in `src/Aot/Linker.cpp`. The linker searches the configured LLVM bin directory, then PATH for LLD or the MSVC linker. MSVC LTCG runtime archives use the MSVC linker.

Generated regions execute guarded boxed arithmetic, comparisons, branches, array indexing, cached fields, globals and method lookup. Loop headers poll for collection. Up to 24 virtual registers are selected by operand frequency, weighted toward loops, and start in private scalar allocas. Every native entry imports their boxed bits. LLVM promotes the allocas to SSA, keeping numeric recurrences in floating-point registers. Numeric regions can defer NaN boxing until their outgoing edges. A forward may-write analysis includes back-edges, call windows, clears and conditional releases. Cold exits with the same set of possibly modified slots share a publication block and return their individual bytecode PCs. The borrowed register window, constants and site view have scoped argument alias guarantees. LLVM type-based alias metadata distinguishes boxed cells from layout and binding metadata within a native invocation. Replay entries import arguments into private scalars. A guarded static target uses a direct LLVM call, permitting O3 to inline helpers and optimize recursion. A VM-local table supplies the expected callable and site view for static targets in the same script. Dynamic calls use the live replay pointer and the callee’s own site view. Real-frame calls publish promoted slots before entering the runtime helper. Guard failures materialize the exact unexecuted PC. The host services pending collection and can execute the opcode once in the regular VM dispatch loop, including method and cast cache refills, string indexing and FFI.

### Standalone executable

`--exe` collects relative static imports from each initializer, including imports in bytecode-only projects. Extra arguments add modules to the image and can satisfy bare script imports. Every collected script shares one LLVM optimization unit. Functions in different bundled scripts can use the same guarded direct-call optimization.

The generated C entry calls the standalone host with the in-memory bundle. Module initialization, export visibility, class links, worker VMs and error propagation use the CLI module loader. The build places `libfeather-standalone.a` beside `featherc` with the runtime, CLI host, stdio and configured static dependencies. Only the compiler needs that archive, the linker and the Windows SDK. The resulting executable uses the configured CRT and can run in an empty directory. Applications using optional native libraries deploy those libraries in the usual module paths.

### Verification

Run `meson test -C build/native --print-errorlogs` for VM equivalence, debugger and budget fallback, malformed image rejection and isolated multi-script executables. From the repository root, `node benchmarks/aot.mjs build/native` measures the eleven script execution workloads from the runtime benchmark through the two runners and a standalone executable. It rotates execution order, checks every result and reports median milliseconds per workload over seven warmed samples of four executions. Timing includes one pipe round trip per sample and excludes startup and compilation. The C++ runtime benchmark also accepts `--aot workload.fnc` for in-process measurements with both the root and imported module bound to the native image.
