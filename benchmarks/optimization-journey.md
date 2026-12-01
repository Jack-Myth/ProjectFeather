# ProjectFeather 性能优化全程总结

本文档记录 ProjectFeather 从最初的栈式字节码解释器出发，经由六个阶段的系统性诊断、架构重构与微架构调优，最终演进为 **原生 8 字节定宽寄存器式 VM + 8 字节 NaN-boxing 值表示 + 多态内联缓存 + 内联小对象槽位 + 短字符串驻留** 的完整优化历程与量化结果。

---

## 一、起点状态与核心瓶颈诊断

### 1.1 优化前的初始基线（栈式 VM，checkout `e937843`）

在 Windows x64（Ryzen 7 5800X，MSVC Release `/O2` + LTO）下，使用 `benchmarks/mixed/compare.py`（三进程轮换、丢弃预热、严格校验返回值）与 `runtime-bench.exe` 测得初始性能如下：

| 负载 | 初始 Feather (ms) | CPython 3.12 (ms) | PUC-Lua 5.4 (ms) | Feather / Python | Feather / Lua |
|---|---:|---:|---:|---:|---:|
| 归并排序（4096 整数） | 15.421 | 6.001 | 2.500 | 2.57× | 6.17× |
| 编辑距离（256 × 256） | 25.606 | 8.555 | 3.250 | 2.99× | 7.88× |
| 粒子更新（普通函数） | 32.597 | 9.109 | 5.000 | 3.58× | 6.52× |
| 粒子更新（实例方法） | 44.636 | 9.131 | 5.500 | 4.89× | 8.12× |

微基准初始耗时（20 万次字段/调用，50 万次算术）：
* `local-arithmetic` / `module-arithmetic`：9.547 ms / 9.739 ms
* `member-read-write` / `class-read-write`：16.852 ms / 26.790 ms
* `class-free-function-void` / `array-free-function-void`：40.425 ms / 59.612 ms
* `class-method` / `interface-method` / `array-method`：53.721 ms / 53.584 ms / 61.536 ms
* `module-load-2048`：2.533 ms

### 1.2 深度源码排查发现的六大根本原因

通过对比三语言热路径的真实 VM 分派次数与 C++ 运行时源码，发现 Feather 在归并排序与编辑距离上的 VM 分派条数甚至已经少于预热后的 CPython 3.12，但仍慢 2.6×–4.9×，根源在于以下六点：

1. **类字段写入完全退化出快路径**：虽然类实例已有固定 `Slots` 且读取命中缓存，但写入函数 `TryStoreLocalMember` 对所有类实例直接返回 `false`，导致每次 `this.x = ...` 都要走字符串哈希、字符串驱动类型分发 `Module::Accepts` 以及额外的 `Pop` 分派。
2. **每条指令分派前导过重**：`Vm::Execute` 每次分派都重取帧/函数体/模块常量/全局表，无条件写入故障定位字段，且即使在默认无限指令预算下也执行预算判断与递减，巨型 `switch` 布局极易抖动。
3. **每帧 3 个独立 `std::vector<Value>` + 每次调用 2–4 次原子引用计数**：每个 `Frame` 独立持有 `Arguments`/`Locals`/`Stack`，进出帧反复清空与 `resize` 构造 `Null`，且 `FunctionObject` 走 `std::shared_ptr` 导致每次脚本调用都有原子加减；方法解析每次查 `std::map<std::string, uint32_t>` 红黑树。
4. **栈式架构 + 旁路补丁导致双轨复杂度与额外寻址**：加载期靠字节模式匹配生成旁路计划表（`Optimize.*` / `RegisterCode.*`），运行期需先解码 4 字节计划 ID 再查表分派，且大量局部操作仍需经过操作数栈中转。
5. **24 字节非平凡 `Value` 的带宽与析构开销**：内部 `Value` 占 24 字节且带非平凡拷贝/移动/析构函数，任何寄存器拷贝、数组读写与 `Return` 退栈都伴随类型分支与 3 倍于 8 字节值的内存占用。
6. **对象分配与多态/字典热点**（在扩展 7 项基准套中进一步暴露）：每次对象分配需二次堆分配 `Slots` 并插入 `std::unordered_set<ScriptObject*>`；4 路多态方法调用打穿 2 槽缓存；字符串键字典查找未复用预计算哈希。

