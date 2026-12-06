# Phase 1 performance on Windows x64

Windows x64, Ryzen 7 5800X, MSVC 19.51, Meson Release with LTO and without PGO. The baseline includes the changes already present in the working tree at the start of Phase 1. [Benchmark protocol and inputs](README.md)

JIT compression improved 16.8×, decompression 2.1×, script JSON parse 13.0× and stringify 4.9×. AOT compression improved 26.1×. Three standard-size comparisons had repeatable increases that disappeared when the same workloads ran for eight times as many frames.

## Baseline diagnosis

The 189,251-byte JSON document contains 900 records. Compression reads 65,536 bytes and produces 10,328 bytes. The table below uses a separate source-attributed JIT build with timers around VM member lookup, slow calls, type operations and garbage collection. Times are from the second pass. Timers include their callees, so GC and helper times can overlap. The before/after benchmark below uses uninstrumented Release binaries.

| Workload | Timed work in the baseline | Other measured costs |
|---|---|---|
| LZSS compress, 49.53 ms | 70,738 calls to the three-byte hash. Its entry check on the typed array took 18.49 ms. The matcher compared 197,419 equal bytes. | No GC. A separate paired experiment moved hash computation outside timing and saved 15.17 ms JIT and 14.79 ms AOT. Hash, array checks and indexing overlap in that experiment. |
| LZSS decompress, 1.16 ms | Expanding the stream appends 65,536 numbers, including overlapping back-references. | No GC. Slow helper timers accounted for less than 0.01 ms. |
| JSON parse, 521.17 ms | 265,558 calls to `Peek`. Looking up `Get` consumed 83.94 ms, invoking it 48.73 ms and reading string length 13.11 ms. There were 54,003 calls to `Space` and 27,901 to `Take`. | 242 collections took 47.73 ms. The reader processed 14,850 strings. Their substring lookups and calls took 11.29 ms. Scanning 3,600 numbers cost 4.79 ms in lookup and native calls, including 1.26 ms in `Number.Parse`. Encoding the document once cost 0.07 ms. |
| JSON stringify, 223.95 ms | 15,751 visits to `Write`, 14,850 quoted strings and 98,190 scanned bytes. Looking up and calling `Get` cost 49.19 ms. Length lookup took 5.61 ms. Encoding took 12.11 ms in native calls plus 3.53 ms in lookups. | 69 collections took 20.46 ms. `Write` entered VM type/other slow operations 105,756 times for 18.82 ms. Final substrings took 7.83 ms, escape substrings 2.97 ms, number formatting 1.68 ms, and the final join 1.65 ms. |

A separate 100,000-iteration JIT probe measured the cost of entire script expressions. In milliseconds, `Get(i) + 0` took 67.2, binding `Get` once took 21.8–22.0, `Peek` took 73.7–74.5 and `string.Length` took 6.4–6.9. A typed numeric array read took 28.8–34.1, a write 26.5–26.6 and append 25.2–25.5. Bitwise AND took 3.25–3.27, a primitive `is` test 7.35–7.45, and the control loop 0.12–0.13. Isolated substring, parse, format, encode and two-item join expressions took 57–65, 54, 53–71, 111–112 and 52–61 ms respectively. These rates include script overhead and allocation. The source timers leave script traversal, native/interpreter transitions, arithmetic, indexing and dispatch together in the residual. [Source-attributed baseline timings](../../build/field-opt/meson-logs/phase1-baseline-profile.json)

A second profile partitioned elapsed time by the active materialized script frame. Inlined work is charged to its caller. In compression, `Hash3` accounted for 30.07 of 51.18 ms and `Compress` for 21.08 ms. During parsing, `Peek` accounted for 369.42 of 503.10 ms (73.4%), `ReadString` for 62.72 ms, `Value` for 17.80 ms, `Space` for 14.48 ms and `ReadNumber` for 11.79 ms. The remaining frames shared about 26.9 ms. During stringify, `Quote` accounted for 179.85 of 212.18 ms (84.8%), `Write` for 30.75 ms and `Stringify` for 1.55 ms. The operation probes and traversal counts preceded the implementation. The detailed timers were run against a reconstructed pre-phase build. [Full frame breakdown](../../build/field-opt/meson-logs/phase1-frame-sites.json)

## Implementation

