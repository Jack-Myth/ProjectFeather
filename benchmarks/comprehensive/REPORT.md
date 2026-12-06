# Feather 综合基准实测 · 2026-12-06

Windows x64，Ryzen 7 5800X，MSVC 19.51.36260，Meson Release / O3 / LTO，PGO 关闭。使用当前工作树的 `build/field-opt`，基准提交基线为 `bc5cb98`，构建中包含任务开始前已有的本地改动。本次实现只涉及基准、Meson 测量目标和 FFI 测试夹具。

## 结果

耗时单位为毫秒。每项取四轮正式样本中位数，后三列为对应 Feather 耗时除以 LuaJIT 2.1.1795877850 耗时。三项 Feather 模式依次使用 FBC 解释执行、FBC 自动 JIT、FNC 原生映像。逻辑 CPU 2 固定，轮换引擎顺序，纯脚本、原生 JSON 和 FFI 各自启动独立进程。152 个正式样本及 152 个热身样本全部核对固定校验值。[原始结果及二进制 SHA-256](../../build/field-opt/meson-logs/comprehensive-benchmarks.json)

| Workload | Checksum | Interp ms | JIT ms | AOT ms | LuaJIT ms | Interp/Lua | JIT/Lua | AOT/Lua |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| lzss_compress | 1180725244 | 50.6248 | 43.6313 | 44.3482 | 1.2371 | 40.92× | 35.27× | 35.85× |
| lzss_decompress | 1653638347 | 3.1992 | 1.1105 | 1.1076 | 0.7971 | 4.01× | 1.39× | 1.39× |
| json_parse_script | 1720422677 | 470.6414 | 501.0524 | 519.9847 | 5.8398 | 80.59× | 85.80× | 89.04× |
| json_stringify_script | 1720422677 | 191.6903 | 204.9413 | 205.2491 | 3.6022 | 53.21× | 56.89× | 56.98× |
| json_native_parse | 1720422677 | 6.8359 | 6.9322 | 7.1823 | — | — | — | — |
| json_native_stringify | 1720422677 | 6.1026 | 6.2185 | 6.7432 | — | — | — | — |
| ffi_scalar_loop | 2088960 | 35.4892 | 40.8678 | 40.4661 | 0.0739 | 480.23× | 553.01× | 547.58× |
| ffi_buffer_ptr | 4171537861 | 16.2855 | 16.5679 | 16.6461 | 15.8674 | 1.03× | 1.04× | 1.05× |
| ffi_byref_string | 48280000 | 35.5512 | 39.3572 | 38.3335 | 0.0869 | 409.10× | 452.90× | 441.12× |
| ffi_callback_loop | 62881 | 7.4368 | 7.3050 | 7.2838 | 0.3754 | 19.81× | 19.46× | 19.40× |

LZSS 将 65,536 字节压到 10,328 字节（原大小的 15.76%）。压缩项校验压缩流，解压项校验还原流，两项都逐字节检查完整往返。JSON 的 900 条记录共 189,251 字节。解析后遍历整个对象图并重新序列化，比较规范文本的每个字节。序列化项单独计时，使用预建对象图。另用 Python 标准 JSON 编码器和独立的分桶 LZSS 实现重算了三种流的长度与校验值。

## FFI 正确性

| 覆盖 | 已核对的行为 |
|---|---|
| 原有 | 混合整型及浮点 ABI、九参数调用、数值越界、间接调用类型检查、UTF-8/UTF-16、重复 byref 实参、指针持有者与偏移边界。回调另有浮点及引用参数、嵌套和持久回调、跨线程拒绝与错误读取。 |
| 热循环与切片 | 511 轮逐次检查别名 byref 调用的返回值及写回。同一个 `Ptr(2)` 对十字节缓冲区内的六字节重复加 3，最终六字节均为 253，前后各两字节均为 0。 |
| 回调分配与 GC | C 从临时指针读取参数，调用 Feather，再读同一地址。回调中分配 8,192 个数组，保留实参、活动数组，以及另一个 UTF-16 缓冲区的偏移指针。返回后的外层代码重新读取数组和指针。 |

