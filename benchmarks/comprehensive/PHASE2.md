# Phase 2 FFI performance on Windows x64

MSVC 19.51, Ryzen 7 5800X, Release with LTO enabled and PGO disabled. Each comparison uses elapsed milliseconds per workload. Lower is faster.

Compiled FFI sped up by 9.1× to 215.8× across the three target workloads. The buffer workload retained parity with LuaJIT. The standard regression check found repeatable slowdowns outside FFI.

## Implementation

- The compiler emits a verified call carrying the immutable C signature and an argument window. First-class declarations retain their Feather function contract for indirect invocation. The VM resolves the DLL and symbol at first use and caches the entry in the module’s declaration table. FBC is version 23, FNC is version 12, and the compiled runtime ABI is version 18.
- Shared SSA represents the foreign call and its writebacks. AsmJit and LLVM emit an indirect machine call to the resolved C address for supported signatures with up to eight arguments. Both check numeric type, range and integrality, marshal floating arguments in the C ABI, and guard pointer and UTF-8 string inputs. An immutable VM string caches the embedded-NUL scan. A guard miss resumes the original bytecode before calling C. Pointer results retain the library. Checked post-call conversions preserve the committed C call.
- Distinct, unforwarded locals use stack cells. The compiler snapshots their values after evaluating all argument expressions and writes the results back to their original slots. Forwarded or potentially aliased references use the dispatcher, which deduplicates by storage identity. The interpreter passes an existing register window. Common calls use inline storage with up to eight arguments. Large arities, transcoded UTF-16 strings, escaping references and owner-bearing pointer objects can require allocation.
- Callbacks reenter with a span of VM values and reuse execution storage. Recursive entry uses an independent frame. With the JIT enabled, eligible x64 signatures use an AsmJit C-ABI trampoline. Libffi closures handle by-reference callbacks, large arities and interpreter-only builds. Both paths check the owner thread, isolate exceptions and validate the return before exposing it to C. Outbound calls bracket the actual native invocation with the VM’s native-call depth.

## Comprehensive comparison

Each cell follows **baseline → Phase 1 → Phase 2**. A dash marks an engine or measurement absent in that phase. Four rotating, CPU-2-pinned rounds each ran a warm-up and a measured pass. All 336 samples passed the runner’s output checks. The PUC-Lua columns use batched CRT timings. [Protocol](README.md) · [Baseline measurements](../../build/field-opt/meson-logs/comprehensive-benchmarks.json) · [Phase 1 measurements](../../build/field-opt/meson-logs/comprehensive-phase1-benchmarks.json) · [Phase 2 measurements and executable hashes](../../build/field-opt/meson-logs/comprehensive-phase2-benchmarks.json)

| Workload | Interpreter | AsmJit | LLVM AOT | LuaJIT 2.1 | PUC-Lua 5.4.8 |
|---|---:|---:|---:|---:|---:|
| lzss_compress | 50.625 → 27.424 → 28.987 | 43.631 → 2.599 → 2.470 | 44.348 → 1.698 → 1.679 | 1.237 → 1.285 → 1.293 | — → 15.300 → 15.200 |
| lzss_decompress | 3.199 → 2.690 → 2.761 | 1.110 → 0.531 → 0.481 | 1.108 → 0.418 → 0.436 | 0.797 → 0.773 → 0.778 | — → 2.755 → 2.780 |
| json_parse_script | 470.641 → 72.857 → 74.780 | 501.052 → 38.653 → 39.489 | 519.985 → 35.498 → 35.495 | 5.840 → 5.922 → 6.392 | — → 39.625 → 39.625 |
| json_stringify_script | 191.690 → 53.163 → 53.860 | 204.941 → 42.226 → 41.821 | 205.249 → 40.220 → 40.718 | 3.602 → 3.326 → 3.591 | — → 13.042 → 12.833 |
| json_native_parse | 6.836 → 7.545 → 7.697 | 6.932 → 7.461 → 7.727 | 7.182 → 7.467 → 7.543 | — | — |
| json_native_stringify | 6.103 → 6.482 → 6.564 | 6.219 → 6.576 → 6.396 | 6.743 → 6.510 → 6.384 | — | — |
| ffi_scalar_loop | 35.489 → 35.357 → 6.234 | 40.868 → 40.833 → 0.493 | 40.466 → 39.265 → 0.182 | 0.074 → 0.075 → 0.075 | — |
| ffi_buffer_ptr | 16.285 → 16.650 → 16.215 | 16.568 → 16.657 → 15.831 | 16.646 → 16.705 → 15.061 | 15.867 → 16.276 → 16.000 | — |
| ffi_byref_string | 35.551 → 37.016 → 2.804 | 39.357 → 41.842 → 0.320 | 38.334 → 41.408 → 0.236 | 0.087 → 0.088 → 0.088 | — |
| ffi_callback_loop | 7.437 → 7.574 → 1.673 | 7.305 → 7.254 → 0.780 | 7.284 → 7.168 → 0.787 | 0.375 → 0.378 → 0.378 | — |

