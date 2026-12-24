# ProjectFeather

ProjectFeather 是用 C++20 实现的轻量嵌入式脚本语言。它提供源码编译器、寄存器字节码 VM、单 VM 多文件模块、自动 GC、Native 模块和可选调试器。当前版本为 **0.3.1**，发布记录见 [CHANGELOG](CHANGELOG.md)。公开 C++ 接口与编译产物格式仍处于实验阶段。

## 构建

在 Windows 上，从 Visual Studio 的 **x64 Native Tools Command Prompt** 运行以下命令。构建使用 Meson 和 Ninja，默认启用的 SDL3/bgfx 渲染模块还需要 Git、CMake 和平台图形 SDK。

```text
meson setup build/debug
meson compile -C build/debug
meson test -C build/debug --print-errorlogs
```

`build_modules` 默认为 `true`。设为 `false` 会跳过所有随附 Native 和脚本模块、依赖它们的测试，以及 SDL3、bgfx、Opus 等依赖。FFI、JIT 和 AOT 是独立的运行时选项。

### JIT 和 AOT（Windows x64）

JIT 和 AOT 默认关闭，可分别通过 `-Djit=enabled` 和 `-Daot=enabled` 启用。JIT 使用 AsmJit。生成 AOT 产物使用 LLVM 23 及以上版本的 X86 后端和本机链接器，`llvm_prefix` 指向 LLVM 安装目录。使用 Release、`/MD` 的 LLVM 时，可在 x64 Native Tools 命令行运行以下命令。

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
| `.\scripts\build.ps1 -Debug -Library shared` | Debug，带符号和断言，关闭 PGO 和 LTO | `build/debug/` |

`-Help` 列出全部开关。`-ProjectOnly` 跳过测试目标及测试执行，完整构建的 PGO 仍使用 `runtime-bench` 训练。关闭模块、源码编译器或 CLI 时，脚本自动跳过 PGO 训练。`-SkipTests` 仅跳过测试执行。`-Jobs N` 限制构建和测试并行度。用 `-MesonOption`（简写 `-D`）传入一组 `key=value`，或用 `-BuildDirectory` 指定单独的构建目录。

`-Library static|shared|both` 选择库类型，默认 `static`。`-LibraryOnly` 只构建库，关闭 CLI、模块、测试和 PGO。`-WithoutCompiler`、`-WithoutDebugger`、`-WithoutModules` 可独立组合。`-InstallPrefix PATH` 设置 Meson 的安装前缀，在成功构建和所选测试完成后安装 SDK。

