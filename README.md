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

JIT 和 AOT 默认关闭，可分别通过 `-Djit=enabled` 和 `-Daot=enabled` 启用。JIT 使用 AsmJit。生成 AOT 产物使用 LLVM 21 或 22 的 X86 后端和本机链接器，`llvm_prefix` 指向 LLVM 安装目录。使用 Release、`/MD` 的 LLVM 时，可在 x64 Native Tools 命令行运行以下命令。

```text
meson setup build/native --buildtype=release -Djit=enabled -Daot=enabled -Dllvm_prefix=C:/path/to/llvm-21-x64
meson compile -C build/native
build\native\feather run --jit=auto main.fe
build\native\featherc --aot main.fe
build\native\feathervm main.fnc
build\native\feather run main.fnc
```

四个 CLI 都通过公开 C++ 接口链接同一配置的 `libfeather`。库负责 VM、字节码与符号读写，以及按配置启用的源码编译器、调试器和 `.fnc` 加载与绑定。只有启用 AOT 的 `featherc` 链接 LLVM，负责生成目标码并调用链接器生成 `.fnc`。静态库和动态库均无 LLVM 依赖。

`featherc --aot` 接受 `.fe` 和 `.fbc`，默认生成同名 `.fnc`。每个 `.fnc` 都是可执行本机代码，内含该模块的字节码和函数入口，只加载可信产物。多个独立模块可分别编译后按原有目录结构存放。调试器和有限指令预算使用内嵌字节码。JIT 模式 `off`、`auto`、`eager` 控制即时编译。

在 Windows PowerShell 中，统一入口 `scripts/build.ps1` 默认构建完整的 x64 Release，启用 PGO、LTO、JIT、AOT 和所有项目模块，并运行测试。脚本会初始化 MSVC x64 工具环境。首次配置时，如果 LLVM 21 的 `llvm-config` 不在 PATH 上，请用 `-D 'llvm_prefix=C:/SDK/LLVM 21'` 指定 SDK，Meson 会在该构建目录中记住路径。

| PowerShell 命令 | 构建配置 | 默认目录 |
| --- | --- | --- |
| `.\scripts\build.ps1` | Release，PGO 训练及优化链接 | `build/release/` |
| `.\scripts\build.ps1 -NoPgo` | Release，跳过 PGO，保留 LTO | `build/release/` |
| `.\scripts\build.ps1 -Debug` | Debug，带符号和断言，关闭 PGO 和 LTO | `build/debug/` |

`-Help` 列出全部开关。`-ProjectOnly` 跳过测试目标及测试执行，完整构建的 PGO 仍使用 `runtime-bench` 训练。传入 `compiler=false` 或 `build_cli=false` 时，脚本跳过依赖源码编译器的 PGO 训练。`-SkipTests` 仅跳过测试执行。`-Jobs N` 限制构建和测试并行度。用 `-MesonOption`（简写 `-D`）传入一组 `key=value`，或用 `-BuildDirectory` 指定单独的构建目录。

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

`feather run` 支持源码与字节码，`featherc` 逐文件编译，`feathervm` 是运行预编译模块的精简运行器。运行器先执行顶层初始化，再调用可选的无参数 `main()`。返回值不会自动打印。用法错误退出码为 2，读取、编译或运行失败退出码为 1。

源码模式会复用不早于源码、记录的源码字节数匹配且验证通过的同名 `.fbc`。发布时可显式运行 `.fbc`，并按原目录关系携带各依赖模块的编译产物。产物版本和文件布局见 [编译产物规范](SPEC-artifacts.md)。

## 调试

在两个终端分别启动解释器和控制台调试器。连接后可先设断点，再在控制台输入 `run`。

```text
build\debug\feather.exe debug --listen 127.0.0.1:4711 --wait-debugger hello.fe
build\debug\featherdbg.exe --connect 127.0.0.1:4711
```

也可用 [VS Code 扩展](editors/vscode-feather/README.md) 启动或附加调试。调试连接没有鉴权或加密，开发时使用本机回环地址。

## 嵌入 C++ 应用

默认的 `libfeather` 是包含源码编译器和调试器的静态库。用独立的安装前缀保存不同配置，例如在 Windows x64 开发者命令行中运行以下命令。

```text
meson setup build/sdk --prefix=C:/SDK/feather --buildtype=release -Ddefault_library=both
meson compile -C build/sdk
meson install -C build/sdk
```

| Meson 选项 | 安装内容 |
| --- | --- |
| `-Ddefault_library=static / shared / both` | 静态库、动态库或两者 |
| `-Dbuild_cli=false` | 只构建库及其依赖，安装公开头和库。跳过 CLI、附带模块、测试和基准；可通过 `meson install` 安装 SDK |
| `-Dcompiler=false` | 保留 `feathervm`。宿主可用 `Program.h` 读取字节码。启动脚本及其依赖需预编译 |
| `-Ddebugger=false` | 去掉调试会话、DAP、VM 调试钩子与调试 CLI |
| `-Daot=enabled` | 读取和绑定 `.fnc`。启用 CLI 和 compiler 时，LLVM 后端编入 `featherc`。仅构建库或纯 VM 时无需 LLVM SDK |
| `-Djit=enabled`、`-Dffi=enabled` | 在支持的平台独立启用 JIT、FFI |

