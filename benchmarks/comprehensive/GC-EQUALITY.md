# VM garbage collection controls and AOT equality

`vm.GC` is a read-only native class. The compiler checks its static methods through both direct and aliased imports. `RunSuppressed(fn)` calls `fn()` and propagates its value or Error. A per-VM RAII counter defers routine collections until the outermost scope exits. The script object limit still triggers emergency major collection. `Collect()` explicitly runs a major collection, including inside a suppressed scope. [Module specification](../../SPEC-modules.md#垃圾回收)

The VM recognizes the two GC methods by callable identity. A script callback shares the active run, and the collector traces the callback and suspended callers, including their compiled roots. External native calls retain their depth guard. The specification also documents explicit capture-list lambdas and bound delegates for socket callbacks. [VM dispatch](../../src/Vm/Vm.cpp) · [GC scheduling and roots](../../src/Vm/Gc.cpp)

LLVM emits the string identity and length checks when either operand has a string type fact. Generic equality guards the number and boolean cases and sends other values to the existing VM fallback. Successful scalar comparisons reuse the operands for temporary-release projections. Emitting integer identity before floating equality restores the boxed-boolean instruction schedule in the edit-distance loop. [LLVM emitter](../../src/Aot/LlvmEmitter.cpp)

## Paired performance

Windows x64, MSVC 19.51, Release/LTO, logical CPU 2. Two series of 32 process pairs alternated Phase 3 and final binaries. The saved Phase 3 compiler and VM matched the published SHA-256 hashes. Both versions used identical FBC inputs and compiled their own AOT images. Edit distance used 256 × 256 cells and three timed four-call batches after warm-up. JSON used the 189,251-byte, 900-row fixture and verified checksum **1720422677** on every pass. [First series](../../build/field-opt/meson-logs/gc-equality-postbuild.json) · [Confirmation series](../../build/field-opt/meson-logs/gc-equality-pairs.json)

| Workload | Engine | Phase 3 median ms | Final median ms | Median paired latency change |
|---|---|---:|---:|---:|
| Edit distance | AOT | 0.541 | 0.475 | −12.45% |
| JSON parse | JIT | 21.955 | 21.957 | +1.14% |
| JSON stringify | JIT | 13.076 | 13.084 | −1.20% |
| JSON parse | AOT | 21.441 | 21.505 | +0.27% |
| JSON stringify | AOT | 11.709 | 11.770 | +0.26% |

The time columns are medians of the 64 process results. The percentage uses the ratio within each pair. A separate 12-round edit-distance control measured **0.4740 ms final**, **0.4736 ms for the historical scalar-only image on the same VM**, and **0.4705 ms for Phase 2**. The final mixed-workload image's entire machine-code section matched the scalar-only control byte for byte. [Control samples](../../build/field-opt/meson-logs/gc-equality-control.json)

In a further 24-round check that rotated both VM and AOT image, Phase 3 → final was **21.804 → 21.769 ms** for JSON parse and **12.029 → 11.779 ms** for stringify. Both the saved baseline and the final build ran slower on several workloads than the published Phase 3 timings. The paired runs support retention of JSON performance within measurement variation. Exact parity remains unverified. [VM/image comparison](../../build/field-opt/meson-logs/gc-json-control.json) · [Published Phase 3 timings](PHASE3.md)

## Verification

| Configuration | Result |
|---|---|
| Release, JIT/AOT/FFI | Full Meson build including `ffi-bench-lib`. 106 passed, 6 expected failures, 0 unexpected failures. [Release test log](../../build/field-opt/meson-logs/testlog.txt) |
| Debug JIT | All 14 selected GC, SSA, compiler, string, JIT and FFI tests passed. [Debug JIT log](../../build/phase1-jit-debug/meson-logs/testlog.txt) |
| Debug VM-only, FFI enabled | All 6 tests passed. [VM-only log](../../build/ffi-phase2-vm-enabled/meson-logs/testlog.txt) |
| Release `feathervm.exe` | 12 Windows and CRT import DLLs. Zero LLVM or Cranelift imports. [PE import table](../../build/field-opt/meson-logs/gc-pe-imports.txt) |

Interpreter, eager JIT and AOT each recorded zero routine collections inside the nested callback and one on outer exit. Throwing an Error also produced one deferred collection, and subsequent allocations collected normally. With a 64-object limit, 1,300 allocations completed with emergency majors inside the callback. Explicit majors reclaimed garbage below threshold and inside suppression while caller and callback locals survived. The foreign callback rejected explicit collection and preserved **1 → 1 → 2**. [Host assertions](../../tests/VmGc.cpp) · [Script fixture](../../tests/fixtures/vm-gc.fe) · [FFI fixture](../../tests/fixtures/ffi-gc.fe)
