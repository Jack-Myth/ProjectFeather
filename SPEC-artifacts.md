# 编译产物格式

本规范定义 Feather 的三种磁盘产物：字节码模块（`.fbc`）、可选调试符号（`.fbs`）与本机模块（`.fnc`）。所有整数和 IEEE 754 binary64 均采用小端编码；字符串为 `u32` 字节长度加原始 UTF-8 字节（无终止符）。当前格式处于实验阶段，同一版本的编码具有确定性，加载器拒绝任何旧版本、不兼容或带尾随数据的输入。

---

## 字节码（`.fbc` v35）

`.fbc` 保存单个源码文件的编译结果（代码、初始化入口、命名函数索引、快捷行标记、`export` 表及类/枚举/类型元数据），不保存 VM 全局表、对象堆、调用栈或依赖图。

### 文件布局

| 字段 | 编码 | 含义 |
|---|---|---|
| magic | 8 bytes | `46 54 48 52 52 47 00 00`（`FTHRRG\0\0`） |
| format version | u16 | **35** |
| reserved | u16 | 0 |
| payload size | u32 | 后续负载的精确字节数 |
| source size | u64 | 源文件字节数（无信息时为 `UINT64_MAX`），计入 payload size |
| constant count | u32 | 常量条数，最多 65,536 |
| constants | 逐条 | 见“常量与函数记录” |
| initializer | u32 | 无参数初始化函数的常量索引 |
| named function count | u32 | 名称映射条数，最多 65,536 |
| named functions | 逐条 | UTF-8 标识符与函数常量索引，按名称字节序升序 |
| uses quick operators | u8 | 0 或 1；为 1 时需宿主提供快捷行处理函数，独立 CLI 拒绝执行 |
| export count | u32 | 显式 `export` 名称数，最多 65,536 |
| exports | 逐条 | UTF-8 标识符，按字节序升序且不重复 |

导出名称表之后依次编码以下元数据表（各表以 `u32` 数量开头）：

1. **类表**：每条记录包含类名、接口标志、原生类型标志（置位时紧跟 16 字节模块 GUID）、导入别名与类型名、依赖指纹、直接父类名、继承字段数、按本类声明顺序排列的方法列表（名称 + `override` 位）、定义模块相对路径、原始类型名、u64 定义版本指纹、u8 导入投影标志、父类型列表、字段表（含默认值、必需的 u16 契约类型索引与 u8 初值种类：0 字面量 / 1 隐式类型默认 / 2 每实例独立空数组）、基类投影索引、成员契约映射、实例/静态/未绑定方法的函数常量索引表、构造函数常量索引（缺省 `0xffffffff`）、访问限制表（仅记录 `protected=1`、`private=2`）以及可选泛型签名（供跨模块静态检查使用）。
2. **附加类路径表**：每项为别名路径、规范类名与 u64 直接依赖指纹。
3. **枚举表**：每项含名称、导入别名与导入名、依赖指纹、定义路径与定义名，以及按声明顺序排列的成员名和 `i32` 值。
4. **类型表达式表**：每项含 u8 种类、名称、u16 形参位置、u16 子项数及子项类型索引（子项先于使用者，嵌套不超过 64 层）。
5. **声明绑定表**：每项含名称、u8 种类与 u16 目标（`Def` 指向函数常量，`Var`/`Type` 指向类型索引，`Import` 目标为 0）。模块校验拒绝以未声明名称作为 `SetGlobal` 目标。
6. **引用表**（字段引用表、虚方法引用表、导入函数引用表，各最多 65,536 条）：字段和虚方法引用含 u16 类索引与成员名（字段引用另含 u32 封闭接收者类型索引，共享布局为 `0xffffffff`）；导入函数引用含别名、成员名常量、依赖模块函数常量及 u64 依赖指纹。槽号、接口映射与 CFG 在模块冻结时重新推导。

### 常量与函数记录

每条常量以 `u8` tag 开头：
- `0`：binary64 原始 64 位数值
- `1`：UTF-8 字符串
- `2`：可执行函数记录
- `3`：单字节 `u8` byte 载荷
- `4`：导入脚本方法签名槽（采用函数记录编码，指令数为 0；加载器核对依赖指纹与布局后填入目标函数）

函数记录依次包含：`parameter count`、`capture count`、`local count`、`max registers`、`default count`（各 u32）、逐个默认值、指令数、每条 8 字节的指令（`opcode:u8`、`flags:u8`、`A:u16`、`B/C:u16` 或 `Imm32`）、异常区域表（每项 16 字节：`start`、`end`、`catch PC` 各 u32，`catch local` 与保留临时寄存器数各 u16），以及形参类型名列表、声明签名与尾参可选类型索引（u32，缺省 `0xffffffff`）、返回值证明标志（u8）、返回类型名和可变尾参类型名（空串表示定参）。

默认值 tag：`0` 缺省、`1` `null`、`2` `false`、`3` `true`、`4` binary64、`5` UTF-8 字符串、`6` 单字节 `byte`（数量与形参数相等，不编码 object 默认值）。捕获值占据函数前若干局部槽位，后接普通形参。

### 关键指令格式与校验约束

