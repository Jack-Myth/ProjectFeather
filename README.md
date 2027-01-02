# ProjectFeather

ProjectFeather 是用 C++20 实现的轻量嵌入式脚本语言。它提供源码编译器（含可选 `.fgrammar` 可配置语法前端）、寄存器字节码 VM、Immix 分代 GC、单 VM 多文件模块、Native 模块、可选调试器与 LSP 语言服务，以及面向 x86-64 的 AsmJit JIT 与 LLVM AOT 后端。当前版本为 **0.4.0**，历史发布记录见 [CHANGELOG](CHANGELOG.md)。公开 C++ 接口与编译产物格式仍处于实验阶段。

## 构建

在 Windows 上，从 Visual Studio 的 **x64 Native Tools Command Prompt** 运行以下命令。构建使用 Meson 和 Ninja，默认启用的 SDL3/bgfx 渲染模块还需要 Git、CMake 和平台图形 SDK。

```text
meson setup build/debug
meson compile -C build/debug
meson test -C build/debug --print-errorlogs
```

`build_modules` 默认为 `true`。设为 `false` 会跳过所有随附 Native 和脚本模块、依赖它们的测试，以及 SDL3、bgfx、Opus 等依赖。FFI、JIT 和 AOT 是独立的运行时选项。

### JIT 和 AOT（x86-64）

JIT 和 AOT 默认关闭，可分别通过 `-Djit=enabled` 和 `-Daot=enabled` 启用。JIT 使用 AsmJit；生成 AOT 产物需要 **LLVM 23+** 的 X86 后端和本机链接器，`llvm_prefix` 指向 LLVM 安装目录。在 Windows x64 Native Tools 命令行下使用 Release `/MD` 构建的 LLVM 时：

```text
meson setup build/native --buildtype=release -Djit=enabled -Daot=enabled -Dllvm_prefix=C:/path/to/llvm-23-x64
meson compile -C build/native
build\native\feather run --jit=auto main.fe
build\native\featherc --aot main.fe
build\native\feathervm main.fnc
build\native\feathervm-aot main.fnc
build\native\featherc --build-standalone main.fe -o app.exe
build\native\feather run main.fnc
```

项目默认按职责拆分为多层共享库：`libfeather`（核心 VM、GC、解释器、对象、FFI 与 `.fnc` 加载绑定）、`feather_codegen`（字节码验证器、SSA IR、优化器与 AsmJit JIT）、`feather_compiler`（源码编译器与自定义语法）、`feather_debug`（调试器与 DAP）以及独立的 LLVM AOT 插件 **`feather_llvm.dll` / `libfeather_llvm.so`**。`featherc` 运行时按相对路径动态加载 `feather_llvm`（缺失时仅禁用 `--aot` / `--build-standalone`，其余编译与 LSP 功能不受影响）；`libfeather` 及全部 `.felib` 原生模块均无 LLVM 依赖。启用 AOT 时同时构建无解释器静态运行时 `libfeather_runtime.a`；如需单独构建纯 AOT 执行器 `feathervm-aot`，可额外传入 `-Dbuild_vm_aot=true`（默认关闭）。

`featherc --aot` 接受 `.fe` 和 `.fbc`，默认生成剥离字节码的同名 `.fnc`（零解释器回退，应仅加载可信产物）；多模块可分别编译后按原目录结构存放，支持热更新。若需要调试器或有限指令预算回退，可传入 `--keep-bytecode` 保留内嵌字节码。`featherc --build-standalone` 可将入口及所有本地脚本依赖静态链接进单个无解释器可执行文件（未打入静态包的相对 `.fnc` 仍可按需从磁盘动态加载）。JIT 模式 `off`、`auto`、`eager` 控制即时编译时机，详见 [JIT 与 AOT 规范](SPEC-jit-aot.md)。

### PowerShell 统一构建与打包脚本

在 Windows PowerShell 中，`scripts/build.ps1` 默认初始化 MSVC x64 环境，构建完整的 x64 Release（启用 PGO、LTO、JIT、AOT 及全部模块）并运行测试。首次配置时，如果 LLVM 23 的 `llvm-config` 不在 `PATH` 上，可通过 `-D 'llvm_prefix=C:/SDK/LLVM'` 指定，Meson 会在该构建目录中记住路径。

| PowerShell 命令 | 构建配置 | 默认目录 |
| --- | --- | --- |
| `.\scripts\build.ps1` | Release，PGO 训练及优化链接 | `build/release/` |
| `.\scripts\build.ps1 -NoPgo` | Release，跳过 PGO，保留 LTO | `build/release/` |
| `.\scripts\build.ps1 -Debug -Library shared` | Debug，带符号和断言，关闭 PGO 和 LTO | `build/debug/` |

常用开关包括 `-Help`、`-ProjectOnly`、`-SkipTests`、`-Jobs N`、`-D key=value`、`-BuildDirectory`、`-Library static|shared|both`、`-LibraryOnly`、`-WithoutCompiler`、`-WithoutDebugger`、`-WithoutModules` 和 `-InstallPrefix PATH`。

