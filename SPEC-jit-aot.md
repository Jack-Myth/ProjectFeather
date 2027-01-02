# 原生代码生成（JIT 与 AOT）

本规范定义 ProjectFeather 在 x86-64 平台上的 AsmJit 即时编译（JIT）、LLVM 提前编译（AOT）、Runtime ABI 及帧发布/反优化契约。

---

## 1. 构建与运行模式

JIT 与 AOT 开关默认关闭，可独立启用：
- **JIT**：`-Djit=enabled`，使用内置 pinned AsmJit 子项目静态编入 `libfeather`。
- **AOT**：`-Daot=enabled`，在 `libfeather` 中启用 `.fnc` 加载与绑定（无 LLVM 依赖），并同时构建无解释器静态运行时 `libfeather_runtime`（若额外启用 `-Dbuild_vm_aot=true`，则同时构建精简执行器 `feathervm-aot`，强制 `FEATHER_ENABLE_INTERPRETER=0`、`FEATHER_ENABLE_COMPILER=0`、`FEATHER_ENABLE_JIT=0`、`FEATHER_ENABLE_DEBUGGER=0`，移除解释器分派、字节码验证器、SSA IR 管线、AsmJit 与调试器，仅加载并运行无字节码 `.fnc`）；仅当同时启用 `compiler=true` 与 `build_cli=true` 时，单独构建动态加载插件 **`feather_llvm.dll` / `libfeather_llvm.so`**（通过纯 C ABI `FeatherQueryLlvmBackend` 链接 **LLVM 23+** 的 X86 后端及本机链接器）。`featherc` 本身不链接 LLVM，运行时按相对路径动态加载 `feather_llvm`；若缺失则仅禁用 `--aot` 与 `--build-standalone`，其余字节码编译与 LSP 功能正常可用。
- **共享库分层**：默认 `default_library=shared`，拆分为 `libfeather`（核心 VM / GC / 解释器 / 对象 / FFI / `.fnc` 加载）、`feather_codegen`（字节码验证器 / SSA IR / 优化器 / AsmJit JIT，通过 `CodegenHooks` 注册进 `libfeather`）、`feather_compiler`（源码编译器与自定义语法）、`feather_debug`（`DebugTarget` 与 `DapAdapter`）以及按需动态加载的 `feather_llvm` 插件；全部 `.felib` 原生模块与 `featherdbg` 仅动态链接 `libfeather`。
- **纯 AOT 运行时构建**：`-Dinterpreter=false -Dcompiler=false -Djit=disabled -Ddebugger=false -Daot=enabled` 可将整个构建配置为无解释器运行时。

```text
# 启用 JIT 与 AOT 构建（Windows x64 Native Tools 命令行）
meson setup build/native --buildtype=release -Djit=enabled -Daot=enabled -Dllvm_prefix=C:/path/to/llvm-23-x64
meson compile -C build/native

# 运行模式
feather run [--jit=off|auto|eager] program.fe
feathervm [--jit=off|auto|eager] program.fbc
featherc --aot main.fe          # 或 featherc --aot main.fbc -o compiled.fnc（默认生成无字节码 .fnc）
featherc --aot --keep-bytecode main.fe -o main-bc.fnc  # 保留字节码与 .resume 入口供调试器/指令预算回退
feathervm main.fnc
feathervm-aot main.fnc          # 使用无解释器 libfeather_runtime 运行无字节码 .fnc
featherc --build-standalone main.fe -o app.exe   # 将入口及全部本地脚本依赖静态链接为独立单文件可执行文件
feather run main.fnc
```

- `--build-standalone` 收集入口与传递引用的本地脚本依赖（或通过 `--manifest <file>` 读取每行 `<module_id>\t<fbc_path>` 的预编译模块清单），关闭 freestanding CRT 桩（Windows 不发射重复的 `__chkstk` / `_fltused`），将所有模块的无字节码描述符打成单一 `FeatherAotHeader` 并导出 `FeatherAotQueryStaticBundle`，随后与入口静态库（默认 `libfeather_exe_main.a`，可通过 `--main-lib <lib>` 替换，例如 FeatherPack 静态 AOT stub）、无解释器 `libfeather_runtime.a` 及可选附加库（`--extra-lib <lib>`，Windows 下 `--gui` 切换至 `/subsystem:windows` + `wWinMain`）静态链接成独立单文件可执行文件；不支持 `--keep-bytecode`。
- 静态包内模块（含 `threads` 跨 VM Worker 调度）直接通过 `NativeBundle::OpenStatic` 从内存表加载与绑定，无需磁盘上的 `.fe`/`.fbc`/`.fnc`；未打入静态包的相对 `.fnc` 仍按需从磁盘动态加载，支持混合模式与插件热更新。
- 独立可执行文件启动后将全部命令行参数直接透传给脚本的 `os.Args()`（无需 `--` 分隔）。