```powershell
.\scripts\build.ps1 -Help
.\scripts\build.ps1 -ProjectOnly -D 'llvm_prefix=C:/SDK/LLVM 21'
.\scripts\build.ps1 -Debug -WithoutModules -BuildDirectory build/core
.\scripts\build.ps1 -LibraryOnly -Library both -WithoutCompiler -WithoutDebugger -BuildDirectory build/vm -InstallPrefix C:/SDK/FeatherVM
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

`feather run` 支持源码与字节码，`featherc` 逐文件编译，`feathervm` 是运行预编译模块的精简运行器。运行器先执行顶层初始化，再调用可选的无参数 `main()`。返回值不会自动打印。脚本可用 `os.Args()` 读取脚本路径之后的参数，例如 `feather run main.fe -- 资源目录`，并通过 `os.SetExitCode(code)` 设置正常退出码。用法错误退出码为 2，读取、编译或运行失败退出码为 1。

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
| `-Dbuild_cli=false` | 跳过 CLI、测试、基准以及需要 CLI 生成的字节码和声明 |
| `-Dbuild_modules=false` | 跳过随附模块；配合 `-Dbuild_cli=false` 可只构建库 |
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
- **宿主绑定**。独立函数可用 `Vm::RegisterNativeFunction` 注册，通过 `Compile` 的第三个参数声明类型。模块用 `NativeModuleBuilder::AddFunction` 注册回调，用 `Class<T>` 注册宿主类，再从 import 回调返回 `Build()` 的结果。启用 FFI 后，脚本用 `declare def ... from "dll"` 声明外部函数。跨 GC 保留脚本对象时使用 `Vm::AddToRoot`。运行时错误可通过 `Value::IsError`、`ErrorObject::GetMessage` 和 `Vm::GetErrorLocation` 读取。
- **调试**。启用 debugger 后，宿主实现 `DebugChannel`，用 `vm.SetDebugController(std::make_shared<DebugTarget>(channel))` 挂接会话，向目标的 `DispatchProtocolMessage` 转发协议消息。关闭 compiler 时仍可调试预编译的模块，表达式求值、变量赋值和条件断点需要编译器。字节码的配套符号可在创建 VM 前用 `AttachSymbols` 附加。

文件用 `stdio.IO.FileHandle.Open(path, mode)` 打开。可用 `while (!f.IsEof())` 逐行读取，`f.ReadLine()` 与 `stdio.Console.InputLine()` 在 EOF 时抛出 Error。用 `stdio.IO.ByteBufferView(buffer)` 读写共享缓冲区中的定宽数值；启用 FFI 时，视图的 `Ptr(offset = 0)` 可直接传给外部函数。

## 数学、随机数与日历

`import math;` 提供以下模块级接口。

| 模块成员 | 签名 | 结果与边界 |
|---|---|---|
| 数学常量 | `Pi`、`E`、`Tau` | number，分别为 π、自然对数的底和 2π。 |
| 基础运算 | `Abs(x)`、`Sign(x)`、`Floor(x)`、`Ceil(x)`、`Round(x)`、`Trunc(x)` | Round 在半整数处向远离零的方向取整。Sign 返回 −1、0、1 或 NaN。 |
| 区间 | `Min(a,b)`、`Max(a,b)`、`Clamp(x,min,max)`、`Lerp(a,b,t)` | Min/Max 仅一端为 NaN 时返回另一端。Clamp 使用闭区间，反序报 Error。Lerp 允许外推。Clamp/Lerp 传播 NaN。 |
| 幂与对数 | `Sqrt(x)`、`Cbrt(x)`、`Pow(x,y)`、`Exp(x)`、`Log(x)`、`Log2(x)`、`Log10(x)`、`Hypot(x,y)` | Log 为自然对数。浮点定义域错误可产生 NaN，溢出可产生无穷。 |
| 三角与角度 | `Sin(x)`、`Cos(x)`、`Tan(x)`、`Asin(x)`、`Acos(x)`、`Atan(x)`、`Atan2(y,x)`、`Radians(deg)`、`Degrees(rad)` | 三角函数使用弧度。Atan2 的首个参数为 y。 |
| 浮点分类 | `IsNaN(x)`、`IsInfinite(x)`、`IsFinite(x)` | 返回 bool。 |

`math.Random` 的静态方法共用当前 VM 的生成器。用 `var r = math.Random.Create(42);` 创建独立实例，随后可用 `r.Int(1, 6)` 掷骰。相同整数种子及调用顺序产生相同的跨平台序列。

| 签名 | 结果与边界 |
|---|---|
| `Random.Create(seed = null)` | 返回独立的 `math.RandomGenerator`。省略种子或传 null 时使用系统熵源。 |
| `Seed(seed)` | 重置当前生成器，返回 null。种子和 Int 边界均须为 ±(2⁵³−1) 内的整数。负种子按模 2⁶⁴ 转换。 |
| `NextFloat()` | 取一个 64 位输出的高 53 位，生成 [0,1) 内均匀分布的 number。 |
| `Range(min,max)` | 返回 [min,max) 内的 number。两端相等时返回该值。非有限或反序边界报 Error。 |
| `Int(min,max)` | 在闭区间内用拒绝采样等概率抽取整数。非整数、越界或反序边界报 Error。 |
| `Bool(probability = 0.5)` | 以给定概率返回 true。概率必须在 [0,1] 内。 |
| `Choice(items)`、`Shuffle(items)` | Choice 等概率返回非空 Array 的元素。Shuffle 用 Fisher–Yates 原地重排并返回同一数组，允许空数组。参数类型错误或 Choice 遇空数组时报 Error。 |
| `Bytes(length)` | 返回 length 字节的 ByteBuffer。每个 64 位输出从低字节开始取用，末尾未用字节丢弃。长度须为非负安全整数，且存储可分配。 |

`import time;` 提供 UTC、本地时间和带时区的 ISO 8601 转换。

| 签名 | 结果与边界 |
|---|---|
| `ToUtc(unixSeconds)`、`ToLocal(unixSeconds)` | 返回日历对象，Unix 秒可以为负。日期与格式化操作先舍入到最近毫秒，正好半毫秒时取较晚时刻。 |
| `FromUtc(year,month,day,hour=0,minute=0,second=0,millisecond=0)`、`FromLocal(year,month,day,hour=0,minute=0,second=0,millisecond=0)` | 返回带小数的 Unix 秒。参数须为整数，按公历严格校验。夏令时跳过的本地时间报 Error，回拨时重复的时间取较早时刻。 |
| `LocalOffsetSeconds(unixSeconds = null)` | 返回当地墙钟相对 UTC 的有符号秒数，含该时刻的夏令时。null 或省略时使用宿主当前 Unix 时间。 |
| `FormatIso8601(unixSeconds, utc = true)` | 输出 `YYYY-MM-DDTHH:mm:ss`，非零毫秒追加 `.mmm`。UTC 追加 Z，本地追加 ±HH:MM。历史偏移含零散秒且无法用整分钟表示时返回 Error。 |
| `ParseIso8601(text)` | 接受上述日期时间、可选的小数秒及必需的 Z、z 或 ±HH:MM。偏移小时 00..23、分钟 00..59。返回 Unix 秒并保留 number 精度允许的小数。无效日期、缺失时区和多余字符均报 Error。 |

日历字段为 Year、Month、Day、Hour、Minute、Second、Millisecond、DayOfWeek、DayOfYear 和 OffsetSeconds。年份为 1..9999，月份和年内日序从 1 开始，周日为 0。

## 窗口与输入

`import window;` 后可用 `var w = window.Create();` 创建 SDL3 窗口。用 `w.GetMetrics()` 取得只读 `window.WindowMetrics` 快照，用 `w.PollEvent()` 或 `w.WaitEvent(timeoutMs)` 读取键盘、文本、鼠标和窗口事件。事件的 `Type` 为 `window.WindowEvent.Kind.Quit` 时调用 `w.Close()` 释放窗口。配置、事件字段与渲染模块可用的原生表面接口见[窗口模块](SPEC-modules.md#window)。

## 底层渲染

`import render;` 提供 bgfx 绘制接口和可离线使用的资源加载器。下表列出主要类型。参数、返回字段和布局约定见[模块规范](SPEC-modules.md#render)。

| 类 | 用途 |
|---|---|
| `Device`、`RenderTarget` | 打开窗口或 noop 设备，按帧和 pass 绘制到后备缓冲区、离屏颜色附件、纯深度目标或立方体纹理的指定面，支持深度比较采样。 |
| `VertexLayout`、`VertexBuffer`、`IndexBuffer` | 描述顶点语义，创建静态或动态的顶点、索引缓冲区。 |
| `Shader`、`Pipeline`、`Uniform` | 加载匹配后端的着色器二进制，或在 Windows Direct3D 上用 `Shader.CreateHlsl` 编译源码。设置绘制状态、常量和采样器。 |
| `Image`、`Texture` | 解码或创建 CPU 像素，通过 `Texture.CreateFromImage(device, image)` 上传纹理。 |
| `Font` | 读取 TTF/OTF，测量 UTF-8 文本并生成 R8 字形或图集。 |
| `GltfDocument`、`GltfLoad` | 同步或异步加载 glTF、GLB，支持 Meshopt 与可选的 Draco 解码，读取场景节点、相机、材质描述、动画关键帧、指定网格及内嵌或外部图像。 |
| `Mesh` | 读取 OBJ、glTF 或 GLB，生成顶点、索引、布局、子网格、材质和包围盒。 |

```feather
import render;