```powershell
.\scripts\build.ps1 -Help
.\scripts\build.ps1 -ProjectOnly -D 'llvm_prefix=C:/SDK/LLVM'
.\scripts\build.ps1 -Debug -WithoutModules -BuildDirectory build/core
.\scripts\build.ps1 -LibraryOnly -Library both -WithoutCompiler -WithoutDebugger -BuildDirectory build/vm -InstallPrefix C:/SDK/FeatherVM
```

运行 `.\scripts\collect-dist.ps1` 会将 `build/release/`、`build/debug/` 分别收集到 `dist/release/`、`dist/debug/` 并生成 SHA-256 清单（拒绝打包 PGO 插桩阶段产物）。可用 `-BuildDirectory` 和 `-OutputDirectory` 指定单个构建与输出路径。

## 运行脚本

将以下内容保存为 UTF-8 编码的 `hello.fe`：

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

- `feather run` 支持 `.fe`、`.fbc` 与 `.fnc`；源码模式会复用不早于源码、记录字节数匹配且验证通过的同名 `.fbc` 缓存。
- `featherc` 逐文件编译源码（支持 `--aot`、`--keep-bytecode`、`--build-standalone`、`--symbols`、`--syntax` 与 `--lsp`）。
- `feathervm` 是运行预编译 `.fbc` / `.fnc` 模块的精简运行器；开启 `-Dbuild_vm_aot=true` 时还会额外构建基于无解释器 `libfeather_runtime` 的纯 AOT 运行器 `feathervm-aot`。

运行器先执行顶层初始化，再调用可选的无参数 `main()`（返回值不自动打印）。脚本可通过 `os.Args()` 读取参数（例如 `feather run main.fe -- arg1`），通过 `os.SetExitCode(code)` 设置退出码。用法错误退出码为 2，读取、编译或运行失败退出码为 1。产物格式详见 [编译产物规范](SPEC-artifacts.md)。

## 调试与编辑器支持

在两个终端分别启动解释器和控制台调试器，连接后可先设断点再输入 `run`：

```text
build\debug\feather.exe debug --listen 127.0.0.1:4711 --wait-debugger hello.fe
build\debug\featherdbg.exe --connect 127.0.0.1:4711
```

也可使用 [VS Code 扩展](editors/vscode-feather/README.md) 获得 `featherc --lsp` 驱动的实时诊断、补全、跳转及可视化调试支持。调试连接无鉴权和加密，开发时应仅监听本机回环地址。

## 嵌入 C++ 应用

默认 `default_library=shared`，安装分层共享库与对应导入库；也可通过 `-Ddefault_library=static` 或 `both` 构建静态库 SDK：

```text
meson setup build/sdk --prefix=C:/SDK/feather --buildtype=release -Ddefault_library=both
meson compile -C build/sdk
meson install -C build/sdk
```

| Meson 选项 | 说明 |
| --- | --- |
| `-Ddefault_library=static / shared / both` | 静态库、动态库或两者 |
| `-Dbuild_cli=false` | 跳过 CLI、测试与基准 |
| `-Dbuild_modules=false` | 跳过随附模块；配合 `-Dbuild_cli=false` 可仅构建库 |
| `-Dinterpreter=false` | 移除字节码解释器、验证器与 SSA/JIT，仅保留纯 AOT 运行时（须配合 `-Daot=enabled`） |
| `-Dcompiler=false` | 去掉源码编译器，保留纯 VM 与 `feathervm` |
| `-Dcustom_syntax=false` | 去掉 `.fgrammar` 可配置语法前端 |
| `-Ddebugger=false` | 去掉调试会话、DAP、VM 调试钩子与 `featherdbg` |
| `-Daot=enabled` | 启用 `.fnc` 加载绑定；启用 CLI 和 compiler 时才依赖 LLVM 23+ |
| `-Djit=enabled` / `-Dffi=enabled` | 在支持的平台独立启用 JIT / FFI |

安装后的公开头文件位于 `include/Feather/`（含 `Config.h`），库和 `pkg-config` 元数据位于 `lib/` 与 `lib/pkgconfig/`，Windows DLL、CLI 与随附模块位于 `bin/` 和 `bin/modules/`。使用 `pkg-config` 时查询 `feather`（`both` 安装中显式选静态库用 `feather-static`）。MSVC 直接链接示例：

```bat
cl /nologo /std:c++20 /EHsc /MD /IC:/SDK/feather/include host.cpp /Fe:host-dll.exe /link C:/SDK/feather/lib/libfeather.lib
cl /nologo /std:c++20 /EHsc /MD /DFEATHER_STATIC /IC:/SDK/feather/include host.cpp /Fe:host-static.exe /link C:/SDK/feather/lib/libfeather.a
```

以下示例演示在内存中编译并运行两个互相导入的模块：