- 启用 JIT 的 VM 默认处于 `auto` 模式：函数入口与解释器回边累计热度，达到阈值 **32** 后触发编译；`eager` 模式在首次进入函数时即编译；`off` 强制走解释器。
- 宿主可在 VM 空闲时调用 `Vm::SetJitMode` 切换模式。工作线程（`threads`）继承该模式并各自管理独立的可执行内存。
- 安装调试控制器或设置有限指令预算时，保留字节码的 `.fnc`（`--keep-bytecode`）与解释器/JIT 调用自动回退到解释器执行；无字节码 `.fnc` 会直接抛出明确错误并提示使用 `--keep-bytecode` 重编。

---

## 2. 共享 SSA 管线与 JIT 执行

AsmJit JIT 与 LLVM AOT 均从冻结且通过验证的函数出发，经由 `BuildIr` → `OptimizeIr` 降低为强类型 SSA IR：

- **验证器事实复用**：保留已封闭的类型表索引、数组元素契约、泛型接收者环境以及递归/互递归函数的不动点返回值证明；字节码加载器独立核验每条证明。
- **字段与对象布局**：固定类字段紧邻对象头，后端直接按偏移寻址；仅依赖泛型参数的偏移与存储宽度从实例布局读取。开放对象内联 4 槽，超出后转为外部字段区或字典。`.fnc` 指纹覆盖所有内联偏移、步长与布局常量，布局变更后须重新生成 `.fnc`。
- **数值与装箱语义**：数值运算严格遵守 IEEE 754 binary64；向 VM 装箱浮点值时规范化 NaN 并保留有符号零。
- **x64 寄存器分配（AsmJit）**：在完整 CFG 上求解活跃区间，GP 与 XMM 分别执行线性扫描（支持空洞复用、块边界分裂与溢出槽分配），常量置于 RIP 相对字面量池。Windows x64 预留 shadow space、插入大栈帧 guard-page 探测并注册 unwind 信息；SysV 遵循对应 ABI。
- **可执行内存与限额**：代码页使用分离的可写/可执行映射；单 VM 可执行代码预算为 **64 MiB**，单函数编译上限为 **65,536** 条字节码指令。

---

## 3. Runtime ABI（v53）

JIT 与 AOT 共用固定宽度的 C 兼容运行时跳转表 `FeatherRuntimeAbi`（当前版本 **53**，定义于 [RuntimeAbi.h](src/Codegen/RuntimeAbi.h)），并嵌入与 VM 一致的对象布局指纹。加载器拒绝 ABI 版本、表大小或布局指纹不匹配的 `.fnc`。

`FeatherNativeActivation` 携带显式原生错误/返回通道（`PendingError`、`ReturnValue`）、当前辅助调用的 64 位指令字（`EncodedInst`，供无字节码 `.fnc` 解码操作数）以及控制哨兵（`FEATHER_NATIVE_TRANSFER`、`FEATHER_NATIVE_ERROR_EXIT`、`FEATHER_NATIVE_RETURN_EXIT`、`FEATHER_NATIVE_TAIL_EXIT`）与原生尾调用蹦床 `PrepareTailCall`。

### 3.1 数组、字符串与缓冲区

- 精确 `number`（binary64）、`bool`（1 字节）、`byte`（1 字节）数组采用紧凑连续存储且无 GC 边；对全用途可见且写入类型单一的局部动态数组，SSA 也可使用紧凑存储，退出原生代码时保持动态契约。
- 原生 `ArrayAppend` 内联检查契约与容量，必要时调用 `TryGrowArray` 扩容（扩容不触发 GC；待收集或分配失败时回退至 VM 原始指令）。装箱写入内联维护老年代记忆集写屏障。
- `StringByteAt` 内联检查整数索引与字节边界；字符串相等先查身份与字节长度，再调用无分配的 `EqualStringBytes` 叶函数；字符串拼接与子串在分配前发布活跃 GC 根。
- 缓冲区读写先校验接收者、索引与字节范围；涉及已记录 FFI 指针所有权覆盖的写入回退至 VM 处理。