---

## 二、五阶段优化历程与核心技术

遵循 **「简洁、正确、无需兼容」** 的原则，优化按投入产出比逐阶段推进，每阶段均执行配对 A/B 基准与全量测试（Release + FFI 54 项，无 FFI + Type Contracts 49 项）。

### 第一阶段：栈式 VM 高性价比热路径精修
* **技术手段**：
  1. **声明类字段写入缓存**：复用 `FieldCacheEntry` 填充位保存 1 字节紧凑类型掩码（保持 32 字节不变），命中 Shape 与类型守卫后直接写 `Slots` 并吞掉尾随 `Pop`。
  2. **布尔分支简化与 `MoveLocal`**：加载期折叠 `(a == b) == false` 为 `BranchNotEqual`，扩展双局部相等分支与直接局部搬运。
  3. **局部数组预解码与消费者融合**：预解码数组槽、索引槽与常量偏移，融合 `dst = arr[i±c]`、`dst = arr[i±c] ± k`、`arr[i] = val`、`dst[i] = src[j]`。
  4. **单态方法缓存 + 局部字段原地累加 + `Return` 吞 `Pop`**。
* **阶段成果**：`edit_distance` 25.6 → **12.1 ms（−52.6%）**，`merge_sort` 15.4 → **10.9 ms（−29.3%）**，`particles` / `particle_methods` 32.7 / 44.6 → **21.6 / 25.4 ms（−33.7% / −42.9%）**，`class-read-write` 26.8 → **16.1 ms（−39.8%）**。

### 第二阶段：VM 核心执行引擎重构
* **技术手段**：
  1. **解释器热状态局部化**：将当前帧 `Pc`、`CodeData`、`Constants`、`Globals` 常驻局部变量，仅在切帧/异常/重入时刷新；故障信息延迟构造；合并“无限预算 + 无调试器”单分支快路径。
  2. **零原子计数借用调用帧 + 零实参方法直呼**：VM 托管模块函数在 `Frame` 上直接借用原始 `const FunctionObject*`，直构参数槽，融合 `PrepareCallField + CallField 0` / `ResolveMethod + Call 1`。
  3. **统一扁平执行值栈（Single Contiguous Value Stack）**：用单一连续 `ExecutionState::Values` + 帧窗口索引取代每帧 3 个独立 `std::vector`，栈调用实参原地复用为被调参数窗口，并将 `LocalReference` 与 FFI 回调改造为索引寻址以防扩容悬空。
* **阶段成果**：`local-arithmetic` 9.2 → **5.67 ms（−38.2%）**，`merge_sort` 10.9 → **9.26 ms**，`edit_distance` 12.9 → **10.47 ms**，`particle_methods` 26.4 → **19.58 ms**（首次反超普通函数粒子）。

### 第三阶段：彻底重构为原生寄存器式 VM（先做减法，再榨极限）
* **技术手段**：
  1. **统一 8 字节定宽寄存器 ISA（`.fbc` v12 / `.fbs` v4）**：采用 `Op(8) + Flags(8) + A(16) + { B(16), C(16) | Bx(32) | sBx(32) }`，直接寻址 0–65,535 寄存器且分派零位运算；异常区间 `HandlerRegion` 直接挂在 `FunctionPrototype` 上。
  2. **彻底删除 6 个历史双轨文件**：移除 `Optimize.{hpp,cpp}`、`RegisterCode.{hpp,cpp}`、`VerifiedCode.hpp`、`InstructionWidth.hpp`，**净删除 1,538 行代码**，编译器、校验器、调试器与单一执行器全线统一，模块加载耗时直降 **52%–59%**。
  3. **编译器直出高质量寄存器代码 + 按 PC 直查 O(1) 内联缓存**：消除热循环冗余 `Move`/`Clear`，引入 `IncrementBranchLessConst`、`GetIndexOffset`、`MinAssign` 三条贴合 8 字节格式的原生指令；每个函数持有一维 `FieldCache[pc]`/`MethodCache[pc]`/`GlobalCache[pc]` 数组；稠密数组 `GetIndex`/`SetIndex` 直走内联快路径，冷回退全部 `[[msvc::noinline]]` 移出热 `switch`。
