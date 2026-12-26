# Feather、Python 和 Lua 混合负载基准

在仓库根目录运行以下命令。Python 使用执行脚本的解释器，Feather 需能加载 `stdio` 和 `time` 模块，Lua 使用标准 PUC-Lua。

```powershell
python benchmarks/mixed/compare.py --feather build/release/feather.exe --lua lua
```

## 负载内容

- **归并排序**：4096 个整数的迭代归并排序，返回按位置加权的校验和。
- **编辑距离**：两条长度为 256 的布尔序列的编辑距离。
- **粒子更新（普通函数 / 实例方法）**：256 个粒子构造、256 帧更新与边界反弹，返回位置与速度的加权校验和。

每种语言启动独立进程轮换执行，每轮丢弃预热样本，取正式样本的中位数并校验返回值。计时包含数据构造、计算和汇总，排除进程启动、脚本加载和输出。

## 内置 C++ 运行时微基准

```powershell
meson compile -C build/release runtime-bench
build/release/benchmarks/runtime-bench.exe
```

涵盖函数加载、局部与跨模块算术、类字段与实例/接口方法调用，以及过期 Native 弱引用回收。
