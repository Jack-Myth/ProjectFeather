# Native code generation

Configure an x86-64 build with `meson setup build/jit-release --buildtype=release -Djit=enabled`. Meson uses the pinned AsmJit CMake subproject and incorporates its static objects into libfeather. The default `-Djit=disabled` configuration builds the interpreter. The independent `-Daot=enabled` switch builds the native image loader and, when `compiler=true`, the LLVM compiler backend. Both switches default to disabled.

```text
feather run [--jit=off|auto|eager] program.fe
feathervm [--jit=off|auto|eager] program.fbc
```

An enabled VM starts in auto mode. Function entry and taken interpreter back-edges contribute to a heat threshold of 32. Eager mode requests compilation on the first entry. Use `Vm::SetJitMode` while idle to change modes. CLI workers inherit the selected mode and own their executable memory. Each VM retains its existing owner-thread execution contract. Debug controllers and finite instruction budgets select the interpreter for the entire invocation, including nested calls.

## JIT execution

Both native backends lower a frozen verified function through `BuildIr` and `OptimizeIr`. The AsmJit backend uses the VM's bound constants and site caches. An immutable summary of observed field bindings and monomorphic call targets supplements the portable predictions at compile time. Generated guards check the live VM bindings on every path that depends on them.

A compiled function accepts a VM window, activation and bytecode PC. Function entry, verified loop headers and catch entries import their own SSA inputs. An unsupported entry returns its requested PC to the dispatcher. Numeric operations use binary64 semantics. Boxing a floating value for the VM canonicalizes NaNs. Publication preserves address-taken homes, original actual arguments, live roots and the distinction between an unexecuted operation and a committed effect.

The x64 allocator solves live-in and live-out sets on the whole CFG. State slots, inline ancestors, safepoint roots and edge operands extend the corresponding live ranges. A linear scan considers GP and XMM intervals separately, uses holes, splits ranges at block boundaries and assigns spill slots under pressure. Pure instructions can reuse an input register after its final read. Constants live in a shared RIP-relative literal pool per entry. Edge copies resolve cycles through a temporary. Helper calls stage fixed arguments and preserve live volatile values. The prologue saves allocated nonvolatile registers. Windows code reserves shadow space, touches intervening stack pages and registers unwind information for both native entries. SysV uses its own argument and preservation masks.

Code allocation uses separate writable and executable mappings. Each VM has a 64 MiB executable-code budget and a limit of 65,536 bytecode instructions per compiled function.

## Runtime ABI version 23

Array offsets address the owning storage header. Exact boolean elements use one byte and have no GC edges. A native append checks the element contract and capacity before committing the cell and length without a safepoint. Boxed script edges link an old owner into the VM remembered list inline. On a capacity miss, both backends call `TryGrowArray` and reload the backing data pointer. Growth uses the VM storage policy and cannot collect. A pending collection or allocation failure resumes the original append in the VM. An unproven module-dependent contract uses the runtime descriptor check before the commit. Primitive checks and verified stores stay inline.

`StringByteAt` guards the integer index and its unsigned byte bound before loading from immutable string storage. A failed guard resumes the original access. Compiled string equality checks identity and byte length inline. The allocation-free `EqualStringBytes` ABI leaf compares the contents of two distinct strings whose lengths have already matched.

Binary string addition returns the other operand for an empty string and reuses cached short strings. Both native backends publish live roots before allocating a concatenation or substring. Substring uses the VM byte-range and UTF-8 checks. A failed check resumes at the original instruction.

A warmed array allocation uses the bound array descriptor when its type is independent of the calling environment and collection is clear. Native array type tests check the indexed layout and, for supported primitive arguments, the exact element mask.

LookupStringSlot returns an existing dictionary cell or null. Both native backends leave the fast path on a miss. A lookup may serve multiple accesses to the same SSA owner and key within a block. The verifier rejects reuse across calls, collection points and resizing operations. A successful native store records the generational write barrier.

Native bitwise operations consume the low 32 bits of truncated operands. Out-of-range and nonfinite conversions call an ABI leaf. Exact integer remainder preserves signed zero. Both backends check buffer receivers, indices and byte values before accessing fixed storage. A store with retained pointer fields resumes in the VM to invalidate overlapping owners.

The ABI supplies numeric leaf operations, object and remembered-list offsets, frame publication and GC safepoints. A warmed instance allocation can use its bound class layout when no collection is pending. A cold site enters the VM at the original allocation PC to establish the binding.

