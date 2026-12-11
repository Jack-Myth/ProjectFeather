# Are We Fast Yet · Feather 移植

14 项负载按上游提交 `d3faaf2f9a003c522d900f14acde245afc99c4f7` 移植。每个同名 `.fe` 文件包含算法及其结果校验。JS、Lua、Python 使用该提交的官方实现和 harness。首秀使用下表的负载，跨引擎共用同一行参数。指定构建的 MSVC 链接命令含 `/LTCG` 和 `/USEPROFILE`。[上游源码](https://github.com/smarr/are-we-fast-yet/tree/d3faaf2f9a003c522d900f14acde245afc99c4f7/benchmarks) · [首秀报告](SHOWDOWN.md)

## 复现

在 Windows 仓库根目录运行。首次获取上游时执行下面的 Git 命令。本机已有指定提交时直接运行 Python 命令即可。

```powershell
$scratch = 'C:\Users\JackMyth\.gemini\antigravity\brain\72dc968a-adaf-419f-a1f9-8902b20e7d9f\scratch'
$awfy = Join-Path $scratch 'awfy-upstream'
git -c http.sslBackend=openssl clone --depth 1 https://github.com/smarr/are-we-fast-yet.git $awfy
git -C $awfy -c http.sslBackend=openssl fetch --depth 1 origin d3faaf2f9a003c522d900f14acde245afc99c4f7
git -C $awfy checkout --detach d3faaf2f9a003c522d900f14acde245afc99c4f7

python benchmarks/awfy/compare.py --upstream $awfy --build build/aot-pgo-final --rounds 3 --output (Join-Path $scratch 'awfy-showdown.json')
```

默认使用 PATH 中的 Node、运行驱动的 CPython 和 `.work/perf-dec06-luajit/src/luajit.exe`。可用 `--node`、`--python`、`--luajit` 指定可执行文件。局部复测可追加 `--benchmarks CD Richards --engines F-Interp F-JIT F-AOT`，并为 `--output` 指定新的文件名。

## 负载和官方校验

“重复”表示在一次计时内执行、校验这么多遍。尺寸型负载在一次计时内执行完整的一次算法。

| 基准 | 一次计时的输入 | 通过条件 |
|---|---|---|
| Bounce | 400 次重复，每次 100 球 × 50 步 | 碰壁 1331 次 |
| List | 256 次重复，链长 15、10、6 | 长度与元素和之和为 65，Tak 调用 2809 次 |
| Mandelbrot | 370 × 370，最多迭代 50 次 | 压成字节后累加为 1785368 |
| NBody | 5 天体，250000 步，步长 0.01 | 能量严格等于 −0.1690859889909308 |
| Permute | 320 次重复，每次递归排列 6 元素 | 调用 8660 次 |
| Queens | 200 次重复，每次解十遍八皇后 | 十遍均成功 |
| Sieve | 200 次重复，每次筛到 5000 | 669 个素数 |
| Storage | 64 次重复，每次建深度 7 的四叉树 | 5461 次建树调用 |
| Towers | 96 次重复，每次移动 13 层 | 移动 8191 次 |
| CD | 10 架飞机 × 200 帧 | 检出 390 次碰撞 |
| DeltaBlue | 链长 500，投影规模 500 | 100 次链传播逐值相等，正逆投影得 1170 和 5，修改比例与偏移后的逐项断言均通过 |
| Havlak | 1 次 dummy loop，保留 50 次重复找环和 10 × 10 × 5 构图参数 | 1605 个环，5213 个基本块 |
| Json | 20 次重复，每次解析 25820 字节的完整 RAP 消息 | 根和 head 为对象，operations 为含 156 项的数组 |
| Richards | 6 次重复，每次启动完整调度器 | 入队 23246 次，挂起 9297 次 |

另已逐项对齐 Mandelbrot、NBody、CD、Havlak 的全部 27 组参数与期望值，并核对 NBody 全部 35 个天体初值的 binary64 表示。Json 的输入与上游 JS 字符串逐字节相同，SHA-256 为 `8f84f5fdc609a6d7179089249212a39588030852719d951db2d178820b70a7d8`。

## 计时与移植细节

- 驱动先设置并核对 Windows 进程亲和掩码 `0x4`（从零编号的逻辑 CPU 2），再串行启动子进程。Node 使用 `--single-threaded`，Jitless 另加 `--jitless`。驱动调用已有 Feather 二进制，不触发引擎构建。
- 每个“引擎 × 基准”启动一个进程。默认在进程内运行 1 次预热和 3 次正式样本，引擎启动顺序随基准轮换。计时涵盖算法和官方验证，编译、进程启动与打印在计时区外。Lua 使用 Windows QPC，其余语言使用 Feather Monotonic、Node hrtime 或 Python perf_counter_ns。
- F-Interp 和 F-JIT 共用同一 FBC，分别使用 `--jit=off`、`--jit=auto`。F-AOT 从该 FBC 生成 FNC。JSON 保存样本、中位数、参数、输入源码与 Feather 二进制的哈希及错误。胜负按各项中位数比较，GeoMean 按基准等权，计算“对手耗时 ÷ F-AOT 耗时”的几何平均。
- 此构建拒绝 `Array<T>` 和函数类型字段的隐式空默认值，也要求字段初值为字面量。字段适配集中在 `LiteralField` 的一个受保护 `dynamic` 槽内，每个读写入口都显式声明类型并在读取时执行类型检查。元素类型已知的字段使用具体返回类型（例如 `Array<number>`），SOM Vector 仍使用 `Array<T>`。泛型集合方法直接接收闭包会触发 `expected argument 2 of type (dynamic)->void`，因此回调通过带签名的 `Field<(T)->void>` 等类型传递。所有适配成本计入对应算法。
- SOM Vector 保留前后游标、容量翻倍和复制，集合保留线性身份查找，字典保留分桶链和扩容分裂。CD 使用红黑树，Json 使用逐字符的脚本解析器。Storage 的节点和叶均为脚本数组，其递归数组或空槽用 `Array<dynamic>` 表示。

移植保留各文件的原作者声明。许可和作者名录见 [LICENSE.md](LICENSE.md) 与 [AUTHORS.md](AUTHORS.md)。
