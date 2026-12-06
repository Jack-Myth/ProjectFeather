# Phase 4 class calls

Small same-module constructors, ordinary static methods and closed instance methods now inline without profile data. Eligible monomorphic virtual calls that exceed the inline budget can call the callee’s native entry in both AsmJit and LLVM AOT. In the JSON parser, the optimized SSA for `JsonObject.Add` contains the inlined `Member` constructor. Two recursive `Reader.Value` calls survive inlining and qualify for direct entry.

**The zero-regression performance target was missed.** Against archived Phase 3, script JSON parse took 8.7% less time in the interpreter and 10.1% less in LLVM AOT. AsmJit parse took 8.6% longer. A six-round run pairing the previous and Phase 4 runtimes with both bytecode images reproduced the JIT slowdown.

## Call paths

| Call | Previous path | Phase 4 |
|---|---|---|
| Top-level local `def` | Verified `CallDirect`, eligible for direct entry and SSA inlining | The same bytecode contract. The interpreter enters the verified local script function directly. Global publication and argument evaluation retain their order. |
| Constructor with a body | Allocated an instance, loaded the constructor as a callable and issued a discarded dynamic `Call` | Allocates once, passes the fresh receiver as argument zero to a discarded `CallDirect` and retains the original instance as the expression result. The verifier can prove that receiver non-null. `NewTypedInstance` carries the applied descriptor for a generic constructor. |
| Class static method | Ordinary same-module statics already emitted `CallDirect`. Applied generic factories used `BindFactory`. | Ordinary statics share the local function fast path. Applied factories keep their bound type environment, including when the static method constructs another applied type from its own type parameters. |
| Instance method | Most typed calls emitted `CallVirtual`. A guarded target could inline, but a residual guarded call failed the native direct-call eligibility check. | A statically closed target emits receiver-first `CallDirect`. A virtual target keeps its dispatch guard and can use the same native entry after an exact target match. Dynamic method calls retain their callable and receiver for guard failure and resume. |

**Inheritance and evaluation order.** The compiler examines descendants after building the module’s class layouts. Both an exported class and every ancestor of an exported descendant remain open to external overrides. Interfaces keep virtual dispatch. Lexically private methods retain fixed binding. A fixed instance call evaluates and guards the receiver before evaluating its arguments. Method references use the same dispatch decision in their generated invocation wrappers. [Class analysis](../../src/Compiler/ClassAnalysis.inc) · [Call emission](../../src/Compiler/Compiler.cpp)

**Argument proofs.** The verifier already derived `ArgumentsProven` for direct and virtual opcodes. It now checks virtual method entry parameter types against the declaration and requires a stable virtual contract before granting the proof. Feather checks an override against its base signature *after* generic substitution. For example, the erased argument of `Sink<T>.Size` can be dynamic while `NumberSink.Size` requires a number. A call through raw `Sink` still enforces the concrete target’s contract. The compiler also checks rest types when comparing override signatures. [Language specification](../../SPEC-syntax.md) · [Layout verifier](../../src/Bytecode/ClassLayout.cpp) · [Bytecode verifier](../../src/Bytecode/Verifier.cpp)

**Native calls and cold exits.** The inliner and both emitters use one argument window. A virtual call passes receiver and arguments. A resolved method skips the callable slot and passes receiver and arguments. The identity guard and deoptimization state retain the original operands. An inherited implementation on a derived script receiver satisfies the same receiver contract. Both emitters check unproven primitive parameters before native entry and resume through the VM for types requiring runtime resolution. Exact arity, target eligibility, inline growth and stack-depth limits apply across call kinds. A call requiring default argument materialization uses ordinary VM preparation. [SSA construction](../../src/Codegen/BuildIr.cpp) · [Inliner](../../src/Codegen/Optimize.cpp) · [AsmJit](../../src/Jit/X64/AsmJitBackend.cpp) · [LLVM](../../src/Aot/LlvmEmitter.cpp)

