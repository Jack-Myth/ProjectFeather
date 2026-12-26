# 语言运行时设计规范

本文定义 ProjectFeather VM 的值表示、对象布局、Immix 分代 GC、字节码 ISA、运行时语义与 C++ 嵌入接口。源码文法见 [SPEC-syntax.md](SPEC-syntax.md)，JIT/AOT 与原生 ABI 见 [SPEC-jit-aot.md](SPEC-jit-aot.md)。

---

## 1. 设计目标与边界

- **核心定位**：小巧、可嵌入、语义确定且兼顾执行效率的脚本运行时，主要面向游戏与应用嵌入式脚本。
- **单线程 VM**：由宿主维护和驱动单个 VM 实例，VM 内部单线程执行，不内置协程或抢占式多任务（多核并发通过 `threads` 模块的多 VM 消息传递实现）。
- **C++20 嵌入接口**：内部实现与公开接口采用 C++20 面向对象风格及帕斯卡命名，暂不承诺跨工具链的 C ABI 稳定性。

---

## 2. 值表示（Value Representation）

### 2.1 基础类型

- `null`（不使用 `nil`）
- `bool`
- `byte`：无符号 8 位整数（`0..255`，载荷为 `std::uint8_t`）
- `number`：IEEE 754 `double`（不区分 int / float）
- `string`：不可变 UTF-8 字节序列，脚本层表现为值语义（按字节内容比较，无可见引用身份，长度按字节计）
- `object`：引用语义的复合类型，分为 `ScriptObject`（脚本类实例、开放对象、数组）与 `NativeObject`（函数、闭包、宿主对象、`Error`、原生容器等）

### 2.2 内部与公开表示

- **VM 内部 (`VmValue`)**：采用 **64 位 NaN-boxing** 表示，统一承载 `double`（规范化 NaN）、`null`、`bool`、`byte`、GC 管理的 `VmString*`、非拥有 `ScriptObject*` 及 `NativeObject*`。
- **公开 C++ API (`Value`)**：采用 Tagged Union，对外提供六种顶层 `ValueType`；其中 `ScriptObject*` 为 VM 堆的非拥有引用，`NativeObject` 由 `std::shared_ptr<NativeObject>` 持有。跨 GC 保留 `ScriptObject` 必须通过 `Vm::AddToRoot` 取得 `RootHandle`。
- **字符串驻留**：VM 复用了不超过 32 字节的短字符串（单字节用 256 项弱指针直查表，其余按内容查表），驻留表不延长字符串生命周期；全堆回收在释放未标记字符串前移除过期项。

---

## 3. Object 体系与布局

### 3.1 ScriptObject 与 NativeObject

- **ScriptObject**：由所属 VM 的非移动 GC 堆管理，包含脚本类实例、普通开放对象 `object()` 与脚本数组 `array()`。
  - **类实例**：按所属模块与类索引标识身份，字段区紧邻对象头一次分配，生命周期内地址不变。字段按声明顺序对齐偏移，派生类保留基类字段前缀；类型参数字段预留字宽，实例化时确定具体表示。
  - **开放对象**：支持字符串和数值键（禁止 NaN 作键）。前四个字段内联于对象头之后，增长到第五个字段时转存外部字段区指针，必要时转为字典。
  - **数组**：由内联 `ArrayStorage` 管理元素。精确的 `number` 元素连续存放 binary64，`byte` 与 `bool` 各占一字节，GC 跳过这三种紧凑存储；其余元素使用 `VmValue`。原生代码可对用途全可见且写入类型单一的局部动态数组采用同样紧凑布局，退出原生执行时仍保留动态契约。切片保留元素描述符，清空保留描述符与容量。
- **NativeObject**：由 C++ `shared_ptr` 持有，通过 `ObjectType` 区分具体种类（`Function`、`Closure`、`Error`、宿主对象等），并通过虚函数提供 `Call` / 成员读写。函数与闭包属于不可再分解的 `NativeObject`。

### 3.2 三个基础原语（调用 / 取成员 / 写成员）