```cpp
#include <Feather/Compiler.h>
#include <Feather/Import.h>
#include <iostream>

int main() try {
    using namespace Feather;
    auto math = Compile("export def twice(n: number): number { return n + n; }");
    auto root = Compile(R"(import M from "math"; def main(): number { return M.twice(21); })",
        [&](std::string_view name) -> std::optional<CompiledProgram> {
            if (name == "math") return math;
            return {};
        });

    Vm vm(root.Program);
    math.LoadInto(vm, "math");
    RegisterModuleImport(vm, [&](std::string_view caller, std::string_view name) {
        if (name != "math") return Value::Error("unknown module: " + std::string(name));
        auto result = math.InitializeModule(vm, "math");
        return result.IsError() ? result : vm.GetModuleNamespace("math");
    });
    auto result = root.Initialize(vm);
    if (!result.IsError()) result = vm.Run(root.Functions.at("main"));
    if (result.IsError()) throw std::runtime_error(
        static_cast<ErrorObject*>(result.AsObject())->GetMessage());
    std::cout << result.AsNumber() << '\n';  // 42
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
```

- **字节码与本机模块**：用 `DeserializeProgram(bytes)` 加载 `.fbc`；对可信 `.fnc` 包含 `Feather/Aot.h`，通过 `Aot::NativeImage::Load(path)` 加载并用 `Bind(vm[, id])` 绑定。
- **宿主绑定与 GC 根**：独立函数用 `Vm::RegisterNativeFunction`，模块与宿主类用 `NativeModuleBuilder` / `Class<T>`；跨 GC 持有脚本对象须使用 `Vm::AddToRoot`。
- **调试嵌入**：启用 debugger 后实现 `DebugChannel`，通过 `vm.SetDebugController(std::make_shared<DebugTarget>(channel))` 挂接，字节码可通过 `AttachSymbols` 附加 `.fbs`。

## 标准模块总览

随附模块按需通过 `import <name>;` 导入，完整 API 与行为边界见 [模块与标准库规范](SPEC-modules.md)：

| 模块 | 主要能力 |
| --- | --- |
| `vm` / `type` | 内建模块：模块搜索路径、当前帧实参、`Invoke`/`RawSet`、`vm.GC` 控制及运行时反射 |
| `stdio` | 控制台读写、`FileHandle` 文件 IO、`ByteBufferView` 定宽二进制视图、`Paths` 路径操作 |
| `collections` | 有序 `Map<K, V>`、`Set<T>` 以及 `Sort`、`Reverse`、`BinarySearch` |
| `math` | 数学常量与函数、`Vec2/3/4`、`Quat`、`Mat4` 及跨平台 `Random` 生成器 |
| `time` | 单调/Unix 时钟、协作式 `Sleep`/`SleepUntil`、`Clock`、日历与 ISO 8601 编解码 |
| `json` / `text` | JSON 解析与序列化、文本编码转换与二进制编解码 |
| `os` / `process` / `threads` | 环境变量与命令行参数、子进程执行、多 VM 工作线程与消息传递 |
| `network` | 非阻塞 TCP/UDP Socket、域名解析与协作式空闲回调 |
| `window` / `render` / `audio` | SDL3 窗口与输入事件、bgfx 渲染管线 / HLSL / 纹理 / 字体 / glTF 与网格、音频播放 |

## 性能基准

在 Release 构建目录运行内置微基准：

```text
meson test -C build/release --benchmark --verbose runtime
```

此外，仓库提供三套跨引擎对比基准：
- [Are We Fast Yet](benchmarks/awfy/README.md)：14 项经典跨语言基准
- [综合工作负载](benchmarks/comprehensive/README.md)：LZSS、JSON 与 FFI 综合测试
- [混合负载基准](benchmarks/mixed/README.md)：与 Python、PUC-Lua 的算法及对象负载对比

## 参考文档

| 文档 | 内容 |
| --- | --- |
| [源码语法](SPEC-syntax.md) | 词法、文法、类与接口、泛型、枚举、闭包、异常、字符串与数组 |
| [可配置语法](SPEC-syntax-config.md) | `.fgrammar` 外挂方言配置、文件头指令与内置参考语法 |
| [模块与标准库](SPEC-modules.md) | 文件与 Native 模块加载、FFI 及全部标准模块参考 |
| [运行时设计](SPEC-runtime-design.md) | 值表示、对象布局、Immix 分代 GC、字节码 ISA、错误与嵌入 API |
| [编译产物](SPEC-artifacts.md) | `.fbc`、`.fbs` 与 `.fnc` 格式、校验与 CLI 缓存规则 |
| [JIT 与 AOT](SPEC-jit-aot.md) | AsmJit JIT、LLVM AOT、Runtime ABI 与反优化机制 |
| [调试](SPEC-debugging.md) | Feather 调试协议、TCP 控制台调试器与 DAP 转换 |
| [VS Code 扩展](editors/vscode-feather/README.md) | LSP 语言服务、调试配置与扩展打包 |
| [版本记录](CHANGELOG.md) | 历史发布节点说明 |
