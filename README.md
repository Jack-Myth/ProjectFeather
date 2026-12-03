# ProjectFeather

ProjectFeather 是用 C++20 实现的轻量嵌入式脚本语言。它提供源码编译器、寄存器字节码 VM、单 VM 多文件模块、自动 GC、Native 模块和可选调试器。当前版本为 **0.3.1**，发布记录见 [CHANGELOG](CHANGELOG.md)。公开 C++ 接口与编译产物格式仍处于实验阶段。

## 构建

在 Windows 上，从 Visual Studio 的 **x64 Native Tools Command Prompt** 运行以下命令。构建使用 Meson 和 Ninja，默认启用的 SDL3/bgfx 渲染模块还需要 Git、CMake 和平台图形 SDK。

```text
meson setup build/debug
meson compile -C build/debug
meson test -C build/debug --print-errorlogs
```

配置时可用 `-Dffi=disabled`、`-Drender2d=disabled`、`-Dnetwork=false` 或 `-Ddebugger=false` 裁剪对应功能。

### JIT 和 AOT（Windows x64）

JIT 和 AOT 默认关闭，可分别通过 `-Djit=enabled` 和 `-Daot=enabled` 启用。JIT 使用 AsmJit。AOT 使用 LLVM 21 的 X86 后端和 LLD，`llvm_prefix` 指向 LLVM 安装目录。使用 Release、`/MD` 的 LLVM 时，可在 x64 Native Tools 命令行运行以下命令。

```text
meson setup build/native --buildtype=release -Djit=enabled -Daot=enabled -Dllvm_prefix=C:/path/to/llvm-21-x64
meson compile -C build/native
build\native\feather run --jit=auto main.fe
build\native\featherc --aot main.fe
build\native\feathervm main.fnc
build\native\feather run main.fnc
build\native\featherc --aot --exe main.fe -o app.exe
```

启用 AOT 时，构建会把所需 LLVM 组件和 Feather AOT 编译器链接进一个 `feather-aot.dll`。把它放在 `featherc.exe` 旁边即可启用 `--aot`。省略该 DLL 时，`featherc` 仍能生成 `.fbc` 和调试符号；显式调用 `--aot` 会报告后端不可用。生成本机产物还需要可用的链接器。

`featherc --aot` 接受 `.fe` 和 `.fbc`，默认生成同名 `.fnc`。每个 `.fnc` 都是可执行本机代码，内含该模块的字节码和函数入口，只加载可信产物。多个独立模块可分别编译后按原有目录结构存放。调试器和有限指令预算使用内嵌字节码。JIT 模式 `off`、`auto`、`eager` 控制即时编译。

`--exe`（别名 `--standalone`）递归收集静态导入，也接受额外脚本参数。生成的控制台程序包含脚本、VM 和 `stdio`，可单独复制到目标机器。可选 Native 模块按需随程序分发。构建独立程序时，`featherc` 使用同目录下的 `libfeather-standalone.a`，并需要 MSVC 工具链及 Windows SDK。生成的程序使用构建配置对应的 MSVC/UCRT 运行库。格式和执行机制见 [SPEC-jit-aot.md](SPEC-jit-aot.md)。

在 Windows PowerShell 中，统一入口 `scripts/build.ps1` 默认构建完整的 x64 Release，启用 PGO、LTO、JIT、AOT 和所有项目模块，并运行测试。脚本会初始化 MSVC x64 工具环境。首次配置时，如果 LLVM 21 的 `llvm-config` 不在 PATH 上，请用 `-D 'llvm_prefix=C:/SDK/LLVM 21'` 指定 SDK，Meson 会在该构建目录中记住路径。

| PowerShell 命令 | 构建配置 | 默认目录 |
| --- | --- | --- |
| `.\scripts\build.ps1` | Release，PGO 训练及优化链接 | `build/release/` |
| `.\scripts\build.ps1 -NoPgo` | Release，跳过 PGO，保留 LTO | `build/release/` |
| `.\scripts\build.ps1 -Debug` | Debug，带符号和断言，关闭 PGO 和 LTO | `build/debug/` |

`-Help` 列出全部开关。`-ProjectOnly` 跳过测试目标及测试执行，PGO 仍构建训练所需的 `runtime-bench`。`-SkipTests` 仅跳过测试执行。`-Jobs N` 限制构建和测试并行度。用 `-MesonOption`（简写 `-D`）传入一组 `key=value`，或用 `-BuildDirectory` 指定单独的构建目录。

