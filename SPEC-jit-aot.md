# Native code generation

Configure an x86-64 build with `meson setup build/jit-release --buildtype=release -Djit=enabled`. Meson uses the pinned AsmJit CMake subproject and incorporates its static objects into libfeather. The default `-Djit=disabled` configuration builds the interpreter. The independent `-Daot=enabled` switch builds the native image loader and, when `compiler=true`, the LLVM compiler backend. Both switches default to disabled.

```text
feather run [--jit=off|auto|eager] program.fe
feathervm [--jit=off|auto|eager] program.fbc
```

An enabled VM starts in auto mode. Function entry and taken interpreter back-edges contribute to a heat threshold of 32. Eager mode requests compilation on the first entry. Use `Vm::SetJitMode` while idle to change modes. CLI workers inherit the selected mode and own their executable memory. Each VM retains its existing owner-thread execution contract. Debug controllers and finite instruction budgets select the interpreter for the entire invocation, including nested calls.

## JIT execution

Both native backends lower a frozen verified function through `BuildIr` and `OptimizeIr`. The AsmJit backend uses the VM's bound constants and site caches. An immutable summary of observed field bindings and monomorphic call targets supplements the portable predictions at compile time. Generated guards check the live VM bindings on every path that depends on them.

Verifier facts retain closed type-table indices for applied types and callable signatures. A load from `Array<T>` carries the element contract into SSA. A field of an applied class is interpreted in the receiver's type environment. A verified direct callee can supply its result contract across a call boundary. Virtual dispatch and imported proxies require independent evidence for the actual target.

A nullable class element requires a null check before dereference. A fixed method target can then be called or inlined, and fields can be accessed by slot. Verified array writes still perform bounds or capacity checks and the GC write barrier. Raw arrays can contain unrelated receiver types and can require dynamic member lookup.

A compiled function accepts a VM window, activation and bytecode PC. Function entry, verified loop headers and catch entries import their own SSA inputs. An unsupported entry returns its requested PC to the dispatcher. Numeric operations use binary64 semantics. Boxing a floating value for the VM canonicalizes NaNs. Publication preserves address-taken homes, original actual arguments, live roots and the distinction between an unexecuted operation and a committed effect.

The x64 allocator solves live-in and live-out sets on the whole CFG. State slots, inline ancestors, safepoint roots and edge operands extend the corresponding live ranges. A linear scan considers GP and XMM intervals separately, uses holes, splits ranges at block boundaries and assigns spill slots under pressure. Pure instructions can reuse an input register after its final read. Constants live in a shared RIP-relative literal pool per entry. Edge copies resolve cycles through a temporary. Helper calls stage fixed arguments and preserve live volatile values. The prologue saves allocated nonvolatile registers. Windows code reserves shadow space, touches intervening stack pages and registers unwind information for both native entries. SysV uses its own argument and preservation masks.

Code allocation uses separate writable and executable mappings. Each VM has a 64 MiB executable-code budget and a limit of 65,536 bytecode instructions per compiled function.

## Runtime ABI version 34

Both backends embed native object offsets from the same layout definition. The loader rejects images with a different layout. Array offsets address the owning storage header. Exact bool and byte elements use one byte each. Number elements store IEEE binary64. These three representations have no GC edges. SSA can use the same storage for a fresh dynamic array when all uses are visible and every store has the same primitive type. The array retains its dynamic contract on a native exit and widens to boxed storage if a subsequent VM store needs it. A native append checks the element contract and capacity before committing the cell and length without a safepoint. Boxed script edges link an old owner into the VM remembered list inline. On a capacity miss, both backends call `TryGrowArray` and reload the backing data pointer. Growth uses the VM storage policy and cannot collect. A pending collection or allocation failure resumes the original append in the VM. An unproven module-dependent contract uses the runtime descriptor check before the commit. Primitive checks and verified stores stay inline.

`StringByteAt` guards the integer index and its unsigned byte bound before loading from immutable string storage. A failed guard resumes the original access. Compiled equality compares two script references or null by identity and preserves the bytecode’s operand-release flags. Compiled string equality checks identity and byte length inline. The allocation-free `EqualStringBytes` ABI leaf compares the contents of two distinct strings whose lengths have already matched.

Binary string addition returns the other operand for an empty string and reuses cached short strings. Both native backends publish live roots before allocating a concatenation or substring. Substring uses the VM byte-range and UTF-8 checks. A failed check resumes at the original instruction.

