# Are We Fast Yet · Feather 移植

14 项负载按上游提交 `d3faaf2f9a003c522d900f14acde245afc99c4f7` 移植。每个同名 `.fe` 文件包含算法及其结果校验；JS、Lua、Python 使用该提交的官方实现和 harness。[上游源码](https://github.com/smarr/are-we-fast-yet/tree/d3faaf2f9a003c522d900f14acde245afc99c4f7/benchmarks)

## 复现

在 Windows 仓库根目录运行。首次获取上游时克隆并检出对应提交，再调用 `compare.py`：

```powershell
$awfy = 'path/to/awfy-upstream'
git clone --depth 1 https://github.com/smarr/are-we-fast-yet.git $awfy
git -C $awfy fetch --depth 1 origin d3faaf2f9a003c522d900f14acde245afc99c4f7
git -C $awfy checkout --detach d3faaf2f9a003c522d900f14acde245afc99c4f7

python benchmarks/awfy/compare.py --upstream $awfy --build build/release --rounds 3 --output awfy-results.json
```

可通过 `--node`、`--python`、`--luajit` 指定各引擎可执行文件。局部复测可追加 `--benchmarks CD Richards --engines F-Interp F-JIT F-AOT`。

## 负载和官方校验

“重复”表示在一次计时内执行并校验这么多遍；尺寸型负载在一次计时内执行完整的一次算法。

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
| Havlak | 1 次 dummy loop，50 次找环，10 × 10 × 5 构图 | 1605 个环，5213 个基本块 |
| Json | 20 次重复，每次解析 25820 字节 RAP 消息 | 根和 head 为对象，operations 含 156 项 |
| Richards | 6 次重复，每次启动完整调度器 | 入队 23246 次，挂起 9297 次 |

## 计时与移植细节

- 驱动先设置 Windows 进程亲和掩码 `0x4`（逻辑 CPU 2）再串行启动子进程。Node 使用 `--single-threaded`，Jitless 另加 `--jitless`。
- 每个“引擎 × 基准”启动独立进程，默认 1 次预热 + 3 次正式样本，引擎顺序随基准轮换。计时涵盖算法和官方校验，排除编译、进程启动与打印。
- F-Interp 和 F-JIT 共用同一 `.fbc`（分别使用 `--jit=off`、`--jit=auto`），F-AOT 从该 `.fbc` 生成 `.fnc`。

移植保留各文件的原作者声明。许可和作者名录见 [LICENSE.md](LICENSE.md) 与 [AUTHORS.md](AUTHORS.md)。