- 普通对象读取缺失成员返回 Error，写入新键创建成员；类实例仅允许写入已声明字段并检查类型契约；数组仅允许覆盖已有元素。
- 实例方法自动接收隐式 `this`；类型限定的未绑定方法引用通过 `Invoke(receiver, ...)` 调用；静态方法按普通函数调用。
- `vm.RawSet`（对应 C++ `ScriptObject::SetRaw`）直接写入字段，但脚本类实例仍严格检查声明字段名与类型契约。类定义的 `meta:index` / `meta:index_set` / `meta:call` 仅在常规成员未命中或调用对象时触发，不破坏实例固定布局。
- `NativeObject::SetMember` 成功时返回写入值，失败返回新 Error；未知键的 `GetMember` 默认返回新 Error。

### 3.3 固定类布局、模块声明与泛型实例

- 模块冻结时按直接父类拓扑顺序构建 `BoundClassLayout`。派生类字段前缀须与父类逐项匹配，虚槽按声明顺序追加，`override` 校验签名、默认值与可见性后覆盖父槽，接口方法序号映射到具体类虚槽。
- VM 以内部驻留的具体 `TypeDescriptor` 为键缓存类实例布局（字段偏移、默认值、GC 扫描偏移表、实例大小与接口映射）。`Box<T>`、`Map<K, V>`、`Array<T>` 共用同一 `Apply` 节点与替换规则；同一泛型声明的各实例共享函数常量与方法代码，开放类型表达式的分配缓存随类型环境失效。
- 初始化器通过 `PublishDef` 发布模块顶层 `def` 函数常量，验证器、宿主、原生注册与调试器均拒绝通过普通全局写入覆盖 `Def` 绑定。

---

## 4. 内存管理（Immix 分代 GC）

- **分配与分代结构**：`ScriptObject` 使用非移动分代标记-清扫 GC，结合 **Immix 风格块式新生代 (`NurseryBlock`)** 进行指针碰撞快速分配，并在块内按行回收与复用空闲空洞（`YoungBlocks` / `SurvivalBlocks` / `OldBlocks` / `RecyclableBlocks` / `ActiveRecycledBlocks` / `FreeBlocks`）。超大对象及外部存储独立管理；晋升与回收过程中对象地址保持稳定。
- **年轻代与晋升**：年轻代收集（Minor GC）从根集与跨代记忆集（`RememberedHead` 单向链表）出发，只追踪并清扫年轻对象与年轻字符串（`YoungStringHeap`）。对象首次存活进入 `Survival`，第二次存活晋升为 `Old`。老对象写入年轻引用时经写屏障记入记忆集。
- **完整收集（Major GC）**：当老年代增长、老字符串/原生包装对象达到阈值，或脚本对象总数触及硬上限 `ScriptObjectLimit` 时触发完整收集，回收两代不可达对象与包装器，将存活对象全部晋升并清空记忆集。
- **安全点与约束**：
  - 分配达到软阈值时仅置位 `CollectionPending`，由 VM 在安全指令边界处理；单条指令及同步 Native 回调内部不触发 GC。
  - 宿主显式调用 `CollectGarbage()` 仅允许在 VM 空闲（无活跃运行帧与 Native 回调）时执行。
  - 触及 `ScriptObjectLimit` 且完整回收后仍无空间，或在不可安全回收的回调中超限时，抛出 `std::bad_alloc` 走宿主致命故障通道，不生成语言层 Error。
- **根集与宿主接口**：
  - 根集涵盖所有模块全局表、运行中帧的局部变量与活跃临时寄存器、原实参快照、宿主 `RootHandle`、已登记 `NativeObject` 的 GC 可见成员表。
  - 宿主使用 `AddToRoot(Value)` 获取不可复制、可移动的 `RootHandle`（析构或 `Reset()` 释放）；使用 `RegisterNativeObject(shared_ptr<NativeObject>)` 登记含 GC 可见成员的原生对象（VM 弱持有，达阈值或 Major GC 时清理过期项）。
  - `GetGcStatistics()` 返回当前脚本对象数、老对象数、记忆集大小、估算字节数、分代收集次数、累计分配/回收数及下一阈值。