Direct entries use the existing VM-local pending flag, depth budget and saved frame chain. A cold exit publishes the suspended call and its live values before resuming VM execution. Eligible direct self-tail calls reuse their frame. Tail-position sibling calls still take the existing tail-transfer path, including one call each to `ReadString` and `ReadNumber` in `Reader.Value`. Another `ReadString` call in that function inlines.

## Verification

| Configuration | Result |
|---|---|
| Release, JIT + AOT + FFI | 111 passed, 6 expected failures, 0 unexpected failures. Built the default target set and `ffi-bench-lib`. [Release log](../../build/field-opt/meson-logs/testlog.txt) |
| Debug JIT | 97 passed, 6 expected failures, 0 unexpected failures, including the full JIT, SSA, class, GC and FFI suites. [Debug JIT log](../../build/phase1-jit-debug/meson-logs/testlog.txt) |
| Debug VM-only, FFI enabled | 6 passed, 0 failures. This configuration runs its six compiler-independent tests. [VM-only log](../../build/ffi-phase2-vm-enabled/meson-logs/testlog.txt) |
| Release VM imports | `dumpbin /imports` listed 12 Windows and CRT DLLs. Zero LLVM or Cranelift imports. [PE import table](../../build/field-opt/meson-logs/phase4-pe-imports.txt) |

- The interpreter, eager JIT and native artifact tests exercise constructors with supplied and omitted arguments, inherited and recursive construction, exceptions, and generic constructors and factories. An applied constructor creates a nested `Box<T>` and the fixture checks its runtime type. Recursive methods on both module-private and exported classes keep an allocated value live across a forced collection. [Class-call fixture](../../tests/fixtures/class-calls.fe)
- The cross-module test first calls an inherited implementation on an exported child twelve times, then supplies an external subclass. Two calls through the private ancestor must reach the external override and return a combined **24**. The module pair also exercises interface dispatch, a method reference and a receiver replaced during argument evaluation. The existing generic and multimodule tests exercise explicit `super` method calls. Interpreter, eager JIT and FNC runs cover the pair. [Base](../../tests/fixtures/oop-base.fe) · [Importing module](../../tests/fixtures/oop-main.fe)
- Both recursive method forms reach the 1,024-frame boundary and raise the same overflow at the same byte offset as the interpreter. A separate cold-exit test compares all eight function names and PCs with the interpreter debugger trace. Existing FFI and GC fixtures also exercise `vm.Invoke`. [Stack and debugger checks](../../tests/NativeGuards.hpp) · [GC fixture](../../tests/fixtures/vm-gc.fe)
- SSA tests verify the fresh receiver, constructor flags, two inlined field stores and guard-free inlining of all three closed class call kinds. They also force guarded typed and dynamic method calls to survive inlining and verify their native argument windows. A verifier mutation test changes both method-body and wrapper parameter metadata and requires rejection. [SSA tests](../../tests/SsaIr.cpp) · [Verifier tests](../../tests/TypedBytecode.cpp)

## Comprehensive comparison

Windows x64, MSVC 19.51, Release/LTO, logical CPU 2. Each cell shows **baseline → archived Phase 3 → Phase 4** in milliseconds per invocation, lower is better. Four rounds rotated engine order and excluded the warm-up from the median. All 336 Phase 4 rows passed the fixture and checksum checks. LuaJIT is 2.1 and PUC-Lua is 5.4.8. A dash denotes an unavailable result. [Runner and workload definitions](README.md) · [Baseline](../../build/field-opt/meson-logs/comprehensive-benchmarks.json) · [Phase 3](../../build/field-opt/meson-logs/comprehensive-phase3-benchmarks.json) · [Phase 4 timings and hashes](../../build/field-opt/meson-logs/comprehensive-phase4-benchmarks.json)