| FFI workload | Work per sample | Interpreter speedup | JIT speedup | AOT speedup | Phase 2 JIT / LuaJIT |
|---|---|---:|---:|---:|---:|
| ffi_scalar_loop | 65,536 C calls | 5.67× | 82.78× | 215.80× | 6.57× |
| ffi_byref_string | 20,000 C calls | 13.20× | 130.74× | 175.09× | 3.65× |
| ffi_callback_loop | 10,000 callbacks | 4.53× | 9.30× | 9.11× | 2.07× |
| ffi_buffer_ptr | 16 MiB transformed | 1.03× | 1.05× | 1.11× | 0.99× |

## Standard workload regression check

Paired Phase 1 → Phase 2 medians in milliseconds. Three process pairs per suite and engine alternated run order on CPU 2. Each process produced four batches of four invocations. The first batch was excluded from timing. All result values were checked against the saved reference. [Paired samples and VM hashes](../../build/field-opt/meson-logs/standard-phase2-benchmarks.json)

| Workload | Input per invocation | Interpreter | AsmJit | LLVM AOT |
|---|---|---:|---:|---:|
| fib_recursive | n = 26 | 16.697 → 17.433 | 0.567 → 0.570 | 0.503 → 0.500 |
| tak | (18, 12, 6) | 2.522 → 2.772 | 0.169 → 0.170 | 0.184 → 0.183 |
| binary_trees | 2 trees of depth 12 | 5.555 → 5.531 | 1.106 → 1.119 | 0.863 → 0.887 |
| nbody | 5 bodies × 2,000 steps | 7.221 → 7.559 | 0.912 → 0.917 | 0.522 → 0.514 |
| sieve | 50,001 entries | 3.573 → 3.611 | 0.806 → 0.776 | 0.626 → 0.629 |
| poly_dispatch | 256 receivers × 128 frames | 4.039 → 4.113 | 0.373 → 0.374 | 0.227 → 0.226 |
| string_dict | 16,384 updates, 256 keys | 1.533 → 1.655 | 0.684 → 0.689 | 0.628 → 0.627 |
| merge_sort | 4,096 elements | 4.131 → 4.101 | 0.874 → 0.881 | 0.798 → 0.796 |
| edit_distance | 256 × 256 cells | 3.548 → 3.759 | 0.913 → 0.911 | 0.477 → 0.465 |
| particles | 256 particles × 256 frames | 5.927 → 5.830 | 0.991 → 0.981 | 0.605 → 0.621 |
| particle_methods | 256 particles × 256 frames | 7.063 → 6.945 | 0.472 → 0.489 | 0.232 → 0.231 |

The initial screen flagged engine/workload pairs when all three paired process medians increased and the overall median increased by at least 1%. Seven interpreter workloads and one AOT workload met that criterion. No AsmJit workload met it.

Five further alternating pairs increased the interpreter inputs shown below. The AOT particles follow-up retained its original input. Every output agreed between Phase 1 and Phase 2. The final column counts paired rounds in which Phase 2 took longer. [Follow-up samples](../../build/field-opt/meson-logs/phase2-scaled-check.json)

| Workload | Follow-up input | Phase 1 ms | Phase 2 ms | Change | Slower pairs |
|---|---|---:|---:|---:|---:|
| Interpreter Fibonacci | n = 29 | 70.458 | 73.767 | +4.7% | 5/5 |
| Interpreter Tak | (23, 12, 6) | 18.527 | 20.042 | +8.2% | 5/5 |
| Interpreter n-body | 10,000 steps | 35.833 | 37.941 | +5.9% | 5/5 |
| Interpreter sieve | 200,001 entries | 14.112 | 14.382 | +1.9% | 4/5 |
| Interpreter polymorphic dispatch | 1,024 frames | 31.820 | 32.047 | +0.7% | 1/5 |
| Interpreter string dictionary | 131,072 updates | 10.178 | 11.208 | +10.1% | 5/5 |
| Interpreter edit distance | 512 × 512 cells | 13.812 | 14.298 | +3.5% | 5/5 |
| AOT particles | 256 particles × 256 frames | 0.607 | 0.617 | +1.6% | 5/5 |