- **Typed bytecode and VM.** The compiler recognizes built-in string and byte-buffer receivers. Length, byte load and byte store have dedicated operations. Direct method calls pass the receiver and a bounded argument window to the same implementation used for a first-class bound method. A host-provided buffer implementation retains its own lookup, receiver and argument-evaluation behavior. String length is the UTF-8 byte length. The VM caches the native factory for canonical buffers. Registered native-class methods already use a receiver-passed cache. Their dispatch path is shared by ordinary method calls. [Compiler](../../src/Compiler/Compiler.cpp) · [Bytecode verifier](../../src/Bytecode/Verifier.cpp) · [String methods](../../src/Value/StringMembers.cpp) · [Buffer methods](../../src/Value/ByteBuffer.cpp)
- **Shared SSA.** Bitwise instructions consume integer scalars, produce signed 32-bit results and propagate exact values and mask ranges to checked indexing. Value numbering reuses dominated conversions and guards. Exact primitive array contracts use the array's immutable element descriptor. The verifier can prove an erased array parameter at a same-module call while the callee retains its element contract. The VM and SSA builder share the verified set of native entry PCs. [IR builder](../../src/Codegen/BuildIr.cpp) · [Optimizer](../../src/Codegen/Optimize.cpp) · [VM dispatch](../../src/Vm/Vm.cpp)
- **JIT and AOT.** Both backends emit 32-bit bitwise operations, masked shifts, checked integer remainder and direct loads of length and backing bytes. Exceptional numeric inputs use the exact scalar fallback. Zero remainder retains the dividend sign. A store checks the index and byte before committing. When a buffer retains pointer owners, the checked VM path releases overlapping owners before writing. FBC is version 22, FNC is version 11, and the native runtime ABI is 17. [AsmJit backend](../../src/Jit/X64/AsmJitBackend.cpp) · [LLVM emitter](../../src/Aot/LlvmEmitter.cpp) · [Runtime ABI](../../src/Codegen/RuntimeAbi.h)
- **Inlining.** The existing shared inliner already bounded a callee to 600 IR nodes, total growth to 3,000 nodes, and inline depth to three. This change keeps its frame restoration, stack-depth guards and GC roots, extends verified argument proofs and tests an inlined byte-buffer read that can fail. [Inline implementation](../../src/Codegen/Optimize.cpp) · [Structural tests](../../tests/SsaIr.cpp) · [Verified comprehensive inline sites](../../build/field-opt/meson-logs/phase1-inline-sites.txt)

## Comprehensive benchmark

Median milliseconds per operation, before → after. Each run used four rotating process orders pinned to logical CPU 2. Each process executed one warm-up and one measured pass. All 336 samples in the new run passed the fixture and output checks. PUC-Lua 5.4.8 is new in this run. Its CRT clock used batches of at least 150 ms per reported sample. LuaJIT 2.1 used QPC. A dash marks a workload without a corresponding implementation. [Baseline samples](../../build/field-opt/meson-logs/comprehensive-benchmarks.json) · [Phase 1 samples and executable hashes](../../build/field-opt/meson-logs/comprehensive-phase1-benchmarks.json)

| Workload | Interpreter | AsmJit | LLVM AOT | LuaJIT 2.1 | PUC-Lua 5.4.8 |
|---|---:|---:|---:|---:|---:|
| lzss_compress | 50.625 → 27.424 | 43.631 → 2.599 | 44.348 → 1.698 | 1.237 → 1.285 | 15.300 |
| lzss_decompress | 3.199 → 2.690 | 1.110 → 0.531 | 1.108 → 0.418 | 0.797 → 0.773 | 2.755 |
| json_parse_script | 470.641 → 72.857 | 501.052 → 38.653 | 519.985 → 35.498 | 5.840 → 5.922 | 39.625 |
| json_stringify_script | 191.690 → 53.163 | 204.941 → 42.226 | 205.249 → 40.220 | 3.602 → 3.326 | 13.042 |
| json_native_parse | 6.836 → 7.545 | 6.932 → 7.461 | 7.182 → 7.467 | — | — |
| json_native_stringify | 6.103 → 6.482 | 6.219 → 6.576 | 6.743 → 6.510 | — | — |
| ffi_scalar_loop | 35.489 → 35.357 | 40.868 → 40.833 | 40.466 → 39.265 | 0.074 → 0.075 | — |
| ffi_buffer_ptr | 16.285 → 16.650 | 16.568 → 16.657 | 16.646 → 16.705 | 15.867 → 16.276 | — |
| ffi_byref_string | 35.551 → 37.016 | 39.357 → 41.842 | 38.334 → 41.408 | 0.087 → 0.088 | — |
| ffi_callback_loop | 7.437 → 7.574 | 7.305 → 7.254 | 7.284 → 7.168 | 0.375 → 0.378 | — |

## Standard workloads

Median milliseconds per invocation, before → after. Three paired process launches per engine and workload suite alternated the older and newer runtime on CPU 2. Each process produced four batches of four invocations. The first batch was excluded. All printed results matched the saved original release run. The reference used the pre-phase source, MSVC Release/LTO, and the saved original FBC and FNC files. [All paired samples and runtime hashes](../../build/field-opt/meson-logs/standard-phase1-benchmarks.json)