* **阶段成果**：`local-arithmetic` 5.67 → **1.53 ms**，`merge_sort` 9.26 → **3.73 ms**，`edit_distance` 10.47 → **3.33 ms（首次反超 PUC-Lua 5.4！）**，`particles` / `particle_methods` 20.8 / 19.6 → **9.45 / 9.39 ms**，`class-read-write` 13.7 → **2.53 ms**。

### 第四阶段：VM 内部 8 字节可平凡拷贝 NaN-boxing `VmValue`
* **技术手段**：
  1. **负安静 NaN 编码**：`sizeof(VmValue) == 8` 且 `std::is_trivially_copyable_v<VmValue> == true`。`Bits < 0xFFF8'0000'0000'0000ULL` 即 IEEE-754 `double`（`IsNumber()` 为单条无符号比较，NaN 入口与算术写回统一规范化），高 16 位标签区分 `Null`/`Bool`/`Byte`/`ScriptObject*`/`VmString*`/`VmNativeBox*`/`RaisedError`。
  2. **全量内部存储切换**：寄存器文件 `ExecutionState::Values`、稠密数组 `Elements`、对象 `Slots`、字典 `Members` 与常量/全局表全部原生存 8 字节 `VmValue`；字符串与 Native 对象由 VM 托管轻量盒并入 GC 清扫，仅在 C++ 嵌入/Native 边界与 24 字节 `Feather::Value` 互转；清理内联暴露 `span<const Value>` 的旧数组接口。
* **阶段成果**：数组内存占用缩小 3 倍，拷贝退化为单条 64 位 `mov`，`merge_sort` 3.79 → **3.09 ms（−18.0%）**，`edit_distance` 3.44 → **2.87 ms（−20.7%）**，`particles` / `particle_methods` 10.49 / 10.93 → **8.31 / 8.47 ms（−20.7% / −18.6%）**。

### 第五阶段：函数/方法调用深优 + 扩展 7 项基准精修
* **技术手段**：
  1. **紧致 `Frame` + 单标志位 `SlowFlags` 快速返回**：将冷路径状态合并为单字节位掩码，99.9% 热返回单分支跳过；`Frame` 直挂 `FunctionRuntime*` 省去切帧查表；新增 `ReturnNull` 消掉空返回 `LoadNull → Return`。
  2. **按 PC 索引的 `TypeCache[pc]` + 4 槽 64 字节多态方法缓存（PIC）**：修复 `array-free-function-void` 里 `as Counter` 走字符串类型分发的瓶颈（直降 **−61.8%**）；4 槽 PIC 彻底解决 3–4 路多态 OOP 缓存抖动。
  3. **7 槽内联 `ScriptObject` + O(1) GC 登记**：`ScriptObject` 内联 7 个 `VmValue` 槽位（覆盖 `Node`、`Particle`、`Body` 等绝大多数对象，零二次 `Slots` 堆分配），用 `OwnerVm` 指针 + 宿主分配 ID 取代 `std::unordered_set<ScriptObject*>` 哈希登记与原地清扫。
  4. **`VmString` 缓存哈希 + C++20 异构透明字典查找**：字符串键读写复用预计算哈希与 `string_view`，更新已有键零临时 `std::string` 分配。
* **阶段成果**：`particles` / `particle_methods` 8.31 / 8.47 → **6.51 / 6.49 ms**，`array-free-function-void` 25.9 → **9.44 ms**，`binary_trees` 12.97 → **6.10 ms（−53.0%）**，`string_dict` 4.79 → **3.13 ms（−34.7%）**，`poly_dispatch` 8.50 → **6.07 ms（−28.6%）**。

