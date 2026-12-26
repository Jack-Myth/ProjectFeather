# 综合工作负载基准

在 Windows x64 的 Visual Studio 开发者命令行中，从仓库根目录运行。目标构建目录需启用 FFI、JIT、AOT 和标准模块。

```powershell
meson compile -C build/release
meson compile -C build/release ffi-bench-lib
python benchmarks/comprehensive/compare.py --build build/release
```

运行器支持 `--build`、`--luajit`、`--puc-lua`、`--output`、`--cpu` 和 `--rounds` 等参数。它会先将两份 Feather 脚本编译为 `.fbc`，再从同一 `.fbc` 生成 `.fnc`；每次采样均从构建树的 `benchmarks` 目录启动，两个 FFI 客户端加载同一个 DLL。

| 工作负载 | 单次计时的工作 |
|---|---|
| `lzss_compress` / `lzss_decompress` | 压缩 65,536 字节结构化日志，或解压预生成的 10,328 字节流（4 KiB 滑窗、4,096 哈希桶，匹配长度 3–18）。 |
| `json_parse_script` / `json_stringify_script` | 纯脚本递归下降解析 900 条记录（189,251 字节）的紧凑 JSON，或序列化预解析的对象图。 |
| `json_native_parse` / `json_native_stringify` | 使用 Feather 的 C++ `json` 原生模块解析同一文本，或序列化原生解析结果。 |
| `ffi_scalar_loop` | 65,536 次混合 double、int32、float 和 uint32 参数的 C 调用。 |
| `ffi_buffer_ptr` | 获取一次缓冲区指针，对同一 64 KiB 缓冲区原地变换 256 次（共 16 MiB）。 |
| `ffi_byref_string` | 20,000 次 UTF-8 字符串调用，轮换 ASCII 与多字节标签并校验写回结果。 |
| `ffi_callback_loop` | 一次 C 调用连续回调脚本 10,000 次，每次结果传给下一次。 |

纯脚本、原生 JSON（`-- native`）和 FFI 分别使用独立进程。每个引擎每轮重启进程，先预热一遍再计时一遍并校验结果，汇总取中位数。输入生成、对象图准备、FFI 缓冲区分配与回调构建均在计时区外；解析分配、序列化输出与执行期自动 GC 计入耗时。
