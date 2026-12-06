# Phase 3 string primitives and major GC

Windows x64, MSVC 19.51, Ryzen 7 5800X. The Release build used LTO with PGO disabled. All latency figures are milliseconds per invocation.

Compared with Phase 2, script JSON parse sped up **1.90× with AsmJit** and **1.69× with LLVM AOT**. Stringify sped up **3.33×** and **3.50×** respectively.

## Implementation

- `StringMembers.h` and `StringMembers.cpp` define `string.ByteAt(index: number): byte` and share index validation with the VM. A byte index is also valid. Every byte of a UTF-8 sequence is addressable, including a continuation byte. The [language specification](../../SPEC-syntax.md) documents the contract.
- `ClassAnalysis.inc` and `Compiler.cpp` emit `StringByteAt` for known strings. The verifier requires a string receiver and a number or byte index and records a byte result. The shared SSA checks integer conversion and unsigned bounds before `LoadStringByte`. AsmJit emits a zero-extending byte load and LLVM emits an `i8` load followed by zero extension. Guard failures resume at the access with its before-operation frame state.
- `Vm::Dispatch::CallBuiltin` reads the substring arguments directly from VM registers. The public and VM paths use the same range and UTF-8 endpoint validator. A full slice returns its receiver. Other slices pass a view over the receiver's storage into `BoxString`, which probes the short-string table before allocating.
- Both native emitters implement string equality for value-producing and branching comparisons. Identity and unequal lengths resolve inline. Only distinct strings of the same length call the allocation-free byte comparison in the runtime ABI. Mixed string comparisons check for pending errors and preserve temporary-release semantics. The formats are FBC 24, FNC 13 and native runtime ABI 19.
- After a major collection, the next wrapper limit is the surviving wrapper count plus `max(1024, surviving wrappers, old script objects / 2)`, with saturating addition. Nursery scheduling, tracing, roots, write barriers and safepoints use their existing paths.
- The Feather JSON reader, quoter and LZSS input conversion use `ByteAt` directly. Both languages still scan previous members for duplicate keys and use the same incremental concatenation in `Quote`. The JSON fixture contains 189,251 bytes and both JSON operations produce checksum **1720422677**.

## Verification

| Configuration | Result |
|---|---|
| Release, JIT, AOT and FFI | 103 passed, 6 expected failures, 0 unexpected failures. The benchmark DLL target was explicitly built. [Release test log](../../build/field-opt/meson-logs/testlog.txt) |
| Debug JIT | 9 passed, including SSA, eager-JIT equivalence, bytecode and source verification, strings, GC and both FFI callback modes. [Debug JIT log](../../build/phase1-jit-debug/meson-logs/testlog.txt) |
| Debug VM-only, FFI enabled | 6 passed with compiler, JIT and AOT disabled. [VM-only log](../../build/ffi-phase2-vm-enabled/meson-logs/testlog.txt) |
| Release VM PE imports | 12 Windows and CRT DLLs. Zero LLVM or Cranelift imports. [Full import table](../../build/field-opt/meson-logs/phase3-pe-imports.txt) |
| Callback GC | Interpreter, eager JIT and AOT each observed **1 → 1 → 2**. [Contract test](../../tests/FfiGc.cpp) |

The string fixture exercises ASCII, multibyte and empty strings, invalid numeric indices including NaN and infinity, direct calls, dynamic receivers, bound methods, exact error messages, UTF-8 slice boundaries, both substring overloads and mixed-type equality. Compile-time tests check arity and type diagnostics. Host tests check storage identity, short-slice interning, reclamation across 24 allocation batches and survival of the rooted old graph. Bytecode mutation tests reject invalid operand proofs. The SSA test checks the direct load and guard resume PC. [String fixture](../../tests/fixtures/strings.fe) · [Host GC tests](../../tests/M3.cpp) · [Verifier tests](../../tests/TypedBytecode.cpp) · [SSA tests](../../tests/SsaIr.cpp)

## Comprehensive comparison

Each cell gives **baseline → Phase 1 → Phase 2 → Phase 3**. Each Phase 3 value is the median of four measured runs on logical CPU 2, with a warm-up per process and rotating engine order. All 336 warm-up and measured rows passed the runner's checks. LZSS compresses 65,536 bytes into 10,328 bytes, with compressed and decompressed checksums **1180725244** and **1653638347**. A dash indicates an unavailable comparison. [Protocol](README.md) · [Baseline](../../build/field-opt/meson-logs/comprehensive-benchmarks.json) · [Phase 1](../../build/field-opt/meson-logs/comprehensive-phase1-benchmarks.json) · [Phase 2](../../build/field-opt/meson-logs/comprehensive-phase2-benchmarks.json) · [Phase 3 samples and hashes](../../build/field-opt/meson-logs/comprehensive-phase3-benchmarks.json)