VM, JIT and AOT resolve typed allocations through the module’s type guard. An open expression uses the explicit closure or factory environment, falling back to the current receiver. The VM caches the array application by element descriptor and the class layout by instantiated descriptor. A native allocation can use either binding while collection is clear. Native array type tests check the indexed layout and, for supported primitive arguments, the exact element mask.

LookupStringSlot returns an existing dictionary cell or null. Both native backends leave the fast path on a miss. A lookup may serve multiple accesses to the same SSA owner and key within a block. The verifier rejects reuse across calls, collection points and resizing operations. A successful native store records the generational write barrier.

Native bitwise operations consume the low 32 bits of truncated operands. Out-of-range and nonfinite conversions call an ABI leaf. Exact integer remainder preserves signed zero. Both backends check buffer receivers, indices and byte values before accessing fixed storage. A store with retained pointer fields resumes in the VM to invalidate overlapping owners.

The ABI supplies numeric leaf operations, frame publication and GC safepoints. A warmed instance allocation can use its bound class layout when no collection is pending. A cold site enters the VM at the original allocation PC to establish the binding.

A frozen VM module has one guard record per type-expression index. Local closed contracts are bound at module load. Linked and native contracts bind when their declarations become available. Open contracts retain their substitutions by canonical environment. A physical frame supplies its explicit environment or its current receiver. Inlined methods carry that receiver as an SSA operand. Both backends compare script instance descriptors and verified callable signatures directly. A guard miss can validate a projection or callable through the VM-owned record while keeping the native frame live. A rejected check resumes at the original bytecode for conversion or an exception. Relinking clears dependent substitutions and accepted projections and signatures.

Both backends use a direct entry for eligible local script calls. A static call supplies omitted literal defaults as SSA operands and checks the parameter contract. Reconstruction reads the original arity from the bytecode call window. Handlers, rest parameters, byref parameters and address-taken locals use physical frames. AsmJit resolves dynamic script calls against the current VM and module. A matching worker takes the boxed callable after its arguments when it needs captures. A miss leaves the original call to the VM. LLVM workers use fastcc with a direct context, remaining depth and typed parameters. LLVM workers take the invoked callable box as their final argument. A bound closure supplies its own type environment and captures, including during reconstruction of a cold frame. Replayable scalar callbacks pass a null box. The caller reserves the maximum inline depth in its budget check. A fast entry can reuse that bound across its inlined calls. For SSA paths that cannot request collection, the clear flag established by the caller remains valid until the next collection-capable operation. A successful direct return supplies the boxed result in the native return register. Eligible self tail calls rebind arguments and reuse the activation. A sibling tail call consumes native stack budget. On a cold exit the VM applies its ordinary tail-frame reuse rules at that call site.

A frozen module summarizes the possible heap writes of each function. Local direct calls with proven arguments propagate fixed field slots, array element writes and length changes through the call graph to a fixed point. High field indices share one conservative bit. Unknown targets, imports and unverified stores invalidate the entire summary. Both backends use these facts to reuse independent reads. Calls retain their ordering, recovery state and GC obligations. Element stores may alias through a different array reference. A resize invalidates the backing pointer and element reads, while fixed object slots remain independent.

The verifier computes temporary register liveness across branches and loops, including implicit operand windows and the temporary prefix visible to handlers. Recovery snapshots retain locals, address-taken homes, original arguments and live temporaries. If analysis exceeds its budget the verifier keeps all temporaries. The same live sets determine block inputs, VM frame initialization, GC roots and the deletion of nonthrowing temporary copies. Direct exits record offsets into one reusable value buffer per execution and restore frames from outermost to innermost.

An SSA call can resolve a function constant, a closure construction or an inlined function parameter. A named definition read retains its publication and identity check. At an unresolved call LLVM checks the current callable’s VM-local module binding, boxed adapter and arity. A polymorphic script method call probes the four VM method-cache entries and uses the matching callable through the same adapter. The adapter validates the arguments and calls its typed worker. Call boundaries share positive type-guard proofs for closed parameter contracts with matching executable types. A leaf worker needs no root span. A collection-capable worker receives a caller with its live roots published. A contract miss resumes the unexecuted call, while a worker exit restores the saved logical frames and closure instance.

LLVM probes native instance methods with the VM's class-keyed cache. A stored native field supplies a callable without an implicit receiver. Replayable native functions accept boxed call windows with the current roots published. A miss or returned error resumes the original call. Functions that enter script, observe the caller, or perform externally visible writes require a physical VM frame.