```powershell
.\scripts\build.ps1 -Help
.\scripts\build.ps1 -ProjectOnly -D 'llvm_prefix=C:/SDK/LLVM 21'
.\scripts\build.ps1 -Debug -D 'aot=disabled','render2d=disabled'
```

运行 `.\scripts\collect-dist.ps1` 会把已有的 `build/release/`、`build/debug/` 分别收集到 `dist/release/`、`dist/debug/`。两种 Release 共用同一个发行目录。收集器通过 Meson 配置识别构建类型，拒绝打包 PGO 插桩阶段的产物，并为每份包生成 SHA-256 清单。

单独指定 `-OutputDirectory` 可更换发行包的父目录。单独指定 `-BuildDirectory` 可仅收集一个构建。同时指定两者时，发行包直接写入指定的输出目录。重新收集会替换对应的旧包。应用脚本、图片、字体及目标机器所需的 MSVC/UCRT 运行库需自行准备。

## 性能基准

在 Release 构建目录运行以下命令。基准单独构建，普通功能测试不计时。

```text
meson test -C build/release --benchmark --verbose runtime
```

每组预热一次，再采样七次。输出为 CSV，单位毫秒，包含中位数和单次最大值。比较两个版本时，在同一机器上使用相同的构建参数和基准源码。普通算术与跨模块算术各执行同一个 50 万次循环，后者从入口脚本调用已加载模块。成员用例执行 20 万次属性读写。GC 用例先创建 32,768 个已过期的 Native 弱引用，再单独计时一次回收。各项均校验执行结果，编译、加载、预热和 GC 样本准备耗时排除在计时之外。

## 运行脚本

把以下内容保存为 UTF-8 的 `hello.fe`。

```feather
import stdio;

def main() {
    stdio.Console.PrintLine("Hello, Feather!");
}
```

```text
build\debug\feather.exe run hello.fe
build\debug\featherc.exe hello.fe -o hello.fbc --symbols hello.fbs
build\debug\feathervm.exe hello.fbc
```

`feather run` 支持源码与字节码，`featherc` 逐文件编译，`feathervm` 是只执行字节码的精简运行器。运行器先执行顶层初始化，再调用可选的无参数 `main()`。返回值不会自动打印。用法错误退出码为 2，读取、编译或运行失败退出码为 1。

源码模式会复用不早于源码、记录的源码字节数匹配且验证通过的同名 `.fbc`。发布时可显式运行 `.fbc`，并按原目录关系携带各依赖模块的编译产物。`featherc` 输出带源码大小的 `.fbc` v6，运行器仅接受 v6；符号格式为 `.fbs` v3。

## 调试

在两个终端分别启动解释器和控制台调试器。连接后可先设断点，再在控制台输入 `run`。

```text
build\debug\feather.exe debug --listen 127.0.0.1:4711 --wait-debugger hello.fe
build\debug\feather-debugger.exe --connect 127.0.0.1:4711
```

也可用 [VS Code 扩展](editors/vscode-feather/README.md) 启动或附加调试。调试连接没有鉴权或加密，开发时使用本机回环地址。

## 嵌入 C++ 应用

公开接口在 `include/Feather/`，Meson 构建静态 `feather-runtime`。宿主用 `Compile(source)` 取得程序，以 `Vm(compiled.Program)` 构造 VM，在初始化前注册宿主函数或导入解析器，然后调用 `compiled.Initialize(vm)` 和 `vm.Run(...)`。宿主跨 GC 持有脚本对象时用 `RootHandle`。端到端示例见 [Embed.cpp](tests/Embed.cpp) 和 [Import.cpp](tests/Import.cpp)。

## 参考

| 文档 | 内容 |
|---|---|
| [源码语法](SPEC-syntax.md) | 文法、快捷行、数组、`@{ ... }` 匿名函数 |
| [模块与标准库](SPEC-modules.md) | 文件与 Native 导入、VM 模块路径、stdio、time、text、network、render2d |
| [运行时](SPEC-runtime-design.md) | 值、对象、GC、指令、错误与嵌入 API |
| [编译产物](SPEC-artifacts.md) | `.fbc`、`.fbs` 格式和校验 |
| [调试](SPEC-debugging.md) | Feather 调试协议、控制台、TCP 和 DAP |