---

## 5. 字节码 ISA 与验证

每条指令固定 8 字节：`opcode`（u8）、`flags`（u8）、`A`（u16）以及 `B`/`C`（各 u16）或 32 位立即数。PC 为函数内指令槽索引，单函数最多使用 65,536 个寄存器。磁盘编码见 [SPEC-artifacts.md](SPEC-artifacts.md)。

### 5.1 指令与验证器

- 公开操作码定义于 [Runtime.h](include/Feather/Runtime.h)，操作数格式与允许标志见 [Instruction.h](src/Bytecode/Instruction.h)。
- `Bytecode::VerifyFunction` 先校验编码、操作数、调用窗口与异常区域，再在 CFG 上执行类型事实不动点分析与反向活跃性分析，产出不可变的 `VerifiedFunction`（含块边界、后继、异常区域、入口类型与活跃临时槽集合）。
- 在验证器证明下，解释器与原生后端可直接执行定型算术（`NumBin`/`NumCmp`/`ByteToNum`）、固定字段读写（`LoadSlot`/`StoreSlot`）、直接/虚调用（`CallDirect`/`CallVirtual`）及紧凑数组操作，同时保留必要的非空与写屏障约束。
- 调试器与原生反优化通过 `Bytecode::StateAt` 从块入口重建任意暂停 PC 的类型与写入约束。

### 5.2 调用窗口、尾调用与异常表

- 普通调用窗口保存目标与连续实参，被调脚本函数直接借用实参区域作为寄存器起点；闭包调用按需保存原实参后填入捕获前缀。`CallGlobal` 缓存全局变量地址并保持实参求值顺序。
- 保护区外紧接 `Return` 的合格调用可标记 `Tail`；在无额外返回检查、调试器或指令预算干扰时，VM 原地复用调用帧。
- 异常表按外层优先排列，保护范围为半开区间；故障发生时从内层向外匹配 handler，清空帧内临时寄存器，并将解除抛出标志的 `Error` 写入 catch 槽。
- 每条执行指令消耗一个预算单位（宿主重入共用配额）；断点、GC 安全点与预算检查均位于指令边界。

---

## 6. 编译流水线与作用域

- 流水线：`Lexer → Parser → AST → 语义检查与字节码生成 → Bytecode::VerifyFunction`；支持通过 `.fgrammar` 替换前端（见 [SPEC-syntax-config.md](SPEC-syntax-config.md)）。
- 作用域包含三类绑定：函数局部变量/形参（按词法作用域分配固定局部槽，支持内层遮蔽）、闭包捕获槽（位于形参之前，创建时按值/引用快照写入，只读）以及模块顶层全局表（`Def`、`Var`、`Import`、`Type`）。

---

## 7. 运行时语义

### 7.1 函数调用约定

- 仅支持位置参数，固定返回单个值；支持默认字面量参数、`byref` 引用参数及可变尾参。
- 所有构建配置下均在函数入口校验实参类型（涵盖默认值、活跃 `byref` 引用与可变参数），不符时返回/抛出 Error。Meson 选项 `type_contracts` 控制额外的脚本返回值契约检查（Debug 默认开启）；显式 `as` 始终执行运行时检查。
- 实参不足时按声明默认值或 `null` 填充；调用帧保留完整实参（含超出形参数量的部分），供 `vm.GetArgumentCount()` / `vm.GetArgument(i)` 读取并纳入 GC 根扫描。
- 赋值是表达式，成功产生写入值，失败产生/抛出 Error；独立赋值语句可标记 `Discard` 丢弃成功结果，仍传播 Error。

### 7.2 错误与异常处理