| Workload | Input per invocation | Checksum | Interp | JIT | AOT | LuaJIT | PUC-Lua |
|---|---:|---:|---:|---:|---:|---:|---:|
| lzss_compress | 65,536 input bytes | 1180725244 | 50.625 → 27.424 → 28.987 → 29.287 | 43.631 → 2.599 → 2.470 → 2.649 | 44.348 → 1.698 → 1.679 → 1.661 | 1.237 → 1.285 → 1.293 → 1.331 | — → 15.300 → 15.200 → 15.350 |
| lzss_decompress | 10,328 input bytes | 1653638347 | 3.199 → 2.690 → 2.761 → 2.797 | 1.110 → 0.531 → 0.481 → 0.488 | 1.108 → 0.418 → 0.436 → 0.467 | 0.797 → 0.773 → 0.778 → 0.784 | — → 2.755 → 2.780 → 2.640 |
| json_parse_script | 189,251 bytes | 1720422677 | 470.641 → 72.857 → 74.780 → 58.778 | 501.052 → 38.653 → 39.489 → 20.749 | 519.985 → 35.498 → 35.495 → 21.048 | 5.840 → 5.922 → 6.392 → 6.057 | — → 39.625 → 39.625 → 39.250 |
| json_stringify_script | 900 rows | 1720422677 | 191.690 → 53.163 → 53.860 → 22.582 | 204.941 → 42.226 → 41.821 → 12.571 | 205.249 → 40.220 → 40.718 → 11.648 | 3.602 → 3.326 → 3.591 → 3.994 | — → 13.042 → 12.833 → 13.375 |
| json_native_parse | 189,251 bytes | 1720422677 | 6.836 → 7.545 → 7.697 → 8.028 | 6.932 → 7.461 → 7.727 → 7.683 | 7.182 → 7.467 → 7.543 → 7.449 | — | — |
| json_native_stringify | 900 rows | 1720422677 | 6.103 → 6.482 → 6.564 → 7.446 | 6.219 → 6.576 → 6.396 → 6.810 | 6.743 → 6.510 → 6.384 → 7.285 | — | — |
| ffi_scalar_loop | 65,536 calls | 2088960 | 35.489 → 35.357 → 6.234 → 6.453 | 40.868 → 40.833 → 0.493 → 0.540 | 40.466 → 39.265 → 0.182 → 0.182 | 0.074 → 0.075 → 0.075 → 0.075 | — |
| ffi_buffer_ptr | 16 MiB | 4171537861 | 16.285 → 16.650 → 16.215 → 16.230 | 16.568 → 16.657 → 15.831 → 15.761 | 16.646 → 16.705 → 15.061 → 15.362 | 15.867 → 16.276 → 16.000 → 16.007 | — |
| ffi_byref_string | 20,000 calls | 48280000 | 35.551 → 37.016 → 2.804 → 3.054 | 39.357 → 41.842 → 0.320 → 0.322 | 38.334 → 41.408 → 0.236 → 0.231 | 0.087 → 0.088 → 0.088 → 0.087 | — |
| ffi_callback_loop | 10,000 callbacks | 62881 | 7.437 → 7.574 → 1.673 → 1.717 | 7.305 → 7.254 → 0.780 → 0.781 | 7.284 → 7.168 → 0.787 → 0.763 | 0.375 → 0.378 → 0.378 → 0.378 | — |

## Choosing the wrapper threshold

Three Release probe builds used the same runtime sources and link procedure. They varied the old-generation contribution to wrapper growth between zero (`wrapper`), half the old-object count (`half`) and the full count (`full`). All policies retained the 1,024 floor and surviving-wrapper growth. Three CPU-pinned rounds rotated policy order. The single-pass column uses the second pass of the ordinary comprehensive workload. The steady column uses the median of three 24-call means after warm-up, with each operation running in its own VM. [Per-call timings and GC counts](../../build/field-opt/meson-logs/phase3-gc-policies.json)

