# 综合工作负载

在 Windows x64 的 Visual Studio 开发者命令行中，从仓库根目录运行。构建目录需启用 FFI、JIT、AOT 和标准模块。

```powershell
meson compile -C build/field-opt
meson compile -C build/field-opt ffi-bench-lib
meson test -C build/field-opt --print-errorlogs
python benchmarks/comprehensive/compare.py
```

运行器接受 `--build`、`--luajit`、`--puc-lua`、`--output`、`--cpu` 和 `--rounds`。默认使用 `.work/perf-dec06-luajit/src/luajit.exe`、逻辑 CPU 2 和四轮轮换顺序。它先将两份 Feather 脚本编译为 FBC，再从同一 FBC 生成 FNC。每次采样均从构建树的 `benchmarks` 目录启动，两个 FFI 客户端加载同一个 DLL。

| 工作负载 | 单次计时的工作 |
|---|---|
| `lzss_compress` / `lzss_decompress` | 压缩 65,536 字节的结构化日志，或解压预生成的 10,328 字节流。4 KiB 滑窗、4,096 个哈希桶，每次最多探查 32 个候选，匹配长度 3–18。每八个 token 共用一个标志字节。 |
| `json_parse_script` / `json_stringify_script` | 递归下降解析 900 条记录、189,251 字节的紧凑 JSON，或序列化预先解析的图。两份脚本都用有序成员链保存对象，用数组保存序列。Lua 用独立哨兵保存显式 null。 |
| `json_native_parse` / `json_native_stringify` | Feather 的 C++ JSON 模块读取同一份文本，或序列化预建的原生模块解析结果。 |
| `ffi_scalar_loop` | 65,536 次混合 double、int32、float 和 uint32 参数的 C 调用。 |
| `ffi_buffer_ptr` | 获取一次指针，对同一个 64 KiB 缓冲区原地变换 256 次，共 16 MiB。每轮散列作为下轮的种子。 |
| `ffi_byref_string` | 20,000 次 UTF-8 字符串调用，轮换 ASCII 和多字节标签，校验返回值累计、uint32 计数和 double 总额。 |
| `ffi_callback_loop` | 一次 C 调用连续回调脚本 10,000 次，每次结果传给下一次。 |

纯脚本、原生 JSON（传入 `-- native`）和 FFI 分别使用独立进程，避免原生模块的对象图影响纯脚本采样。每个引擎每轮重新启动，先热身一遍再计时一遍。两遍都验证，汇总取四个正式样本的中位数。Feather 用 `time.Monotonic()`，LuaJIT 用 Windows QPC。PUC-Lua 5.4 通过 `--puc-lua` 指定，默认使用工作区的 5.4.8。它用 CRT 毫秒时钟累计至少 150 ms，报告单次运算的平均耗时。生成输入、准备序列化对象图、分配 FFI 缓冲和构建回调均在计时外。解析产生对象的开销、序列化生成文本的开销以及执行期间的自动 GC 计入耗时。

两个 LZSS 项都逐字节核对还原内容。解析结果重新序列化，所有 JSON 输出均与原文完整比较，覆盖键顺序、长度、值类型、转义和嵌套结构。固定校验值使用明确的字节顺序，字节散列从 1 开始，每步执行 `(h * 131 + byte) % 2147483647`。任一样本名称、校验值、输入规模或耗时不符合预期，运行器报错退出。

每次成功运行后，原始样本和二进制 SHA-256 写入 `build/field-opt/meson-logs/comprehensive-benchmarks.json`。本次测量及诊断见 [实测报告](REPORT.md)。 [Phase 1 优化与复测](PHASE1.md)。 [Phase 2 FFI 优化、复测与回归结果](PHASE2.md)。