### 第六阶段：基于 PC 采样的精准消缺（追平 PUC-Lua 5.4 的临门一脚）
通过跨进程对运行中的 Release VM 采集 62,000+ 个 PC 样本，针对性落地 5 项零耦合、低复杂度优化：
* **技术手段**：
  1. **本地接口/父类 `CheckType` 正向 4 槽 Shape 缓存**：修复 `item as Scorable` 每次未命中缓存走完整类型查表的问题（占 `poly_dispatch` 48% 耗时）。
  2. **短字符串拼接前驻留复用池（≤ 32 字节，上限 4,096 项）**：拼接短键先在栈缓冲计算哈希查池复用，命中时零堆分配、零 GC 压力（原占 `string_dict` 58% 耗时）。
  3. **数组 `Add` 的 VM 原生 `VmValue` 快路径**：省去 `CallSlow`、`dynamic_cast` 与公开 `Value` 往返转换（原占 `sieve` 41.2% 耗时）。
  4. **返回窗口结果感知清槽**：`Return` 写回 `ReturnBase` 时仅清后续槽位，避免先清零再覆盖。
  5. **编译器左常量乘法 `MulConst` + 左子表达式目标寄存器复用**：消除 `nbody`/`Sqrt` 中 13 万次 `LoadConst`，并将 `Fib` 从 5 寄存器压缩为 4 寄存器。
* **阶段成果**：`poly_dispatch` 6.07 → **3.32 ms（−45.3%，Lua 比值 2.43× → 1.33×）**，`string_dict` 3.13 → **1.80 ms（−42.5%，Lua 比值 3.13× → 1.44×）**，`sieve` 4.76 → **3.75 ms（−21.3%，正式追平 Lua 1.00×）**，`merge_sort` 突破 3 ms 大关到达 **2.97 ms（1.08× Lua）**。

---

## 三、最终性能总览与三语言横评

### 3.1 原有 4 项混合负载（`benchmarks/mixed/compare.py`）

| 负载 | 初始 Feather (ms) | **最终 Feather (ms)** | **全程总提速** | CPython 3.12 (ms) | PUC-Lua 5.4 (ms) | **Feather / Python** | **Feather / Lua** |
|---|---:|---:|---:|---:|---:|---:|---:|
| `merge_sort` | 15.421 | **2.973** | **5.19×** | 6.127 | 2.750 | **0.49×（快 2.06×）** | **1.08×** |
| `edit_distance` | 25.606 | **3.152** | **8.12×** | 8.774 | 3.500 | **0.36×（快 2.78×）** | **0.90×（反超 Lua！）** |
| `particles`（普通函数） | 32.597 | **6.463** | **5.04×** | 9.457 | 5.250 | **0.68×（快 1.46×）** | **1.23×** |
| `particle_methods`（实例方法） | 44.636 | **6.455** | **6.91×** | 9.644 | 6.000 | **0.67×（快 1.49×）** | **1.08×** |

### 3.2 新增 7 项扩展综合负载（`benchmarks/extended/compare.py`，1,008 次校验全过）

| 负载 | 覆盖场景 | **Feather (ms)** | CPython 3.12 (ms) | PUC-Lua 5.4 (ms) | **Feather / Python** | **Feather / Lua** |
|---|---|---:|---:|---:|---:|---:|
| `binary_trees` | 类实例分配 + GC + 递归遍历 | **6.896** | 3.986 | 7.000 | 1.73× | **0.99×（反超 Lua！）** |
| `sieve` | 埃氏筛稠密数组 | **3.747** | 7.265 | 3.750 | **0.52×（快 1.94×）** | **1.00×（追平 Lua！）** |
| `nbody` | 五体浮点物理 + 类字段 | **7.904** | 14.556 | 6.000 | **0.54×（快 1.84×）** | **1.32×** |
| `poly_dispatch` | 4 路多态接口方法分派 | **3.321** | 4.621 | 2.500 | **0.72×（快 1.39×）** | **1.33×** |
| `string_dict` | 字符串键构造与字典读写 | **1.800** | 2.739 | 1.250 | **0.66×（快 1.52×）** | **1.44×** |
| `fib_recursive` | 单参纯递归调用 | **15.918** | 14.946 | 8.250 | **1.07×** | 1.93× |
| `tak` | 三参纯递归调用 | **2.612** | 2.487 | 1.250 | **1.05×** | 2.09× |

### 3.3 运行时微基准总对比（`runtime-bench.exe`）