| 指令 | 关键约束与语义 |
|---|---|
| `NumBin` / `NumCmp` / `NumNeg` / `ByteToNum` | 操作数须由验证器证明为 `number`（或 `byte`）；`flags` 存放运算子码。 |
| `CheckNonNull A` | 接收者须具类或接口契约，成功后细化为非空。 |
| `LoadSlot` / `StoreSlot A,B,C` | `B` 为脚本类接收者，`C` 为字段引用；位 1 表示访问前检查非空，`StoreSlot` 位 0 要求验证写入契约。 |
| `CallGlobal` / `CallDirect` / `CallVirtual` | `flags` 位 0 表示丢弃结果，位 1 表示允许尾调用帧复用（要求紧接 `Return A` 且不在异常保护区内）。 |
| `BindImport` / `ResolveImport` | 在初始化器或调用前解析导入别名与导入函数；`CallDirect` 位 3 配合 `ResolveImport` 消费头槽。 |
| `MakeClosure A,B,C` | 从寄存器 `C` 读取函数常量 `B` 指定数量的捕获值，将闭包写入 `A`。 |
| `NewArray` / `ArrayGet` / `ArraySet` / `ArrayLength` / `ArrayAppend` | 定长数组指令；验证器推导元素读取类型并检查省略写入契约的证明。 |
| `CallArrayMethod` / `CallStringMethod` / `CallBufferMethod` | 接收者在 `B`，实参从 `B+1` 连续排列，`C` 为内建方法表索引（方法表顺序属于格式的一部分），`flags` 记录实参数。 |
| `StringByteAt A,B,C` | 验证器要求 `B` 为 `string`、`C` 为 `number`/`byte`，执行时检查整数性与字节边界。 |
| `CallForeign A,B,C` | `B` 指定声明的库、符号与 ABI 签名，从 `A+1` 读取 `C` 个实参；位 0 置位时在窗口中传递并写回不别名的局部引用。 |
| `LocalRef A,B,C` | `C` 为被引用局部的写入契约类型索引（含显式 `dynamic`）。 |

### 加载校验与 CLI 缓存

- 加载器在执行前完整核对 magic、版本、保留字段、长度边界、UTF-8、常量与函数索引、重复名称、默认值，并调用 `Module::Validate()` 校验所有指令、跳转、寄存器窗口与异常区域。CLI 对单文件设置 64 MiB 上限，单函数代码上限为 1 MiB。
- `featherc input.fe -o output.fbc [--symbols output.fbs]` 仅编译输出，不执行顶层代码。`feathervm` 是不含编译器、调试协议与 `.fbs` 支持的精简字节码运行器。
- `feather run input.fe` 在同目录存在同名 `.fbc` 且修改时间不早于 `.fe`、记录的源码字节数匹配并校验通过时复用缓存，否则重新编译；确定性部署应直接运行 `.fbc`。`feather debug` 总是编译源码。

---

## 符号（`.fbs` v4）

`.fbs` 是可选的 `.fbc` 伴随文件，保存指令源码位置、函数显示名以及局部槽位名与词法生命周期。普通 `.fbc` 不含调试表，`feathervm` 不加载 `.fbs`；嵌入宿主可在构造 VM 前调用 `AttachSymbols(program, bytes)` 附加。全空独立符号文件仅占 36 字节（AOT 映像直接省略全空符号段）。

| 字段 | 编码 | 含义 |
|---|---|---|
| magic | 8 bytes | `FTHRRS\0\0` |
| format version | u16 | **4** |
| flags | u16 | 0 为逐函数记录，1 为全空符号表（函数数为 0） |
| payload size | u32 | 头部之后至文件末尾的字节数（含 CRC32） |
| bytecode size | u32 | 对应 `.fbc` 的总字节数 |
| bytecode fingerprint | u64 | 对应 `.fbc` 标准编码的 FNV-1a 64 位指纹（计算时源码大小置为 `UINT64_MAX`） |
| function count | u32 | 函数常量数，最多 65,536 |
| functions | 逐个 | 按常量索引升序：常量索引、显示名、位置表（`offset`/`line`/`column` 各 u32 + `breakable:u8`）、局部槽表（`slot`/`startPC`/`endPC` 各 u32 + 名称） |
| CRC32 | u32 | 前面所有字节的 IEEE CRC32 |

非空位置表须按 PC 顺序覆盖函数全部指令；行列从 1 开始、字节偏移从 0 开始，按 UTF-8 字节计。局部变量范围为半开区间 `[start PC, end PC)`，参数须覆盖整个函数；无局部符号的函数在调试器中回退为 `$0`、`$1` 等槽位名。加载器先核对 CRC32、版本、长度与字节码指纹，任何失败均不修改模块。

---

## 本机模块（`.fnc` v18）

`.fnc` 封装单个模块的本机代码及内嵌 `.fbc` 字节码。启用 AOT 的宿主通过 `Aot::NativeImage::Load` 读取并调用 `Bind(vm[, id])` 绑定，依赖模块仍由宿主的 import 回调解析。详细格式与 ABI 校验见 [SPEC-jit-aot.md](SPEC-jit-aot.md)。