| Workload | Input per invocation | Interpreter | AsmJit | LLVM AOT |
|---|---|---:|---:|---:|
| fib_recursive | n = 26 | 16.440 → 16.613 | 0.570 → 0.572 | 0.505 → 0.502 |
| tak | (18, 12, 6) | 2.664 → 2.537 | 0.170 → 0.170 | 0.184 → 0.188 |
| binary_trees | 2 trees of depth 12 | 5.437 → 5.343 | 1.130 → 1.137 | 0.879 → 0.858 |
| nbody | 5 bodies × 2,000 steps | 7.234 → 7.105 | 0.919 → 0.922 | 0.516 → 0.515 |
| sieve | 50,001 entries | 3.543 → 3.433 | 0.748 → 0.777 | 0.558 → 0.570 |
| poly_dispatch | 256 receivers × 128 frames | 4.081 → 4.321 | 0.378 → 0.374 | 0.225 → 0.224 |
| string_dict | 16,384 updates, 256 keys | 1.601 → 1.527 | 0.709 → 0.674 | 0.639 → 0.616 |
| merge_sort | 4,096 elements | 4.229 → 4.089 | 0.865 → 0.856 | 0.794 → 0.799 |
| edit_distance | 256 × 256 cells | 3.775 → 3.617 | 0.915 → 0.916 | 0.464 → 0.463 |
| particles | 256 particles × 256 frames | 5.914 → 5.940 | 0.979 → 0.974 | 0.607 → 0.610 |
| particle_methods | 256 particles × 256 frames | 6.992 → 7.148 | 0.475 → 0.504 | 0.231 → 0.234 |

The three-round check found poly_dispatch interpreter (+5.9%), particle_methods interpreter (+2.2%), particle_methods AOT (+1.4%) slower in every pair with an overall median increase of at least 1%. A five-round follow-up increased the input sizes. Interpreter Fibonacci at n=30 took 112.47 → 113.44 ms (+0.9%), interpreter sieve at 200,001 entries took 14.74 → 13.96 ms (-5.3%), and JIT Nbody at 20,000 steps took 9.12 → 9.05 ms (-0.8%). All scaled checksums matched. [Scaled samples](../../build/field-opt/meson-logs/phase1-scaled-check.json)

An isolated seven-round JIT comparison found that a candidate LEA shortcut raised the 20,000-step Nbody median from 9.18 to 9.30 ms. Removing that shortcut also moved compression from 2.53 to 2.49 ms in the same comparison. The final backend uses the ordinary integer add. [Instruction-selection comparison](../../build/field-opt/meson-logs/phase1-instruction-selection.json)

To check the three increases, a second follow-up ran the same dispatch workloads for eight times as many frames. Interpreter polymorphic dispatch at 1,024 frames went from 33.05 to 31.90 ms. Interpreter particle methods at 2,048 frames went from 55.79 to 55.27 ms. At 2,048 frames AOT went from 1.762 to 1.756 ms and JIT from 3.662 to 3.662 ms. All results matched. Reordering class and array cast-cache checks in an experimental build produced mixed per-round results, so the delivered runtime retains its tested ordering. The short-workload increases remain visible in the table. [Scaled interpreter dispatch](../../build/field-opt/meson-logs/phase1-class-dispatch-check.json) · [Scaled JIT and AOT particle methods](../../build/field-opt/meson-logs/phase1-scaled-particle-methods.json)

## Verification

- Release built the VM, compiler, LLVM AOT compiler and FFI benchmark library. Meson reported 100 passes, six expected failures and zero unexpected failures. The FFI source, bytecode, eager JIT and AOT fixtures passed. [Release test log](../../build/field-opt/meson-logs/testlog.txt)
- Debug AsmJit equivalence and shared SSA verification both passed. Both native engines were checked against 924 interpreter operand/operation combinations and independent fixed bitwise expectations. Tests cover exact signed bitwise results, exceptional doubles, signed-zero remainder, bad indices and byte values, failed stores, overlapping and disjoint pointer owners, and an inlined bounds failure. The existing inline-frame suite also checks throwing calls, stack depth and GC. The comprehensive IR contains both calls to `Hash3` inlined in `Compress`, `Peek` in `Take`, and both in `ReadString`. [Debug test log](../../build/phase1-jit-debug/meson-logs/testlog.txt) · [Cross-engine numerical and buffer tests](../../tests/NativeGuards.hpp)
- The VM PE import table contains only Windows system and Microsoft C/C++ runtime DLLs. The JIT uses AsmJit. LLVM belongs to the separate AOT compiler. [PE import list](../../build/field-opt/meson-logs/phase1-pe-imports.txt)

## Remaining costs and Phase 2

The final diagnostic run recorded 5 collections in script parse (2.28 ms) and 10 in stringify (4.36 ms), down from 242 and 69. Reader string extraction spent 6.20 ms in direct substring calls. In stringify, 14,850 UTF-8 buffer encodes took 10.05 ms of native call time, quoted substring construction took 4.53 ms, number formatting took 1.66 ms, and the final join took 1.60 ms. Output construction, buffer ownership and script/native transitions still contribute materially. Compression made 70,738 hash calls in the source workload and the repeated slow array contract check disappeared. [Post-phase source timings](../../build/field-opt/meson-logs/phase1-last-sites.json)

The Phase 2 FFI baseline is ready. Scalar and by-reference calls still dominate the gap with LuaJIT. Script JSON stringify remains 12.7× slower than LuaJIT on this fixture, while Feather JIT decompresses the LZSS stream in 0.53 ms against LuaJIT’s 0.77 ms.