| Engine | Growth | Parse single / steady ms | Parse peak wrappers / heap / retained | Parse majors | Stringify single / steady ms | Stringify peak wrappers / heap / retained | Stringify majors |
|---|---:|---:|---:|---:|---:|---:|---:|
| JIT | wrapper | 31.884 / 24.297 | 5,736 / 30,946 / 2,868 | 134 | 19.598 / 14.593 | 6,454 / 19,509 / 3,227 | 103 |
| JIT | half | 20.498 / 20.918 | 14,210 / 73,521 / 4,324 | 30 | 12.120 / 13.701 | 10,016 / 23,071 / 3,490 | 45 |
| JIT | full | 20.973 / 21.124 | 23,841 / 107,191 / 2,185 | 22 | 12.203 / 12.677 | 16,462 / 29,518 / 3,408 | 28 |
| AOT | wrapper | 29.433 / 22.444 | 5,736 / 30,946 / 2,868 | 134 | 16.533 / 13.019 | 6,454 / 19,509 / 3,227 | 103 |
| AOT | half | 21.104 / 20.993 | 14,210 / 73,521 / 4,324 | 30 | 11.170 / 12.278 | 10,016 / 23,071 / 3,490 | 45 |
| AOT | full | 20.969 / 20.663 | 23,841 / 107,191 / 2,185 | 22 | 10.626 / 11.924 | 16,462 / 29,518 / 3,408 | 28 |

The count columns give the maximum resident string and native wrappers, the maximum simultaneous wrappers plus script objects, and the maximum wrappers retained immediately after a major sweep. Each maximum is measured independently. The probe sampled before each sweep and forced one last sample after execution, covering setup, the 24 calls and validation. Only collection shrinks these heaps. Major counts exclude the forced final sample.

The selected half-old allowance reduced the sustained parse wrapper peak from 23,841 to 14,210 versus full-old. The simultaneous heap peak fell from 107,191 to 73,521. Compared with wrapper-only, major collections fell from 134 to 30 during the parse run and from 103 to 45 during stringify. The table shows the latency cost and memory savings of collecting sooner than full-old.

## Sustained JSON latency

Each production engine ran three fresh processes per operation, with a warm-up parse and stringify followed by 24 consecutive calls. Parse checks the 900-row count after each call and the canonical bytes at the end. Stringify checks each output against the original. All runs verify the final checksum. Cells show the median process mean followed by the 95th percentile of all 72 individual calls. PUC-Lua uses its millisecond CRT clock. No forced collection occurs in these timings. [Per-call samples](../../build/field-opt/meson-logs/phase3-steady.json)

| 24 consecutive calls | JIT | AOT | LuaJIT | PUC-Lua |
|---|---:|---:|---:|---:|
| json_parse_script | 21.035 / 24.649 | 20.938 / 24.281 | 3.716 / 7.423 | 41.333 / 49.000 |
| json_stringify_script | 13.821 / 15.696 | 12.809 / 15.475 | 3.562 / 5.004 | 13.458 / 15.000 |

## Standard regression check

The Phase 2 executable was saved before editing and its SHA-256 matched the Phase 2 report. Separate FBC and FNC files were compiled for their respective runtimes. Three process pairs alternated run order on CPU 2. Each process ran four batches of four invocations. The first batch warmed the engine and all output values were checked. Cells give **Phase 2 → Phase 3**. A dagger marks an increase of at least 1% with all three process pairs slower, the same screening rule as Phase 2. [Paired samples and hashes](../../build/field-opt/meson-logs/standard-phase3-benchmarks.json)

| Workload | Input per invocation | Interpreter | AsmJit | LLVM AOT |
|---|---:|---:|---:|---:|
| fib_recursive | n = 26 | 17.946 → 17.371 (-3.2%) | 0.589 → 0.572 (-2.9%) | 0.503 → 0.513 (+2.1%) |
| tak | (18, 12, 6) | 2.638 → 2.635 (-0.1%) | 0.171 → 0.170 (-0.4%) | 0.185 → 0.188 (+1.6%**†**) |
| binary_trees | 2 trees, depth 12 | 5.634 → 5.835 (+3.6%) | 1.333 → 1.186 (-11.1%) | 1.067 → 1.051 (-1.4%) |
| nbody | 5 bodies × 2,000 steps | 7.650 → 7.476 (-2.3%) | 0.941 → 0.946 (+0.6%) | 0.516 → 0.521 (+1.0%) |
| sieve | 50,001 entries | 3.573 → 3.578 (+0.2%) | 0.804 → 0.809 (+0.7%) | 0.634 → 0.671 (+5.9%) |
| poly_dispatch | 256 receivers × 128 frames | 4.216 → 4.190 (-0.6%) | 0.380 → 0.377 (-0.8%) | 0.237 → 0.237 (-0.1%) |
| string_dict | 16,384 updates, 256 keys | 1.647 → 1.662 (+0.9%) | 0.703 → 0.691 (-1.7%) | 0.636 → 0.682 (+7.3%) |
| merge_sort | 4,096 values | 4.294 → 4.298 (+0.1%) | 0.877 → 0.948 (+8.1%**†**) | 0.794 → 0.828 (+4.3%) |
| edit_distance | 256 × 256 cells | 3.767 → 3.919 (+4.0%**†**) | 0.931 → 0.924 (-0.7%) | 0.476 → 0.537 (+12.7%**†**) |
| particles | 256 × 256 frames | 6.078 → 6.200 (+2.0%**†**) | 0.978 → 0.983 (+0.6%) | 0.628 → 0.627 (-0.2%) |
| particle_methods | 256 × 256 frames | 7.212 → 7.311 (+1.4%) | 0.498 → 0.485 (-2.6%) | 0.232 → 0.229 (-1.3%) |