def DrawMesh(d: render.Device, pipe: render.Pipeline, mesh: render.Mesh) {
    var attrs = array();
    attrs.Add({Semantic:"Position",Type:"Float",Count:3});
    attrs.Add({Semantic:"Normal",Type:"Float",Count:3});
    var layout = render.VertexLayout.Create(attrs);
    var vb = render.VertexBuffer.Create(d, layout, mesh.PackVertices(layout));
    var ib = render.IndexBuffer.Create(d, mesh.GetIndices(), mesh.Is32BitIndex);
    d.BeginFrame();
    d.BeginPass();
    d.SetPipeline(pipe);
    d.SetVertexBuffer(vb);
    d.SetIndexBuffer(ib);
    d.Draw();
    d.EndPass();
    d.EndFrame();
}
```

### 有序集合与排序

通过 `import collections;` 使用原生集合。例如，`var m = collections.Map<string, number>.Create();` 创建映射，`m["boss"] = 12;` 写入分数，`collections.Sort(m.Values())` 返回排序后的值快照。

| 接口 | 签名和行为 |
|---|---|
| `Map<K, V>.Create(): Map<K, V>` | 创建空映射。`Set(key: K, value: V): V` 写入并返回值。`Get(key: K): V` 在缺键时产生 Error。`GetOrDefault(key: K, fallback: V): V` 在缺键时返回 fallback。 |
| Map 下标 | `meta:index(key: K): V` 和 `meta:index_set(key: K, value: V): void` 分别实现读写。`m["Count"]` 可作为键，`m.Count` 读取大小。 |
| Map 快照 | `Keys(): Array<K>`、`Values(): Array<V>`、`Entries(): Array` 按相同顺序返回新数组。Entries 每项是含 Key、Value 字段的新普通对象。 |
| `Set<T>.Create(): Set<T>` | 创建空集合。`Add(value: T): bool` 仅在新增时返回 true。`ToArray(): Array<T>` 返回按插入顺序排列的新数组。 |
| 集合运算 | `Union(other: Set<T>): Set<T>` 先取左侧元素，再按右侧顺序追加新元素。`Intersect(other: Set<T>): Set<T>` 和 `Difference(other: Set<T>): Set<T>` 按左侧顺序返回交集和差集。三者均创建独立集合。 |
| 共用接口 | 只读 `Count: number`、`IsEmpty(): bool`、`Has(key): bool`、`Remove(key): bool`、`Clear(): void`。Map 参数为 `key: K`，Set 参数为 `value: T`。Remove 返回是否删除成功。 |
| `Sort(items: Array, comparator = null): Array` | 原地稳定排序，返回原数组。空数组和单元素直接返回。默认按数值升序或 UTF-8 字节字典序升序，byte 可与 number 混排。参与默认排序的 NaN、混合数值和字符串或不支持的类型产生 Error。 |
| `Reverse(items: Array): Array` | 原地反转，并返回原数组。 |
| `BinarySearch(items: Array, target, comparator = null): number` | 输入须已按同一规则排序。返回任一匹配项的下标，缺失时返回 -1。 |

Map 和 Set 共用键规则。null 仅匹配 null，bool 按布尔值，字符串按完整 UTF-8 字节序列匹配。byte 与 number 遵循 Feather 的数值 `==`，因此 `byte(0)`、`-0`、`+0` 共用键；插入、查询或删除 NaN 均产生 Error。对象（含数组、函数、ByteBuffer、Error 和原生对象）按引用身份匹配。更新保留首次插入的位置，删除后重新插入排在末尾。

当前 Feather 在编译时将枚举成员折叠为 number。使用具体枚举类型作 K 或 T 时编译器检查该类型；通过 dynamic 混放多个枚举类型时，相同底层数值会占用同一个键，也会与同值 number 共用键。

比较器接收两个值，须返回有限数值，负、零、正分别表示小于、相等、大于。BinarySearch 比较中点元素与 target。Sort 在全部比较成功后写回，比较器抛出的 Error 传播给调用者。脚本在比较器中产生的副作用会保留。

## 参考

| 文档 | 内容 |
|---|---|
| [源码语法](SPEC-syntax.md) | 文法、快捷行、数组、`@{ ... }` 匿名函数 |
| [模块与标准库](SPEC-modules.md) | 文件与 Native 导入、VM 模块路径、stdio、json、os、process、math、time、text、network、window + render 统一图形栈 |
| [运行时](SPEC-runtime-design.md) | 值、对象、GC、指令、错误与嵌入 API |
| [编译产物](SPEC-artifacts.md) | `.fbc`、`.fbs` 格式和校验 |
| [调试](SPEC-debugging.md) | Feather 调试协议、控制台、TCP 和 DAP |