在带计数观测的独立夹具运行中，解释器、eager JIT 和 AOT 的 GC 累计次数在回调入口、出口、外层安全点均依次为 **1 → 1 → 2**。运行时要求单层脚本执行且原生调用深度为零才能自动收集。这个用例实际覆盖了回调内产生收集压力、返回后完成收集及跨安全点的所有者存活。[GC 安全点条件](../../src/Vm/Gc.cpp#L51)

`meson test -C build/field-opt --print-errorlogs` 共 106 项，100 项通过、6 项预期失败、0 项意外失败。`ffi-source`、`ffi-bytecode`、`jit-ffi-eager`、`aot-ffi` 全部通过。[完整测试日志](../../build/field-opt/meson-logs/testlog.txt)

## 瓶颈与可衡量的优化空间

以下静态节点数来自实测 FBC 按 AOT 使用的 `PredictIrSites → BuildIr → OptimizeIr` 路径生成的 IR。对照实验另外固定 CPU 2、交错两种实现、丢弃首对，取余下五对的中位数。独立对照的存活对象和 GC 时序与整套运行不同，耗时应在同一对照内比较。[脚本 IR](../../build/field-opt/meson-logs/comprehensive-workloads-ir.txt) · [FFI IR](../../build/field-opt/meson-logs/comprehensive-ffi_workloads-ir.txt)

1. **JSON 扫描以通用原生方法读取每个字节。** `Reader.Peek` 的优化后 IR 包含 `ResolveMethod` 和 `CallDynamic`。`ByteBuffer.GetMember` 为方法创建绑定到接收者的对象，字符串转缓冲也会复制字节。在序列化的单独对照中，每个字符串只绑定一次 `Get`，JIT 从 189.94 降至 116.37 ms，AOT 从 192.70 降至 115.62 ms。解析对照只在字符串扫描循环缓存长度及绑定方法，JIT 从 309.47 降至 229.61 ms，AOT 从 324.16 降至 236.15 ms。优先验证带边界检查的字节读取和免绑定对象的直接方法调用。[缓冲方法实现](../../src/Value/ByteBuffer.cpp#L144) · [UTF-8 编码路径](../../modules/text/TextModule.cpp#L140)
2. **LZSS 哈希和匹配循环反复在浮点数、整数索引和盒装元素之间转换。** 优化后的 `Compress` 有 14 个受检索引转换、14 个边界检查和 10 个按位运算节点。JIT 和 AOT 都将这类位运算送入 `NumericBinary`，通用转换包含截断和浮点取模。将三字节哈希移到计时外、保持匹配搜索与压缩流相同，JIT 从 44.30 降至 29.13 ms，AOT 从 44.71 降至 29.92 ms。约 15 ms 是整个哈希计算与相关访问的差额。整数范围传播、直接位运算及冗余边界检查消除各自的收益仍需分别测量。[索引降低](../../src/Codegen/BuildIr.cpp#L318) · [JIT](../../src/Jit/X64/AsmJitBackend.cpp#L1053) · [AOT](../../src/Aot/LlvmEmitter.cpp#L461) · [整数语义](../../src/Vm/NumericBinary.hpp#L6)
3. **声明了静态 ABI 的标量 FFI 仍走动态调用和 libffi。** 优化后的循环可见 `FfiBind`、动态调用及结果检查。绑定命中签名缓存后，VM 仍构造并导出参数，标量路径在栈上转换参数后执行 `ffi_call`。AOT 对照中提前取得函数值仅将 65,536 次调用从 40.11 降至 37.92 ms。适合验证按签名生成的直接调用桩。每次少花 0.1 µs，这个工作负载就少 6.55 ms。批量项在同一个 DLL 中处理了 16 MiB，提供了跨边界次数较少时的对照。[绑定缓存](../../modules/ffi/Ffi.cpp#L314) · [VM 参数导出](../../src/Vm/Vm.cpp#L2430) · [标量路径](../../modules/ffi/Ffi.cpp#L214)
4. **byref 写回需要逐次建立别名映射。** 每次调用生成参数槽、地址向量和引用身份映射，回程再解析引用并写回。UTF-8 路径使用已有字符串的 `c_str()`。这个用例每次只有两个引用，固定容量的调用帧可以覆盖常见参数数目并保留别名语义。每次减少 0.5 µs 对应 20,000 次调用节省 10 ms。实际收益需把临时分配与其他编组成本分别测量。[辅助参数与写回路径](../../modules/ffi/Ffi.cpp#L228)
5. **C→Feather 回调每次经 libffi 闭包重新进入 VM。** 两个整数实参逐个转为 `Value`，加入参数向量，经 `Vm::Call` 进入脚本，返回值再次转换。回调函数自身的优化 IR 仅含三次数值运算。适合验证固定参数槽及受检查的类型化回调入口，保留线程、错误和 GC 语义。每次少花 0.1 µs 即可在 10,000 次回调上节省 1 ms。[回调入口](../../modules/ffi/Ffi.cpp#L109) · [VM 重入](../../src/Vm/Vm.cpp#L1641)

## 文件

`benchmarks/comprehensive/` 新增两份脚本负载、两份 FFI 客户端、共用的 Lua QPC 时钟、C ABI 测量库、运行器、使用说明和本报告。`benchmarks/meson.build` 增加受 FFI 开关控制的可选目标。`tests/fixtures/ffi.fe` 和 `tests/FfiFixture.cpp` 扩展了上述三个回归场景。[复现命令与计时边界](README.md)