例如，`meson setup build/vm --prefix=C:/SDK/feather-vm --buildtype=release -Dcompiler=false -Ddebugger=false -Ddefault_library=shared -Daot=enabled` 构建可运行 `.fbc` 和 `.fnc` 的纯 VM 动态库。

前端与嵌入宿主可用 `Feather/FileModulePath.hpp` 解析模块文件标识，用 `Feather/Protocol/Json.h` 编解码协议消息。启用 AOT 时，`Feather/Aot.h` 提供 `NativeImage::Load` 和 `Bind`。

安装后的 `include/Feather/Config.h` 记录功能选择。公开头文件在 `include/Feather/`，库及 pkg-config 元数据在 `lib/` 和 `lib/pkgconfig/`（可用 Meson 的 `libdir` 调整）。Windows DLL 和命令行工具在 `bin/`，随附 Native 模块在 `bin/modules/`。宿主和库应使用匹配的 C++20 工具链、CRT 和标准库 ABI。

在使用 pkg-config 的项目中把安装目录的 `lib/pkgconfig` 加入 `PKG_CONFIG_PATH`，查询 `feather`。静态链接时使用 `--static`。在 `both` 安装中查询 `feather-static` 可明确选择静态库及其宏。MSVC 也可直接链接 `lib/libfeather.lib` 并将 `bin/libfeather.dll` 放在宿主程序旁。链接同一安装中的 `lib/libfeather.a` 时给宿主加 `/DFEATHER_STATIC`。仅静态安装已在头文件中选好链接方式。下面两条命令分别用同一份 `host.cpp` 链接 DLL 导入库和静态库。

```bat
cl /nologo /std:c++20 /EHsc /MD /IC:/SDK/feather/include host.cpp /Fe:host-dll.exe /link C:/SDK/feather/lib/libfeather.lib
cl /nologo /std:c++20 /EHsc /MD /DFEATHER_STATIC /IC:/SDK/feather/include host.cpp /Fe:host-static.exe /link C:/SDK/feather/lib/libfeather.a
```

下面的宿主从内存编译两个模块。编译器通过声明回调检查导入的函数签名，VM 在初始化时通过运行时回调取得模块命名空间。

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

- **字节码和本机模块**。用 `DeserializeProgram(bytes)` 读取根模块和依赖的 `.fbc`，后续步骤与示例相同。对可信的 `.fnc`，包含 `Feather/Aot.h`，调用 `auto image = Aot::NativeImage::Load(path)`。根模块用 `Vm vm(image->Program.Program); image->Bind(vm);`。依赖模块先 `image->Program.LoadInto(vm, id)`，再 `image->Bind(vm, id)`。绑定后 VM 持有映射直到对应函数释放。
- **宿主绑定**。独立函数可用 `Vm::RegisterNativeFunction` 注册，通过 `Compile` 的第三个参数声明类型。模块用 `NativeModuleBuilder::AddFunction` 注册回调，用 `Class<T>` 注册宿主类，再从 import 回调返回 `Build()` 的结果。启用 FFI 后，宿主可包含 `Feather/Ffi.h`，为每个 VM 创建一次 `Foreign::Utilities(vm)`，从回调返回给 `import ffi`。跨 GC 保留脚本对象时使用 `Vm::AddToRoot`。运行时错误可通过 `Value::IsError`、`ErrorObject::GetMessage` 和 `Vm::GetErrorLocation` 读取。
- **调试**。启用 debugger 后，宿主实现 `DebugChannel`，用 `vm.SetDebugController(std::make_shared<DebugTarget>(channel))` 挂接会话，向目标的 `DispatchProtocolMessage` 转发协议消息。关闭 compiler 时仍可调试预编译的模块，表达式求值、变量赋值和条件断点需要编译器。字节码的配套符号可在创建 VM 前用 `AttachSymbols` 附加。

## 参考

| 文档 | 内容 |
|---|---|
| [源码语法](SPEC-syntax.md) | 文法、快捷行、数组、`@{ ... }` 匿名函数 |
| [模块与标准库](SPEC-modules.md) | 文件与 Native 导入、VM 模块路径、stdio、time、text、network、render2d |
| [运行时](SPEC-runtime-design.md) | 值、对象、GC、指令、错误与嵌入 API |
| [编译产物](SPEC-artifacts.md) | `.fbc`、`.fbs` 格式和校验 |
| [调试](SPEC-debugging.md) | Feather 调试协议、控制台、TCP 和 DAP |