Five more alternating pairs checked the screen and string dictionary. FBC runs increased the inputs shown below using the same numeric constants in both versions. AOT repeated the standard native images. Every output matched across engines in each paired comparison. [Follow-up samples](../../build/field-opt/meson-logs/phase3-scaled-check.json)

| Workload | Engine | Input | Phase 2 ms | Phase 3 ms | Change | Slower pairs |
|---|---|---|---:|---:|---:|---:|
| binary_trees | Interpreter | depth 12 | 5.479 | 5.585 | +1.9% | 4/5 |
| edit_distance | LLVM AOT | standard input | 0.461 | 0.527 | +14.3% | 5/5 |
| edit_distance | Interpreter | 512 × 512 cells | 14.326 | 14.255 | -0.5% | 2/5 |
| merge_sort | AsmJit | 4,096 values | 0.897 | 0.866 | -3.4% | 0/5 |
| particle_methods | Interpreter | 512 particles × 512 frames | 27.706 | 28.324 | +2.2% | 4/5 |
| particles | Interpreter | 512 particles × 512 frames | 22.999 | 23.957 | +4.2% | 5/5 |
| string_dict | LLVM AOT | standard input | 0.643 | 0.618 | -4.0% | 1/5 |
| string_dict | AsmJit | 131,072 updates | 3.559 | 3.500 | -1.7% | 1/5 |
| string_dict | Interpreter | 131,072 updates | 11.115 | 11.079 | -0.3% | 0/5 |
| tak | LLVM AOT | standard input | 0.184 | 0.187 | +1.7% | 4/5 |

Repeatable increases of at least 1% occurred in Interpreter binary_trees (+1.9%, 4/5), LLVM AOT edit_distance (+14.3%, 5/5), Interpreter particle_methods (+2.2%, 4/5), Interpreter particles (+4.2%, 5/5), LLVM AOT tak (+1.7%, 4/5). The standard suite therefore misses the zero-regression target.

In a separate four-round isolation experiment with identical link commands, extracting the interpreter byte-read handler changed scaled string dictionary from 11.419 to 10.958 ms and edit distance from 15.268 to 14.624 ms. The same change lowered interpreter JSON parse from 58.76 to 56.55 ms in a three-round check. The delivered interpreter uses the separate handler. Comparing two AOT equality orderings changed edit distance from 0.504 to 0.501 ms against 0.460 ms for Phase 2. That experiment did not explain the full AOT gap. The final emitter also declares the byte-comparison leaf read-only. [Isolation runs](../../build/field-opt/meson-logs/phase3-isolation.json) · [JSON cross-check](../../build/field-opt/meson-logs/phase3-json-isolation.json)

A final six-round AOT control used the same CPU and rotated the four images. Edit distance took 0.4567 ms in Phase 2 and 0.5241 ms in the delivered Phase 3 build. Restoring the scalar guard's former branch weights while keeping native string equality reduced this to 0.4902 ms. Restoring both the earlier scalar-only equality lowering and its temporary-release projections as an experimental control recovered 0.4557 ms. This localizes the regression to the changed equality lowering and projections together. The experiment does not distinguish the individual cost of each. The weighting change also increased particle-method latency from 0.2230 to 0.2353 ms. The delivered compiler retains native string equality and the measured Phase 3 configuration. [Six-round AOT control](../../build/field-opt/meson-logs/phase3-aot-control.json)