### 3.2 类型守卫、调用与内联缓存

- 冻结模块为每个类型表达式维护守卫记录：封闭契约在加载时绑定，开放契约按规范类型环境缓存替换结果。普通类分配缓存已解析布局，泛型类按实例化描述符缓存；导入重绑会失效相关缓存。
- **直接入口（Direct Entry）**：满足条件的同模块脚本调用跳过物理 VM 帧，直接传参（LLVM 使用 `fastcc`），支持合格的自尾调用复用激活帧；异常处理区、可变参数、`byref` 及取址局部变量仍使用物理帧。
- **调用图副作用与 GC 摘要**：冻结模块计算各函数的堆写集合与是否可能触发 GC（`MayCollect`）。不会触发 GC 的直调可省略调用方的根表发布，并允许后端复用无关的固定字段读取。
- **多态与原生方法缓存**：未解析的脚本方法调用探测 VM 的 4 项方法内联缓存并经 boxed adapter 进入目标原生入口；原生实例方法按类键缓存探测；可重放的原生函数支持直接以发布根的窗口调用。
- **非逃逸闭包**：在内联预算内，字面回调直接使用创建时的捕获操作数，仅在需要发布帧时按需物化闭包对象；逃逸闭包保持正常分配。

---

## 4. LLVM AOT（`.fnc` v19）

在 Windows x64 上使用 Release `/MD` 构建的 LLVM 23+ 时，Debug 构建若链接同一 Release LLVM 需额外传入 `-Db_vscrt=md`。`llvm-config` 仅在构建启用 AOT 的 `featherc` 时查询。

### 4.1 原生标量叶函数

原生模块可通过 `FastFunction(name, ptr, paramNames)` 或 `NativeModuleBuilder::AddFunction(..., NativeBinding::Scalar(...))` 注册不抛异常的 C++ 叶函数（最多 14 个按值 `double`/`bool` 参数并返回标量，不得重入 VM、分配对象或触发 GC）。编译器生成 `ResolveNative` + `CallScalar`，JIT 与 AOT 在守卫目标、ABI 与参数类型后直接发起平台 C 调用，未命中则回退解释器。

### 4.2 `.fnc` 镜像结构与校验

`.fnc` 导出符号 `FeatherAotQueryModule`，返回 `FeatherAotHeader`：
- 魔数 `FNC1`、格式版本 **19**、目标平台标识（Windows/Linux x64）、x86-64 psABI ISA 等级
- `AbiVersion`（**53**）、`AbiSize` 与对象布局指纹 `Layout`
- 模块表：默认无字节码元数据镜像（保留原始程序指纹、`SiteMask`、`EntryClearEnd` 与 `ExportBindings`，剥离 `Function::Code` 与 `.resume` 入口）或 `--keep-bytecode` 时的完整 `.fbc` 字节码镜像（由 `Flags & FncFlagHasBytecode` 标识）、可选非空符号段及函数表（常量索引、原始指令数、物理入口、回调入口、直调入口与 `MayCollect` 标志）

加载器在绑定任何入口前完整核对头部、布局指纹、内嵌字节码及函数表；每个 VM 独立维护常量与内联缓存。LLVM 在验证模块后以 O3 优化输出目标文件并链接为独立 `.fnc`。

---

## 5. 帧发布与反优化

JIT 与 AOT 遵循统一的去优化与异常恢复协议：
- **状态点（State）**：每个逻辑帧记录精确的字节码 PC（操作前退出恢复至未执行指令，提交后恢复至后继指令），写回寄存器值并保留取址槽位。
- **内联帧恢复**：冷退出或需要进入 VM 时，从外层到内层依次通过 `BeginDirectExit` / `RestoreInline` 重建逻辑调用帧、原始实参窗口与闭包环境，随后由 `ResumeDirect` / `ResumeAt` 交回 VM，或由 `UnwindAt` 沿既有异常表展开。
- **GC 安全点（`StepState`）**：携带精确 PC 与装箱 GC 根跨度，确保跨嵌套调用可见；纯数值 SSA 值不占用根槽。

---

## 6. 验证

```text
meson test -C build/native --print-errorlogs
node benchmarks/aot.mjs build/native
```

上述测试覆盖解释器 / JIT / AOT 语义等价、调试与指令预算回退、畸形 `.fnc` 拒绝及多模块导入；`benchmarks/aot.mjs` 用于对比同一套工作负载在解释器、AsmJit JIT 与 `.fnc` AOT 下的耗时。