| Workload | Input | Checksum | Interp | JIT | AOT | LuaJIT | PUC-Lua |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| lzss_compress | 65,536 bytes | 1180725244 | 50.625 → 29.287 → 27.481 | 43.631 → 2.649 → 2.480 | 44.348 → 1.661 → 1.648 | 1.237 → 1.331 → 1.289 | — → 15.350 → 15.500 |
| lzss_decompress | 10,328 bytes | 1653638347 | 3.199 → 2.797 → 2.560 | 1.110 → 0.488 → 0.450 | 1.108 → 0.467 → 0.472 | 0.797 → 0.784 → 0.767 | — → 2.640 → 2.674 |
| json_parse_script | 189,251 bytes | 1720422677 | 470.641 → 58.778 → 53.673 | 501.052 → 20.749 → 22.541 | 519.985 → 21.048 → 18.930 | 5.840 → 6.057 → 6.450 | — → 39.250 → 38.900 |
| json_stringify_script | 900 rows | 1720422677 | 191.690 → 22.582 → 21.560 | 204.941 → 12.571 → 12.756 | 205.249 → 11.648 → 11.084 | 3.602 → 3.994 → 3.764 | — → 13.375 → 12.958 |
| json_native_parse | 189,251 bytes | 1720422677 | 6.836 → 8.028 → 7.434 | 6.932 → 7.683 → 7.861 | 7.182 → 7.449 → 7.404 | — | — |
| json_native_stringify | 900 rows | 1720422677 | 6.103 → 7.446 → 7.166 | 6.219 → 6.810 → 6.468 | 6.743 → 7.285 → 6.877 | — | — |
| ffi_scalar_loop | 65,536 calls | 2088960 | 35.489 → 6.453 → 6.564 | 40.868 → 0.540 → 0.554 | 40.466 → 0.182 → 0.180 | 0.074 → 0.075 → 0.075 | — |
| ffi_buffer_ptr | 16 MiB | 4171537861 | 16.285 → 16.230 → 16.036 | 16.568 → 15.761 → 15.653 | 16.646 → 15.362 → 15.067 | 15.867 → 16.007 → 15.922 | — |
| ffi_byref_string | 20,000 calls | 48280000 | 35.551 → 3.054 → 2.991 | 39.357 → 0.322 → 0.322 | 38.334 → 0.231 → 0.229 | 0.087 → 0.087 → 0.087 | — |
| ffi_callback_loop | 10,000 callbacks | 62881 | 7.437 → 1.717 → 1.688 | 7.305 → 0.781 → 0.761 | 7.284 → 0.763 → 0.747 | 0.375 → 0.378 → 0.379 | — |

The previous Release VM saved from the checkout before editing had SHA-256 prefix `57aeffd10aa0`. The archived Phase 3 VM had prefix `635905602016`. The following comparison reran the saved previous compiler and VM on the same machine. Each cell gives **fresh previous → Phase 4**. The script inputs and checksums match, and both Lua executables were identical across the two fresh runs. [Fresh previous-build results](../../build/field-opt/meson-logs/comprehensive-phase4-reference.json)

| Workload | Interpreter | AsmJit | LLVM AOT | LuaJIT | PUC-Lua |
| --- | ---: | ---: | ---: | ---: | ---: |
| json_parse_script | 56.037 → 53.673 (-4.2%) | 20.255 → 22.541 (+11.3%) | 19.996 → 18.930 (-5.3%) | 5.759 → 6.450 (+12.0%) | 39.750 → 38.900 (-2.1%) |
| json_stringify_script | 21.061 → 21.560 (+2.4%) | 11.855 → 12.756 (+7.6%) | 10.474 → 11.084 (+5.8%) | 3.442 → 3.764 (+9.3%) | 12.346 → 12.958 (+5.0%) |

## Paired 11-workload comparison