- 脚本创建的 `Error` 是普通 `NativeObject`（含只读 `message`），可作为值传递和比较。`throw` 与失败的运行时操作会触发异常传播，沿调用栈展开至最近匹配的 `catch`（途径的 `finally` 按由内向外顺序执行）；未捕获的 Error 返回给嵌入调用方。
- OOM、指令预算耗尽、非法字节码及宿主 API 误用不进入语言 Error 体系，而是抛出 C++ 异常。
- VM 为首次观察到的 Error 记录源码位置（`Vm::GetErrorLocation`），并为未捕获的宿主故障记录位置（`Vm::GetFaultLocation`）。安装 `VmDebugController` 时，在安全点与 Error 结果边界同步触发回调（见 [SPEC-debugging.md](SPEC-debugging.md)）。

### 7.3 条件真值与比较/算术边界

| 值类型 | 条件真值 |
|---|---|
| `null` | `false` |
| `bool` | 自身真值 |
| `byte` | `0` 为 `false`，`1..255` 为 `true` |
| `number` | `+0`、`-0` 为 `false`；其余有限非零数、±∞ 及 `NaN` 均为 `true` |
| `string` | 字节长度为 0 时 `false`，否则 `true` |
| `object` | 恒为 `true`（包括 `Error`、`ScriptObject`、`NativeObject`） |

- `==` / `!=`：同类型标量按值比较，字符串按 UTF-8 字节内容比较，对象按引用身份比较；`byte` 与 `number` 无损提升后比较；`NaN != NaN`，`+0 == -0`。
- `<` / `<=` / `>` / `>=`：接受 `number` 或 `byte`（无损提升），任一操作数为 `NaN` 时均返回 `false`；同枚举类型成员按底层整数值比较；非数值操作数抛出 Error。
- `+` 支持数值双精度加法和字符串字节拼接（不做隐式类型转换）；`-`、`*`、`/`、一元 `-` 遵循 IEEE 754 双精度语义（除以零得 ±∞ 或 `NaN`，不抛 Error）；非法组合抛出 Error。

---

## 8. 嵌入式 API 与协作式空闲服务

### 8.1 嵌入核心接口

- `Compile(source[, resolver, hostGlobals])` 返回 `CompiledProgram`；可用 `Vm(program, maxScriptObjects, maxInstructions)` 构造主 VM，调用 `Initialize(vm)` 初始化并按 `Functions` 映射调用入口。
- 独立宿主函数通过 `Vm::RegisterNativeFunction` 绑定，原生模块与宿主类通过 `NativeModuleBuilder` / `Vm::CreateNativeObjectType` 注册。
- 多文件模块通过 `CompiledProgram::LoadInto(vm, id)`、`InitializeModule(vm, id)`、`RunModule(id, index, args)` 与 `RegisterModuleImport(vm, callback)` 接入，详见 [SPEC-modules.md](SPEC-modules.md#文件模块)。
- `Vm::SetDebugController` 安装可选调试控制器；`DeserializeProgram` / `AttachSymbols` / `Aot::NativeImage::Load` 分别加载 `.fbc`、`.fbs` 与 `.fnc`。

### 8.2 协作式空闲服务

- 宿主通过 `Vm::RegisterIdleHook(fn)` 注册有限、非阻塞的空闲回调（返回共享令牌，释放即注销，上限 1024）。
- `Vm::Idle(seconds, monotonic, wait)` 在截止时间内轮转服务（无工作时每轮最多等待 5 ms，单次最多 256 次回调，`Idle(0)` 给一次机会；嵌套 `Idle` 仅等待不递归）。`time.Sleep` / `SleepUntil` 与 `network` 异步回调均基于此机制。
- `Vm::Call(value, args)` 复用调用约定与指令预算，脚本 Error 原样返回并终止当前轮次，C++ 异常经 `IdleCallbackFault` 传播。

### 8.3 `byte` 与 `ByteBuffer` 存储边界

- C++ `Value::Byte(double)` 遇越界或非整数抛出 `std::invalid_argument`；`AsByte()` 仅接受 `byte`，`AsNumber()` 无损读取 `byte`，`IsNumeric()` 接受两类数值。
- `ByteBuffer` 为定长可写字节存储，地址固定。`Set`、`Fill`、`CopyFrom` 在写前校验区间并清除与目标字节重叠的 FFI 指针所有权记录；需保留指针所有者时应使用 `stdio.IO.ByteBufferView.SetPointer`。
