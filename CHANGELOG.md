# 版本记录

本文件记录发布时的版本节点。当前接口与格式见 [README](README.md)。

## 0.4.0 - 2026-12-27

从 `0.3.1` 起，ProjectFeather 完成了从早期栈式解释器到现代寄存器字节码 VM、原生 JIT/AOT 后端、面向对象与泛型类型系统、完整标准库及 LSP 工具链的全面演进。

### 语言特性与语法前端

- **面向对象与类型系统**：新增 `class`、单继承、`override`、`interface`、构造函数与 `super`、访问修饰符（`public` / `protected` / `private`）、嵌套类型、泛型类与接口（`Box<T>`、`Array<T>`）、`typedef` 类型别名、函数类型、`enum` 枚举、`is` / `as` 类型检查与转换，以及类元方法（`meta:index`、`meta:index_set`、`meta:call`）。
- **控制流与异常**：新增 `try` / `catch` / `finally` 与 `throw` 异常处理、`select` 语句与表达式（含 `out` 及枚举穷尽性检查）、带标签的 `break` / `continue`、`byref` 引用参数。
- **函数与字面量**：新增匿名函数与显式捕获闭包（`@[...](...) { ... }`）、数组字面量 `[...]`、对象字面量 `{...}` 与紧凑字节缓冲区 `ByteBuffer`。
- **可配置语法前端（`.fgrammar`）**：新增外挂式可配置词法/语法引擎（`-Dcustom_syntax=true`）与文件头指令 `// <!syntax ...>`，支持同一项目多方言混编互调，并随附 `py`、`vb`、`lua`、`lisp`、`epl`、`verse` 六套参考配置。

### 运行时、GC 与性能架构

- **寄存器字节码 VM 与值表示**：从栈式 VM 重构为 8 字节定宽寄存器字节码 VM；VM 内部切换为 64 位 NaN-boxing (`VmValue`)；引入静态字节码验证器（`Bytecode::VerifyFunction`）与强类型字节码指令（`NumBin`、`LoadSlot`、`CallDirect`、`CallVirtual` 等）。
- **Immix 分代 GC**：实现分代标记-清扫 GC，结合 Immix 风格块式新生代（`NurseryBlock`）、TLAB 快速指针碰撞分配与块内空洞复用，字符串纳入分代 GC 并支持短字符串驻留；新增 `vm.GC.RunSuppressed` / `vm.GC.Collect`。
- **共享 SSA IR 与优化**：新增 `BuildIr` / `OptimizeIr` 与标量替换（Scalar Replacement），支持跨方法内联、多态内联缓存、接口调用与泛型特化优化、零分配调用、紧凑原始数组（`number`/`bool`/`byte`）及字符串/数组快速路径（含 `Array.Join`）。
- **AsmJit JIT 与 LLVM AOT（x86-64）**：
  - 新增 `-Djit=enabled` 的 AsmJit x64 JIT 后端（支持 `--jit=off|auto|eager` 及线性扫描寄存器分配）。
  - 新增 `-Daot=enabled` 的 LLVM AOT 编译器（现已升级至 **LLVM 23+**），支持将 `.fe` / `.fbc` 编译为独立的 `.fnc` 本机模块；`libfeather` 加载绑定 `.fnc` 零 LLVM 依赖。
  - 新增标量快速原生叶函数（`FastFunction` / `RawNativeEntry`）。

### 标准库与原生扩展

- **系统与基础模块**：新增 `collections`（有序 `Map<K, V>`、`Set<T>`、`Sort` / `Reverse` / `BinarySearch`）、`json`、`os`、`process`、`text`（含二进制编解码与 `StringBuilder`）、`math`（常量、函数、`Vec2/3/4`、`Quat`、`Mat4`、`Random`）、`time` 日历与 ISO 8601、`stdio.Paths` / `ByteBufferView` 及内建反射模块 `type`。
- **并发与网络**：新增 `threads` 多 VM 工作线程与消息传递机制、`network` 非阻塞 TCP/UDP Socket 与协作式空闲回调。
- **FFI**：新增 Windows/Linux x64 `declare def ... from "lib"` 外部函数与回调互操作（`-Dffi=enabled`）。
- **图形与多媒体**：整合 `window`（SDL3）与 `render`（bgfx 渲染设备、运行时 HLSL、纹理、字体图集、glTF/Meshopt、JPEG XL `jxldec` 图像解码），完善 `audio` 模块。

### 工具链、构建与文档

- **LSP 与 VS Code 扩展**：`featherc --lsp` 提供实时诊断、动态语义高亮、补全、悬停、跨文件跳转、签名提示与内联类型提示；VS Code 扩展升级至 `0.5.0`。
- **库化与构建脚本**：完成 `libfeather` 静态/动态库与 `pkg-config` SDK 安装支持；统一构建脚本为 `scripts/build.ps1`（支持 MSVC PGO/LTO 与模块化裁剪）和 `scripts/collect-dist.ps1`。
- **兼容性边界**：当前产物格式为 `.fbc` **v35**、`.fbs` **v4**、`.fnc` **v18**，Runtime ABI 为 **v44**；升级后需重新编译旧 `.fbc` / `.fnc`。

## 0.3.1 - 2026-09-17

这是 ProjectFeather 首个同时整理解释器、精简 VM、调试前端和编辑器语言支持的完整开发版本节点。

### 运行与发布

- `feather run` 同时接受 `.fe` 和 `.fbc`；运行源码时可复用不早于源码且验证有效的同名 `.fbc`，无效或过期缓存自动回退到源码编译。
- `feathervm` 收敛为只执行单个 `.fbc` 的精简运行器，不再提供源码编译、符号文件或调试入口。
- 新增 `scripts/build-release.ps1`。Release 构建固定使用三级优化、LTO 和 `NDEBUG`，完成构建后自动运行完整测试。
- 项目与 VS Code 扩展版本统一为 `0.3.1`。

### 调试与编辑器

- `feather debug` 保留源码编译与调试信息；控制台调试器和 VS Code inline debug adapter 支持断点、执行控制、变量、表达式求值及 Error 停顿。
- VS Code 扩展新增 `.fe` 语法高亮、注释与括号配置、常用代码片段，以及关键字和当前文件声明的基础补全。
- 可安装扩展产物更新为 `feather-debug-0.3.1.vsix`。

### 兼容性边界

- 该版本的 `.fbc` 和 `.fbs` 均为 v3，但格式仍属实验接口；加载器会拒绝不兼容或损坏的产物。
- Native 模块接口要求使用兼容的 C++ 工具链与运行时，不承诺跨工具链 ABI 稳定性。
- 源码缓存以修改时间作为本地开发优化；发布与部署应显式分发并运行经过验证的 `.fbc`。