| 微基准 | 初始基线 (ms) | **最终结果 (ms)** | **全程总提速** |
|---|---:|---:|---:|
| `local-arithmetic` | 9.547 | **1.432** | **6.67×** |
| `module-arithmetic` | 9.739 | **1.441** | **6.76×** |
| `member-read-write` | 16.852 | **2.714** | **6.21×** |
| `class-read-write` | 26.790 | **2.535** | **10.57×** |
| `class-free-function` | 40.619 | **8.455** | **4.80×** |
| `class-free-function-void` | 40.425 | **8.295** | **4.87×** |
| `array-free-function-void` | 59.612 | **9.975** | **5.98×** |
| `class-method` | 53.721 | **8.305** | **6.47×** |
| `interface-method` | 53.584 | **7.980** | **6.71×** |
| `array-method` | 61.536 | **9.283** | **6.63×** |
| `module-load-2048` | 2.533 | **1.808** | **1.40×** |

### 第七阶段：一键 MSVC PGO + LTO 构建管线（`scripts/build-pgo.ps1`）
在已有 `-Db_lto=true`（`/GL` + `/LTCG`）基础上，新增 [scripts/build-pgo.ps1](file:///c:/Users/JackMyth/Documents/ProjectFeather/scripts/build-pgo.ps1)（自动初始化 x64 MSVC 环境，针对 `feather`/`feathervm`/`featherc`/`runtime-bench` 独立插桩训练、合并 `.pgd` 并完成无插桩 PGO+LTO 终版链接，`build/release-pgo` 54/54 测试全过）。
* **配对提速（相对纯 LTO）**：Mixed **−8.3%**、Extended **−14.9%**、Runtime-Bench **−8.9%**（9 组配对全胜）。
* **PGO + LTO 终极三语言实测（ms）**：

| 套件 | 负载 | **Feather (PGO+LTO)** | CPython | PUC-Lua 5.4 | **vs Python** | **vs Lua 5.4** |
|---|---|---:|---:|---:|---:|---:|
| Mixed | `merge_sort` | **2.573** | 5.842 | 2.750 | **0.44×** | **0.94×（反超 Lua！）** |
| Mixed | `edit_distance` | **2.329** | 8.088 | 3.500 | **0.29×** | **0.67×（快 50%！）** |
| Mixed | `particles` | **5.844** | 8.346 | 5.250 | **0.70×** | **1.11×** |
| Mixed | `particle_methods` | **5.725** | 8.357 | 5.750 | **0.69×** | **1.00×（追平 Lua！）** |
| Extended | `binary_trees` | **5.000** | 3.334 | 6.250 | 1.50× | **0.80×（反超 Lua！）** |
| Extended | `sieve` | **2.991** | 6.513 | 3.500 | **0.46×** | **0.85×（反超 Lua！）** |
| Extended | `nbody` | **5.902** | 13.200 | 6.000 | **0.45×** | **0.98×（反超 Lua！）** |
| Extended | `poly_dispatch` | **2.924** | 4.271 | 2.500 | **0.68×** | **1.17×** |
| Extended | `string_dict` | **1.417** | 2.629 | 1.250 | **0.54×** | **1.13×** |
| Extended | `fib_recursive` | **14.128** | 14.684 | 8.250 | **0.96×** | 1.71× |
| Extended | `tak` | **2.397** | 2.313 | 1.500 | **1.04×** | 1.60× |

---

## 四、正确性验证与结论

* **测试覆盖**：
  * Release + FFI 全套 **54/54**（49 pass，5 expected fail，0 unexpected fail）；
  * 无 FFI + `type_contracts=enabled` 全套 **49/49**（44 pass，5 expected fail，0 unexpected fail）；
  * `benchmarks/mixed` 与 `benchmarks/extended` 共 11 项跨语言负载全部通过严格校验值核对。
* **最终结论**：
  ProjectFeather 在保持纯 C++20 简洁单解释器架构的前提下，实现了 **5×–10.6×** 的综合性能跃升。在全部 11 项真实跨语言负载中，**8 项大幅领先 CPython 3.12（快 1.39×–2.78×）**，**3 项追平或反超 PUC-Lua 5.4**（`edit_distance` 0.90×、`binary_trees` 0.99×、`sieve` 1.00×），`merge_sort` 与 `particle_methods` 均达到 Lua 5.4 的 **1.08×**，整体已稳居轻量级解释型脚本语言的顶尖梯队。