A four-round control compared the delivered executables with two isolated Phase 2 builds. Both relinked an explicit VM object and used identical benchmark modules. One used unchanged source. The other moved the new FFI cache to the end of the private VM lifetime structure. Tak measured 18.392 ms in Phase 1, 20.129 ms in the delivered Phase 2 executable, 18.443 ms in the unmodified relink and 18.510 ms after moving the cache. The relink recovered most of the Tak difference. Moving the cache did little for n-body (36.787 → 36.820 ms) or string dictionary (10.927 → 10.944 ms). The experiment did not establish a general fix, so the delivery retains the measured production build. [Isolation measurements](../../build/field-opt/meson-logs/phase2-layout-check.json)

## Verification

| Configuration or contract | Result |
|---|---|
| Windows x64 Release, compiler, JIT, LLVM AOT and FFI | Full Meson build including the benchmark DLL. 103 passed, 6 expected failures, 0 unexpected failures. [Release test log](../../build/field-opt/meson-logs/testlog.txt) |
| Debug JIT with checked contracts | All six selected tests passed, covering SSA verification, JIT equivalence, interpreter and eager-JIT FFI, and callback GC in both modes. [Debug JIT log](../../build/phase1-jit-debug/meson-logs/testlog.txt) |
| Debug VM-only, compiler/JIT/AOT disabled | Six tests passed with FFI enabled and six with FFI disabled. The same serialized foreign-call and callback smoke program ran in the enabled build and produced the expected FFI-disabled error in the other build. [FFI-enabled log](../../build/ffi-phase2-vm-enabled/meson-logs/testlog.txt) · [FFI-disabled log](../../build/ffi-phase2-vm/meson-logs/testlog.txt) |
| Runtime DLL dependencies | The Release VM’s PE import table contained 12 Windows and CRT DLLs. It had zero LLVM or Cranelift imports. [PE import table](../../build/field-opt/meson-logs/phase2-pe-imports.txt) |
| Native-call GC deferral | A saved C callback forced pending collection. Interpreter, eager JIT and AOT each observed exactly **1 → 1 → 2** across entry, exit and the first post-return safepoint. Native-call depth returned to zero. The same three modes also rejected malformed UTF-8 injected at the VM boundary before calling C with a UTF-16 string. [GC test](../../tests/FfiGc.cpp) |
| Marshaling, ownership and callback errors | The fixture exercises all integer widths and boundaries, fractional values, NaN, infinity, embedded NUL, pointer ownership across reentry, indirect argument checks, distinct and shared references, same-slot forwarding, checked writeback, mixed scalar calling conventions, nested and saved callbacks, exception isolation, callback return overflow, foreign-thread refusal and consuming LastError. It also calls a missing symbol, leaves a missing DLL declaration unused, and exercises the nine-argument fallback. [Feather fixture](../../tests/fixtures/ffi.fe) · [C fixture](../../tests/FfiFixture.cpp) |

Measurements and execution tests cover Windows x64. The code includes SysV x64 argument placement. Its native execution was not verified on this host.


## Remaining opportunities

- In the scalar loop, 65,536 calls take 0.493 ms with AsmJit and 0.182 ms with AOT. Comparing the generated loop bodies and their register spills is a measurable next step. Both already use a native C call.
- Interpreter scalar calls take 6.234 ms. They still perform signature-driven marshaling and libffi dispatch on each call. A cached per-signature invocation stub could reduce that cost in builds that allow executable memory.
- Callback reentry is 0.780 ms per 10,000 callbacks with JIT, compared with 0.378 ms in LuaJIT. The reusable VM frame still performs ordinary execution entry and exports the result. A compiled callback entry specialized to the verified Feather signature could reduce that remaining work.
- The standard suite still has confirmed regressions. A source-attributed comparison of the two interpreter dispatch loops would help isolate the remaining costs. The relink experiment bounds what can be inferred from small timing changes alone.