The previous and Phase 4 compilers each produced their own bytecode and native images. Five alternating process pairs per mode ran the standard inputs on CPU 2. Each process timed four batches of four invocations. The table uses the median of the last three batches per process and then the median across process medians. Every output matched the established standard result. For Lua, each timed batch averaged 64 invocations of the same input to reduce clock quantization. A dagger marks a median latency increase of at least 1% with Phase 4 slower in at least four of five pairs. [Paired Feather samples](../../build/field-opt/meson-logs/standard-phase4-benchmarks.json) · [Lua samples](../../build/field-opt/meson-logs/standard-phase4-lua.json)

| Workload | Input | Interpreter | AsmJit | LLVM AOT | LuaJIT | PUC-Lua |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| fib_recursive | n = 26 | 16.642 → 16.329 (-1.9%) | 0.566 → 0.565 (-0.1%) | 0.500 → 0.499 (-0.4%) | 0.844 | 7.984 |
| tak | (18, 12, 6) | 2.527 → 2.429 (-3.9%) | 0.169 → 0.169 (-0.3%) | 0.186 → 0.186 (+0.0%) | 0.203 | 1.312 |
| binary_trees | 2 trees, depth 12 | 5.435 → 5.337 (-1.8%) | 1.094 → 1.162 (+6.2% †) | 0.848 → 0.832 (-1.9%) | 1.531 | 5.766 |
| nbody | 5 bodies × 2,000 steps | 7.383 → 6.940 (-6.0%) | 0.900 → 0.904 (+0.4%) | 0.513 → 0.515 (+0.3%) | 0.531 | 5.875 |
| sieve | 50,001 entries | 3.565 → 3.610 (+1.3% †) | 0.739 → 0.742 (+0.5%) | 0.630 → 0.639 (+1.5%) | 0.391 | 3.016 |
| poly_dispatch | 256 receivers × 128 frames | 4.027 → 4.057 (+0.7%) | 0.373 → 0.374 (+0.3%) | 0.227 → 0.225 (-0.8%) | 0.391 | 2.438 |
| string_dict | 16,384 updates, 256 keys | 1.582 → 1.582 (+0.1%) | 0.686 → 0.687 (+0.2%) | 0.622 → 0.625 (+0.5%) | 0.359 | 1.125 |
| merge_sort | 4,096 values | 4.161 → 4.155 (-0.2%) | 0.853 → 0.856 (+0.3%) | 0.788 → 0.798 (+1.3% †) | 0.703 | 2.516 |
| edit_distance | 256 × 256 cells | 3.647 → 3.623 (-0.6%) | 0.908 → 0.906 (-0.3%) | 0.462 → 0.462 (-0.0%) | 0.375 | 3.297 |
| particles | 256 particles × 256 frames | 5.816 → 5.546 (-4.6%) | 0.978 → 0.956 (-2.2%) | 0.613 → 0.609 (-0.6%) | 0.281 | 5.078 |
| particle_methods | 256 particles × 256 frames | 6.888 → 6.839 (-0.7%) | 0.469 → 0.485 (+3.3% †) | 0.227 → 0.224 (-1.2%) | 0.406 | 5.719 |

JIT `binary_trees` (+6.2%) and `particle_methods` (+3.3%) were slower in four of five pairs. Interpreter `sieve` increased 1.3% in the median with four slower pairs, and AOT `merge_sort` increased 1.3% with five. JIT `poly_dispatch` and `edit_distance` changed by +0.3% and −0.3%, respectively.

## Larger inputs

Both compilers rebuilt all eleven workloads with increased input sizes, including fresh AOT images. Five rounds checked all results across versions and engines. The table uses the same latency units and dagger criterion as the standard comparison. [Input changes and samples](../../build/field-opt/meson-logs/phase4-scaled-check.json)