Both backends use a direct entry for eligible local script calls. The caller checks exact arity and the verified parameter contract. Captures, handlers, rest parameters and address-taken locals use physical frames. The platform ABI passes a direct context, remaining native depth and one boxed 64-bit word per actual argument. The caller reserves the maximum inline depth in its budget check. A fast entry can reuse that bound across its inlined calls. For SSA paths that cannot request collection, the clear flag established by the caller remains valid until the next collection-capable operation. A successful direct return supplies the boxed result in the native return register. Eligible self tail calls rebind arguments and reuse the activation. A sibling tail call consumes native stack budget. On a cold exit the VM applies its ordinary tail-frame reuse rules at that call site.

LLVM probes native instance methods with the VM's class-keyed cache. A stored native field supplies a callable without an implicit receiver. Replayable native functions accept boxed call windows with the current roots published. A miss or returned error resumes the original call. Functions that enter script, observe the caller, or perform externally visible writes require a physical VM frame.

A cold direct return records each logical frame as the machine stack unwinds. `BeginDirectExit` reserves the original actuals and a null-initialized register window. Generated code fills the frame from its SSA state. The physical caller publishes its state, then `ResumeDirect` reconstructs callees from outermost to innermost and resumes the innermost PC. Reconstruction completes before servicing a collection. The native depth budget includes virtual inline frames and is bounded by the remaining VM depth and a machine-stack limit.

## LLVM AOT on Windows x64

Configure from an x64 Native Tools prompt with LLVM 21 or 22. The Release configuration below uses the MSVC DLL CRT. A debug build against the same Release LLVM installation also needs `-Db_vscrt=md`. Meson queries `llvm-config` only when building `featherc` with AOT enabled. The LLVM emitter and object linker are private to that executable. Both static and shared `libfeather` provide LLVM-free loading and binding through `Feather/Aot.h`. A VM-only or library-only build can enable AOT without installing LLVM.

```text
meson setup build/native --buildtype=release -Daot=enabled -Dllvm_prefix=C:/path/to/llvm
meson compile -C build/native
featherc --aot main.fe
featherc --aot main.fbc -o compiled.fnc
feathervm main.fnc
feather run main.fnc
feather debug --listen localhost:4567 --wait-debugger main.fnc
```

### Native module

A `.fnc` exports `FeatherAotQueryModule`. The FNC1 header specifies format version 16, the platform, runtime ABI 23 and its exact table size. Each function record contains its constant index, instruction count and SSA entry. The loader verifies these against the embedded image before publishing any bindings. Each VM retains the mapped module and supplies its own constants and inline caches.

The compiler freezes the module, calls `BuildIr` with its verified function, then calls `OptimizeIr`. LLVM lowers block arguments to phis, scalars to native values, and shape and bounds checks to cold branches. Native entry at a loop or handler imports the published window through an explicit SSA predecessor. The verifier checks the graph before object emission. LLVM verifies the resulting module and runs O3 with ordinary binary64 semantics. Dynamic field accesses use shape-validated offsets and field-name TBAA. Virtual calls can use the bound receiver cache to enter one of several local native targets. Cache misses and external implementations use VM method resolution. The LLVM target and linker remain confined to the compiler. Freestanding Windows images include the x64 guard-page probe required for large spill frames.

### Frame publication and deoptimization

Both native backends publish the following states.

* A state gives a bytecode PC for each logical frame. A before-operation exit resumes at the unexecuted instruction. A committed continuation resumes at its successor. The code generator stores the described register values and preserves address-taken homes. Boxing a floating result canonicalizes NaNs and preserves the sign of zero.
* `RestoreInline` enters a VM frame using the parent's call PC, the bound function constant and the original boxed arguments. Publishing from outermost to innermost preserves call windows, result destinations, depth and error locations. `ResumeAt` hands the resulting frame to the VM. `UnwindAt` raises at the published throw PC and the existing VM handler machinery unwinds the physical frames.
* `StepState` takes an exact PC, a span of boxed GC roots and an operation or poll request. The span remains visible across nested calls. The helper returns the current register window or transfers to the host with the active frame and PC already published. An operation executed in temporarily materialized inline frames reads its results before `ReleaseInline` returns the enclosing window. Numeric SSA values occupy root slots only if their boxed representation can contain a reference.

### Verification

Run `meson test -C build/native --print-errorlogs` for VM equivalence, debugger and budget fallback, malformed image rejection and multi-module imports. From the repository root, `node benchmarks/aot.mjs build/native` measures the eleven script execution workloads from the runtime benchmark with the interpreter, AsmJit and .fnc. It rotates execution order, checks every result and reports median milliseconds per workload over seven warmed samples of four executions. Timing includes one pipe round trip per sample and excludes startup and compilation. The C++ runtime benchmark also accepts `--aot workload.fnc` for in-process measurements with both the root and imported module bound to the native image.