LLVM can execute closure construction, script field stores and cold instance or array allocation with live native root spans. A successful operation continues at the next native instruction. A field validation miss reaches the original PC before the write. The VM handles script setters and reports contract failures there.

Within the inline budget, a literal callback can use its creation-time capture operands directly. Native code materializes a non-escaping closure on demand when publishing a frame, sharing its identity across local slots and original arguments. For a locally bound generic predicate, signature guards share a prototype for its reified type environment. Frame recovery materializes a distinct closure with its original capture snapshot and environment. Captured references remain roots at each collecting call. A loop resume entry can specialize a callback by guarding the actual closure prototype and loading its captured values. Values passed to unresolved calls, stored, returned or merged across different iterations keep their ordinary closure object.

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

A native registry can register a non-throwing C++ leaf with `FastFunction(name, pointer, parameterNames)`. Embedders can pass `NativeBinding::Scalar(pointer, parameterNames)` to `NativeModuleBuilder::AddFunction`. These functions accept up to fourteen by-value `double` or `bool` parameters and return either scalar. A leaf must not enter the VM, allocate Feather objects or collect. Clock reads are permitted and each call executes in program order.

For a matching native declaration, `ResolveNative` captures the member before argument evaluation. A VM-local cache traces the namespace and callable. `CallScalar` carries an arity-terminated bitmap of the C types. Both native backends guard the captured callable, ABI and argument types, honor pending collection, and bracket the platform C call with the VM's native depth counter. A miss resumes the original instruction. Floating results remain binary64 in scalar SSA and use normal NaN canonicalization on publication. An ordinary binding can satisfy the same declaration and retains its frame, argument checks and exception handling.

A `.fnc` exports `FeatherAotQueryModule`. The FNC1 header specifies format version 18, the platform, runtime ABI 34, its exact table size and the object layout fingerprint. Each function record contains its constant index, instruction count, SSA entry, optional boxed callable and callback entries, and the worker collection summary. The loader verifies these against the embedded image before publishing any bindings. Each VM retains the mapped module and supplies its own constants and inline caches.

The compiler freezes the module, calls `BuildIr` with its verified function, then calls `OptimizeIr`. LLVM lowers block arguments to phis, scalars to native values, and shape and bounds checks to cold branches. Native entry at a loop or handler imports the published window through an explicit SSA predecessor. The verifier checks the graph before object emission. LLVM verifies the resulting module and runs O3 with ordinary binary64 semantics. Dynamic field accesses use shape-validated offsets and field-name TBAA. Virtual calls can use the bound receiver cache to enter one of several local native targets. Cache misses and external implementations use VM method resolution. The LLVM target and linker remain confined to the compiler. Freestanding Windows images include the x64 guard-page probe required for large spill frames.

### Frame publication and deoptimization

Both native backends publish the following states.

* A state gives a bytecode PC for each logical frame. A before-operation exit resumes at the unexecuted instruction. A committed continuation resumes at its successor. The code generator stores the described register values and preserves address-taken homes. Boxing a floating result canonicalizes NaNs and preserves the sign of zero.
* `RestoreInline` enters a VM frame using the parent's call PC, the bound function constant and the original boxed arguments. Publishing from outermost to innermost preserves call windows, result destinations, depth and error locations. `ResumeAt` hands the resulting frame to the VM. `UnwindAt` raises at the published throw PC and the existing VM handler machinery unwinds the physical frames.
* `StepState` takes an exact PC, a span of boxed GC roots and an operation or poll request. The span remains visible across nested calls. The helper returns the current register window or transfers to the host with the active frame and PC already published. An operation executed in temporarily materialized inline frames reads its results before `ReleaseInline` returns the enclosing window. Numeric SSA values occupy root slots only if their boxed representation can contain a reference.

### Verification

Run `meson test -C build/native --print-errorlogs` for VM equivalence, debugger and budget fallback, malformed image rejection and multi-module imports. From the repository root, `node benchmarks/aot.mjs build/native` measures the eleven script execution workloads from the runtime benchmark with the interpreter, AsmJit and .fnc. It rotates execution order, checks every result and reports median milliseconds per workload over seven warmed samples of four executions. Timing includes one pipe round trip per sample and excludes startup and compilation. The C++ runtime benchmark also accepts `--aot workload.fnc` for in-process measurements with both the root and imported module bound to the native image.