| Workload | Larger input | Interpreter | AsmJit | LLVM AOT |
| --- | ---: | ---: | ---: | ---: |
| fib_recursive | n = 29 | 70.384 → 67.451 (-4.2%) | 2.501 → 2.520 (+0.7%) | 2.259 → 2.248 (-0.5%) |
| tak | (23, 12, 6) | 18.378 → 17.713 (-3.6%) | 1.251 → 1.252 (+0.1%) | 1.380 → 1.405 (+1.8%) |
| binary_trees | 2 trees, depth 14 | 21.666 → 21.432 (-1.1%) | 3.019 → 3.237 (+7.2%) | 3.038 → 3.072 (+1.1%) |
| nbody | 5 bodies × 10,000 steps | 37.085 → 34.703 (-6.4%) | 4.564 → 4.585 (+0.5%) | 2.577 → 2.576 (-0.1%) |
| sieve | 200,001 entries | 14.117 → 14.373 (+1.8% †) | 2.746 → 2.863 (+4.2% †) | 2.118 → 2.112 (-0.3%) |
| poly_dispatch | 256 receivers × 1,024 frames | 32.145 → 32.662 (+1.6% †) | 2.980 → 3.008 (+0.9%) | 1.827 → 1.831 (+0.2%) |
| string_dict | 131,072 updates, 256 keys | 10.631 → 10.761 (+1.2% †) | 3.547 → 3.553 (+0.2%) | 3.067 → 3.108 (+1.3%) |
| merge_sort | 16,384 values | 18.726 → 18.656 (-0.4%) | 4.011 → 3.978 (-0.8%) | 3.702 → 3.671 (-0.8%) |
| edit_distance | 512 × 512 cells | 14.495 → 14.080 (-2.9%) | 3.764 → 3.744 (-0.5%) | 1.834 → 1.856 (+1.2% †) |
| particles | 512 particles × 512 frames | 23.155 → 22.162 (-4.3%) | 3.752 → 3.717 (-0.9%) | 2.348 → 2.342 (-0.2%) |
| particle_methods | 512 particles × 512 frames | 27.786 → 27.086 (-2.5%) | 1.879 → 1.939 (+3.2%) | 0.900 → 0.915 (+1.7% †) |

Interpreter `sieve` met the slowdown criterion at both input sizes. At the larger sizes, JIT `sieve`, interpreter `string_dict` and AOT `edit_distance` were slower in all five pairs. Interpreter `poly_dispatch` and AOT `particle_methods` were slower in four. The larger JIT `binary_trees` and `particle_methods` medians also increased, with fewer than four slower pairs.

The larger-input control also ran an intermediate Phase 4 interpreter on the same Phase 4 bytecode. After bypassing dynamic target resolution for verified local functions, fib_recursive moved from 73.465 to 67.451 ms and tak moved from 18.996 to 17.713 ms.

## Crossed runtime and image check

Six further CPU-pinned rounds rotated the four combinations of VM and compiled image. Each image was compiled from the same input source with its corresponding compiler. The script JSON rows use the comprehensive fixture. The other rows use the larger inputs above. [Crossed samples](../../build/field-opt/meson-logs/phase4-runtime-image.json)

| Workload / engine | Previous VM + previous image | Previous VM + Phase 4 image | Phase 4 VM + previous image | Phase 4 VM + Phase 4 image |
| --- | ---: | ---: | ---: | ---: |
| json_parse_script / JIT | 20.603 | 22.484 | 23.594 | 22.604 |
| json_stringify_script / JIT | 12.524 | 12.459 | 12.478 | 12.705 |
| binary_trees / JIT | 3.171 | 3.014 | 3.091 | 3.400 |
| binary_trees / AOT | 2.966 | 2.931 | 3.082 | 3.095 |
| particle_methods / JIT | 1.872 | 1.856 | 1.935 | 1.937 |

On script JSON parse, changing only the bytecode increased JIT latency from 20.603 to 22.484 ms. Changing only the VM increased it to 23.594 ms. For `particle_methods`, switching the image moved the median by at most 0.016 ms with either VM. That loop calls through an indexed receiver. The bytecode instructions of `BuildTree`, `TreeSum` and `BinaryTrees` matched across compilers, and that workload’s node class has no constructor body. The measurements do not establish a single cause for the native slowdowns.
