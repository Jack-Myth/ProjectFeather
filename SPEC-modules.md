# 模块与标准库

[导入与模块搜索路径](#导入) · [文件模块](#文件模块) · [Native 动态库](#native-动态库) · [threads](#threads) · [stdio](#stdio) · [json](#json) · [os](#os) · [process](#process) · [math](#math) · [time](#time) · [text](#text) · [network](#network) · [audio](#audio) · [window](#window) · [render](#render) · [FFI](#外部函数声明windows-x64) · [collections](#collections) · [type](#内建-type-模块)

## 导入

模块区分顶层 `Def`、`Var`、`Import` 和 `Type`。初始化器在执行顶层语句前发布声明函数。重复初始化入口模块会重跑顶层语句，并复用已绑定的函数对象。宿主全局 setter、调试器和原生函数注册都检查目标模块的 `Def` 绑定。

Feather 在顶层解析 `import Name;` 或 `import Alias from "specifier";`。宿主在编译时可通过 `DeclarationResolver` 提供模块声明，初始化时由以下接口提供实际的模块值。

```cpp
using ModuleImportCallback = std::function<Value(
    std::string_view CallerModuleId, std::string_view Specifier)>;
void RegisterModuleImport(Vm& Machine, ModuleImportCallback Callback);
```

顶层导入声明通过普通调用指令执行当前模块的内部函数 `#`。该名称无法作为源码标识符使用。每个 VM 注册一次回调，入口模块和后来加载的模块共用它。回调收到调用方模块 ID（入口为空）和源码里的模块标识，由宿主解析并返回模块值。VM 检查返回对象的归属。注册空回调会抛出异常，执行导入时缺少回调会产生 Feather Error。

需要隔离 VM 时，宿主可在此回调中返回 NativeObject 代理，自行定义跨 VM 参数与结果的复制规则。`tests/Import.cpp` 保留代理及跨 VM 拒绝测试。每个 VM 分别注册自己的回调；捕获对象必须覆盖回调的使用期。

嵌入宿主也可以在编译时声明全局变量与函数。例如：
```cpp
GlobalDeclarations globals{{"Scale", "(number)->number"}, {"Count", "number"}};
auto program = Compile("def main(): number { return Scale(Count); }", {}, globals);
```
编译时检查调用参数及返回类型。宿主在执行初始化器或入口之前，通过 VM 的全局注册接口绑定相应的值和实现。

### 独立运行程序的文件解析器

`feather run entry.fe`、`feather run entry.fbc` 与 `feathervm entry.fbc` 都从入口文件所在目录解析相对标识。相对文件标识必须以 `./` 或 `../` 开始；没有扩展名时，源码运行补 `.fe`，字节码运行补 `.fbc`。源码写明 `.fe` 时，字节码运行把该后缀换成 `.fbc`，因而编译后无需修改脚本里的标识；其他扩展名拒绝。每次相对导入相对于真正调用 `import` 的文件解析，而不是总相对于入口文件；入口文件不能作为额外模块导入自身。

解析器先把存在的文件规范化为绝对路径用于本次进程内定位，再以入口文件所在目录为内容根，生成以 `./` 或 `../` 开头的相对模块 ID；无法相对表示时使用完整绝对路径（含 Windows 盘符或 UNC 共享名）。路径使用 UTF-8 和 `/` 分隔符。worker 以相同的入口目录还原这些 ID。重复导入同一路径只调用幂等的模块初始化，不重跑顶层语句；初始化循环由 VM 拒绝。源码运行遇到 `.fe` 时，若同目录同名 `.fbc` 的修改时间不早于源码，且编译时记录的源文件字节数与当前文件相同，则优先读取并验证该缓存；缓存缺失、较旧、不可读或无效时编译 `.fe`。字节码运行只读取、反序列化 `.fbc`；`featherc` 仍逐文件编译，不打包依赖。文件读取、路径选择和标准库对象均在 CLI 宿主层，嵌入式宿主可选择完全不同的解析规则。CLI 不自动读取依赖模块的 `.fbs`。

CLI 将裸名 `vm` 解析为当前 VM 的内建模块，提供模块搜索路径、实参访问等接口。其他裸名从可执行文件旁的 `modules/` 搜索：先找平台 Native 动态库，再找 `.fe`（源码运行）或 `.fbc`（字节码运行）文件模块。`import stdio;` 返回含 `Console`、`IO`、`Paths` 成员的 Native 对象；库命名与入口见下文。当前 CLI 默认只有这一条搜索目录，可通过下述接口替换。

### 模块搜索路径

路径列表使用 `array()` 创建的数组，每项为非空路径字符串。

```feather
import vm;
var paths = vm.GetModulePaths();
paths.Add("./game_modules");
vm.SetModulePaths(paths);
```

`vm.GetModulePaths()` 返回当前 VM 路径列表的副本。`vm.SetModulePaths(paths)` 验证完整列表后替换搜索路径，成功返回 `true`，无效参数返回 Error。`vm.SetModulePaths(array())` 可清空搜索路径。相对目录从进程当前工作目录解释。

CLI 按列表顺序搜索裸名 Native 模块，再按同样顺序搜索 Feather 文件模块。相对文件导入继续按调用方文件所在目录解析。已导入的 Native 模块仍按裸名缓存。嵌入宿主可通过 `Vm::GetModulePaths()` 获取同一列表并用于自己的导入回调。

### 当前函数的实参

`vm.GetArgumentCount()` 返回当前 Feather 调用帧的实参数量。用 `vm.GetArgument(index)` 按零基索引读取调用时的值。多传的实参和显式传入的 `null` 都计入。默认值只填入命名形参。重新给形参赋值时，原实参仍可通过 `GetArgument` 读取。

VM 在装载函数时分析寄存器目的操作数、异常绑定和形参取址。只读形参直接作为原始实参视图，实参数量单独记录；可能写形参或收到额外实参的调用保留副本。调试器改写只读形参前也会保存原值。

索引必须是范围内的整数，接受 number 和 byte。参数错误、索引越界或宿主在没有活动脚本帧时调用，均返回 Error。嵌套函数读取自己的实参。实例方法帧的第一个实参为接收者。匿名函数按普通函数规则接收实参。

### 用数组传递实参

`vm.Invoke(fn, args)` 读取 `array()` 的元素，按索引顺序作为实参调用 `fn`，并返回调用结果。空数组对应零个实参。它接受 Feather 函数、Native 函数及显式绑定的委托。调用沿用普通的默认形参、实参读取和 Error 规则。目标不可调用或第二个参数不是数组时，返回 Error。

```feather
import vm;

def Forward(fn) {
    var args = array();
    var index = 1;
    while (index < vm.GetArgumentCount()) {
        args.Add(vm.GetArgument(index));
        index = index + 1;
    }
    return vm.Invoke(fn, args);
}
```

`vm.Bind(fn, receiver, context)` 显式创建持有接收者的可调用委托，供 `delegate.Create` 使用。

`vm.RawSet(object, key, value)` 直接写入普通脚本对象的成员或数组的已有元素，返回写入值或 Error。类字段遵循声明类型。Native 对象通过各自的 `SetMember` 接口写入。

### 垃圾回收

`vm.GC` 是只读静态类。`vm.GC.RunSuppressed(fn)` 以零个实参调用 `fn`，返回其结果，并传播其抛出的 Error。可传入命名函数、`@{ ... }`、显式捕获的 `@[name]{ ... }`、绑定方法或 Native 可调用对象。实参数量错误或 `fn` 不可调用会产生 Error。

抑制范围可以嵌套。范围内推迟由年轻代、老年代或字符串与 Native 包装对象数量触发的常规回收。达到脚本对象硬上限时，VM 仍会在安全点执行紧急完整回收。如果存活对象已占满上限，分配仍可能失败。最外层调用正常返回或因 Error 退出时，若仍达到常规阈值，VM 会在安全点立即回收。外部 Native 调用尚未返回时，待处理的回收延至安全点。

`vm.GC.Collect(): void` 显式执行一次完整回收，在抑制范围内也生效。它不接受实参。从外部 C 回调或其他阻止回收的 Native 调用中重入脚本时，调用会产生 Error。

## 文件模块

一台 `Vm` 可装入多个宿主提供的 Feather 字节码模块。一个模块对应一个源码文件或一份 `.fbc`；文件读取、标识解析、依赖缓存和调用 `LoadInto` 的时机由宿主决定。编译器将导入声明写入初始化器，VM 执行时调用宿主的加载器。

### 模块身份与装载

主模块由 `Vm(primaryProgram)` 建立，调用 `Run(index)`、`GetGlobal` 和 `SetGlobal` 的既有入口，诊断中的模块 ID 为空。新增模块由宿主选择非空 UTF-8 逻辑 ID，调用 `CompiledProgram::LoadInto(vm, id)`。一个 ID 在一台 VM 中只有一个实例；程序编码相同（忽略源码大小字段）的编译模块再次装载复用该实例，即使宿主重新反序列化得到新的 C++ 对象也一样。手工调用 `Vm::LoadModule` 而未提供字节身份时，按源程序对象身份复用。尝试用不同内容占用同一 ID 则拒绝。同一源码在不同 ID 下可建立两个独立实例。

每个实例保存自己的只读代码副本、函数对象、全局表、导出名集合及初始化状态。`LoadConst`、`GetGlobal` 和 `SetGlobal` 从当前函数所属实例读取；模块间脚本函数调用沿用同一 VM 的寄存器窗口、GC 与指令预算。`RunModule(id, index, args)` 是宿主调用新模块函数的入口。宿主可以用 `SetModuleGlobal` 注入该模块需要的 native 值；主模块与其他模块的全局名不会自动互通。

### `export` 与导入

源码 `export var name ...;` 和 `export def name(...) { ... }` 只允许在顶层使用。编译产物的导出名称表只列这些名字，按字节序保存于 `.fbc`；无 `export` 的模块有空导出表。宿主可通过 `GetModuleNamespace(id)` 取得稳定的模块对象。读取 `namespace.name` 时，它只允许导出名，并从该实例的当前全局表取值；因此模块内或宿主改变已导出的 `var` 后，再次读取可见新值。模块对象只读，写入成员返回 Error；读取未导出名或未初始化模块也返回 Error。

宿主应在装载后调用 `InitializeModule(vm, id)`，成功后再把模块对象交给导入方。

静态导入的脚本函数在导入方初始化时绑定。编译器为用到的每个 `export def` 保存签名、必需参数数量、变长参数类型及返回类型证明。VM 校验依赖的身份、导出目标和签名。绑定成功后，函数调用和读取函数值使用同一固定目标。导入名和顶层 `def` 不能通过脚本赋值、`SetGlobal` 或 `SetModuleGlobal` 改写。需要更换回调时，应使用函数类型的 `var`。

宿主也可以从 `RegisterModuleImport` 的回调返回当前 VM 的普通 `ScriptObject`。回调返回前，宿主须填好导入方使用的函数成员。成员可以是签名匹配、无捕获的脚本函数，或者经 `RegisterNativeFunction` 注册且签名匹配的定参宿主函数。缺少成员、签名不符或无法满足返回类型证明时，导入失败。绑定成功后，脚本及宿主均不能覆盖这些函数成员，包括通过 `SetRaw` 写入。其他数据成员仍可修改。C++ 回调的实际返回值在宿主边界检查。

当前字节码与运行时 ABI 版本见 [SPEC-artifacts.md](SPEC-artifacts.md) 与 [SPEC-jit-aot.md](SPEC-jit-aot.md)；格式升级后需重新生成 `.fbc` 和 `.fnc`。

### 初始化与循环

新增模块有 Loaded、Initializing、Initialized、Failed 四种状态。`InitializeModule(vm, id)` 在 Loaded 状态先绑定所有顶层函数，再按源码顺序执行顶层语句；成功后成为 Initialized。重复调用 Initialized 模块不重跑顶层代码。初始化函数返回 Error 时成为 Failed，后续调用返回同一 Error；致命 C++ 异常后回到 Loaded，可由宿主决定是否重试。

如果初始化中的模块再次进入 `InitializeModule`，VM 抛 `circular module initialization` C++ 故障，拒绝该初始化循环。宿主不应在这种故障后把半初始化模块对象作为成功导入返回。部分初始化的导出不可读。

## Native 动态库

裸名仅允许 ASCII 字母、数字与下划线，首字符不能是数字。Native 文件使用 `<name>.felib.dll`（Windows）、`<name>.felib.so`（Linux）或 `<name>.felib.dylib`（macOS）。裸名先遍历全部模块目录查找 Native 候选，再按相同顺序查找脚本候选。找到首个候选后，装载失败会返回该候选的错误。

### 缓存与生命周期

宿主用规范化的绝对路径作为 Native 库身份，同一 VM 中同一文件仅打开一次、创建一份模块对象，重复 `import` 返回同一个对象。Native 标识也缓存解析结果，使反复查找不改变其身份；失败不缓存为成功实例。文件模块继续按其现有 ID 和初始化状态缓存。动态库句柄要活得比它创建的所有 `NativeObject`、可调用方法和文件句柄更久；CLI 在 VM 销毁之后才释放库句柄。宿主不可在仍可调用这些对象时卸载库。模块对象的析构函数不得调用已进入销毁流程的 VM。

Native 根对象建议实现 `GetObjectType() == ObjectType::Host`、只读 `GetMember`，把公开方法或子对象作为成员返回；方法对象实现 `IsCallable()` 和 `Call(arguments)`。不存在的成员、错误实参和可预期的 IO 失败返回 `ErrorObject`。Native 对象若持有当前 VM 的脚本 Value，使用 `SetGcVisibleMember` 或 `RootHandle` 保持 GC 可见；不能直接返回另一台 VM 的 ScriptObject/FunctionObject。对象类型与生命周期通过 NativeObjectType 管理。

### 动态库入口

文件名只解决定位，还需要统一的入口。每个库导出固定符号 `FeatherNativeModule`，其开发期接口见 `include/Feather/NativeModule.h`：

```cpp
struct NativeModuleContext {
    Vm& Machine;
    std::istream* Input = nullptr;
    std::ostream* Output = nullptr;
    NativeModuleHost* Host = nullptr;
};
struct NativeModuleDescriptor {
    NativeModuleGuid Id;            // 模块稳定 GUID，不得全零
    const char* Name;               // 例如 "stdio"
    Value (*Create)(const NativeModuleContext&);
};
extern "C" const NativeModuleDescriptor* FeatherNativeModule();
```

宿主打开文件后先查找该符号，核对非零 GUID、声明名与请求的裸名相同，再注册导出并执行可选的初始化；同一宿主已装入的另一个模块若使用相同 GUID，也会被拒绝。GUID 是模块作者维护的稳定身份，同一模块的各个 `NativeObjectType` 都使用它，类型身份由 GUID 与类型名共同组成；模块改名或文件换路径不应顺便更换 GUID。`stdio` 从上下文取得输入/输出流；缺失服务时返回明确错误。描述符通过校验后，宿主在调用 `Create` 前保留库句柄，因为创建过程可能已向 VM 注册类型或回调。只有成功返回的 Host 对象才会进入名称缓存。额外的宿主服务以后扩展上下文版本，模块不得自行假定所有宿主都允许文件 IO。

Native 模块和宿主链接同一配置的 libfeather，并使用匹配的工具链、C++ 运行时和安装头文件。动态链接时，两者共用同一个运行时库。`extern "C"` 只固定导出符号名。入口样例见 [StdIoModule.cpp](modules/stdio/StdIoModule.cpp)，模块构建定义见 [modules/meson.build](modules/meson.build)。

Windows 构建与发行包把 SDL3 动态库放在 `modules/`，供同目录的 `audio.felib.dll` 和 `window.felib.dll` 共用。

各 Native 模块的实现和私有头文件放在 `modules/<模块名>/`。宿主通过通用加载接口传入服务，`stdio` 的流实现位于 `modules/stdio/StdIo.h`。固定长度的缓冲区属于运行时，模块通过 `<Feather/ByteBuffer.h>` 使用它。网络收发、字节码和 VM 间消息都可以独立于 `stdio` 使用缓冲区。

### 原生类及其声明

模块在导出入口一次性注册原生类、成员和可调用的 C++ 实现。类的身份由模块 GUID 和类名确定。下面的 Counter 是可默认构造的普通 C++ 类型。

```cpp
extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypes(Feather::NativeRegistry& Registry) {
    auto Counters = Registry.Class<Counter>("Counter");
    Counters.Method<&Counter::Reset>("Reset");
    Registry.Function("CreateCounter", {Counters.Key.Id, {}}, [Key = Counters.Key](NativeCallFrame& Frame) {
        return Key.In(Frame.Machine()).New();
    });
}
```

`Method<&T::F>` 从成员函数指针推导类型，接受参数名列表或显式的 `NativeSignature`。低层入口接受签名及 `Value(NativeCallFrame&)` 回调。签名包含返回类型、固定形参（可带字面量默认值）和一个可选的同类型尾参。回调期间 `Receiver()` 单独提供接收者，`Arguments()` 保留实际传入的参数，`ArgumentOrDefault(i)` 可以读取默认值。调用结束后帧和参数视图失效。长期持有脚本值须使用 VM 根句柄或登记为 GC 可见成员。

`stdio.Console`、`stdio.IO` 和 `stdio.Paths` 在导出入口中用 `Registry.Class` 注册，静态方法用 `StaticMethod` 绑定。生成声明只需要类名和方法签名。运行时的 `Create` 为当前 VM 设置输入输出流，方法在被调用时通过栈帧取得这些流。模块级常量由 `Registry.Constant` 导出。

Meson 调用 `feather export-native <模块名> <动态库> <输出.fdecl>` 生成声明并安装到原生库旁。编译器优先读取 .fdecl，缺失时可以加载本机可执行的模块，调用导出入口后直接读取注册表。导出阶段无需 VM，也不会创建原生类的实例、调用已绑定的方法或执行模块的 Create。加载动态库本身仍会执行平台的静态初始化。

运行时首次导入模块时，加载器调用同一个导出入口，把注册好的绑定安装到当前 VM，然后执行可选的 `Create(Context)`。模块根对象由注册表生成。需要每个 VM 独立持有资源的模块可以在 Create 中通过 `Context.Machine.ModuleState(ModuleGuid)` 保存状态，成功时返回空值，失败时返回错误。无需初始化的模块可以将描述符中的 Create 设为 nullptr。可分别参见 time 和 audio 模块。

构建时使用 `shared_module`，目标名取 `mathx.felib`，设置空前缀和 `NativeModuleSuffix`，安装位置为 `get_option('bindir') / 'modules'`。发行包使用 `scripts/collect-dist.ps1` 中的模块清单，随 Feather 分发时也要加入该清单。

### 与 Native 交换数组

脚本 `array()` 与宿主 `Vm::CreateArray()` 创建同一种由 VM 管理的数组。Native 代码可以用 `Value::FromScript(Array)` 返回数组，也可以检查传入值的 `IsScriptObject()` 和 `AsScriptObject()->IsArray()` 后直接操作。双方共享同一个数组。

| C++ 接口 | 用途 |
|---|---|
| `SetRaw(index, value)` | 覆盖已有元素并返回写入值，非法下标返回 Error。 |
| `AppendArray(value)` | 追加一个值。 |
| `RemoveArrayAt(index)` | 按零基索引删除，越界返回 `false`。 |
| `GetArrayLength()` | 读取当前元素数量。 |
| `GetArrayElement(index)` / `ExportArrayElements()` | 读取单个元素或导出整个数组的快照。 |

宿主跨 GC 持有数组时使用 `RootHandle`。数组和其中的脚本对象遵守原有的 VM 所有权约束。

## threads

`threads` 是独立的 Native 模块。CLI 通过普通模块搜索路径加载 `threads.felib.dll`（Linux 为 `.so`，macOS 为 `.dylib`）。脚本使用 `import threads;`。每个 worker 在自己的系统线程和 VM 中执行。运行线程模块的嵌入式宿主需要通过 `NativeModuleContext::Host` 提供 worker VM、脚本调用和关闭回调。

| 函数 | 行为 |
|---|---|
| `threads.Start(fn, context)` | 启动 worker，把 Context 作为唯一实参调用脚本函数，返回该 worker 的数字 ID。函数返回后，worker 继续收消息。 |
| `threads.Post(targetId, fn, args)` | 归档参数并将消息放进指定线程的队列。省略 args 表示零个参数，数组按元素展开，其他值作为一个参数。传一个数组参数时，把它放进外层参数数组。返回 true 表示已入队。 |
| `threads.GetMainThread()` | 返回 CLI 入口线程的操作系统线程 ID，可直接作为 Post 的目标。 |
| `threads.Current()` | 返回调用者当前线程的数字 ID。 |
| `threads.Pump(maxMessages)` | 入口线程立即按 FIFO 顺序执行最多指定条数的消息，队列空时立即返回。上限是非负整数，返回实际执行条数。回调失败则返回该 Error，本次派发结束，剩余消息留在队列中。worker 和消息回调内的递归 Pump 返回 Error。 |
| `threads.Join(workerId)` | 入口线程关闭指定 worker 的收件队列，等待已入队的任务完成，并返回第一个执行错误（如有）。 |

线程 ID 是操作系统分配的数字，可以直接作为跨 VM 消息的参数。`Post` 和 `Join` 只查找当前 CLI 线程组中的线程。操作系统可能在线程退出后复用 ID，脚本应在 `Join` 后丢弃该 ID。

目标 VM 在当前调用返回后按队列顺序派发消息。缺少函数所在的脚本模块时，CLI 会尝试加载并初始化，且会核对程序版本。执行函数使用目标 VM 的模块全局变量。入口线程可在主循环中调用 `threads.Pump(maxMessages)` 处理消息，`main` 返回后继续排空队列，CLI 在队列和执行中的消息都完成后退出。worker 初始化失败时关闭该 worker，未被 `Join` 取走的执行错误会在 CLI 退出前报告。

worker 启动时继承创建线程的模块搜索路径，并可导入 `audio` 和 `window`。开窗、播放和事件轮询等操作遵循实际平台与 SDL 后端的线程要求。

### VM 间消息参数

宿主在源 VM 所属线程调用 `SerializeArguments(args)` 获取二进制归档，再把字节交给目标线程。目标线程调用 `DeserializeArguments(bytes)`，按类型标签和原顺序重建实参。脚本对象和数组在目标 VM 中分配，对象编号保留重复引用和循环引用。FTM4 按声明身份编码实例类型、数组元素类型及其嵌套实参。数组在目标 VM 绑定元素描述符，并逐项检查恢复值。接收方在本 VM 解析类型、创建全部对象，再逐字段按实例契约恢复值。返回的脚本对象遵循现有 `RootHandle` 规则。

当前归档支持 null、布尔、byte、number、字符串、脚本对象、数组和 `ByteBuffer`。`ByteBuffer` 记录原生类型 ID 和字节内容。函数及其他原生对象会被拒绝。归档用于运行时消息，格式当前没有长期兼容承诺。

## stdio

`stdio` 是独立的 Native 模块。VM 不自行打开文件，也不创建标准输入输出对象。独立解释器从可执行文件旁的 `modules/` 装载 `stdio.felib.dll`（Linux 为 `.so`），脚本通过 `import stdio;` 取得根对象。嵌入式宿主可构造 `StdIoLibrary(vm, input, output)`，调用 `GetModule()` 并把返回值接入自己的 `import` 回调；根对象、Console/IO、文件句柄都是 `NativeObject`。传入的输入输出流须比这些对象及使用它们的 VM 活得更久。

独立运行程序 `feather` 与 `feathervm` 给模块创建入口提供进程的 `std::cin` 和 `std::cout`。`featherc` 只编译源码，不装载本模块。`GetModule()` 返回一个只读根对象，其 `Console` 与 `IO` 成员分别是控制台和文件对象。本模块不会覆盖已有的 `import`，也不会注入 `Console` 或 `IO` 全局名。

脚本应在顶层写 `import stdio;`。导入绑定存入当前文件模块的私有全局表，函数内可按该模块的全局名访问 `stdio`；这里不依赖闭包。函数外导入必须在调用函数之前执行，独立运行程序的初始化流程满足这一顺序。

### Console

| 调用 | 返回及行为 |
|---|---|
| `stdio.Console.Print(value)` | 写入一个基础值并刷新输出流；成功返回 `null`。 |
| `stdio.Console.PrintLine(value)` | 同上，随后写入 `\n`；成功返回 `null`。 |
| `stdio.Console.InputLine()` | 读取一行，去掉行尾换行；返回 UTF-8 `string`，EOF 抛出 `Error("end of input")`。 |

输出支持 `null`、bool、number、byte 和 string。对象、错误参数个数、输出失败或无效 UTF-8 输入返回 Error 值。number 使用经典 locale 的十进制表示；此显示格式只用于人类阅读，不承诺与 Feather 字面量或文件格式相同。`InputLine` 不打印提示；可先调用 `Print`。

### IO

所有文件以二进制模式打开；路径为 UTF-8 字符串，按进程当前工作目录解析相对路径。首版不设路径沙箱，宿主可选择不安装 `IO`。句柄析构时关闭底层文件；显式关闭后再次使用返回 Error。IO 故障、错误参数或模式不允许的操作均返回 Error 值。

| 调用 | 返回及行为 |
|---|---|
| `stdio.IO.FileHandle.Open(path, mode)` 或 `stdio.IO.OpenFile(path, mode)` | 返回文件句柄；模式为 `r`、`w`、`a`、`r+`、`w+`、`a+`。`w` 截断，`a` 追加，`+` 同时允许读写。 |
| `f.Close()` | 关闭成功返回 `true`。 |
| `f.Seek(offset, origin)` | `origin` 为 `start`、`current`、`end`；返回移动后的字节位置。 |
| `f.Tell()` | 返回当前字节位置。 |
| `f.Read(count)` | 最多读取 `count` 字节，返回 `ByteBuffer`；EOF 返回空缓冲区。单次 `count` 不超过 16 MiB。 |
| `f.WriteText(text)`、`f.WriteBytes(buffer)`、`f.WriteByte(value)` | 分别写入 UTF-8 字符串、ByteBuffer 或单个 byte，返回写入的字节数。 |
| `f.IsOpen()`、`f.Flush()` | 查询打开状态，或刷新可写文件。刷新成功返回 true。 |
| `f.IsEof()` | 查看可读句柄的下一字节，保留文件位置。 |
| `f.ReadLine(): string` | 去除行尾 CRLF 或 LF，保留无换行符的最后一行。EOF 抛出 `Error("end of file")`。 |

`offset`、`count` 和位置是整数，精确表示范围为双精度数值的 ±(2^53−1)；`count` 非负。读写共享一个文件位置；同一个 `+` 句柄在读写方向之间切换时，先调用 `Seek`。`Read` 不将任意二进制数据误作 UTF-8 字符串，也不会在 EOF 自动关闭句柄。

`ByteBuffer.Length` 是字节数；`ByteBuffer.Get(index)` 返回 0–255 的 byte 类型值；`ByteBuffer.ToString()` 在全部字节合法 UTF-8 时返回 string，否则返回 Error。脚本可通过以下方法修改或复制缓冲区。

| 方法 | 语义 |
| --- | --- |
| `Set(index: number, value: byte 或 number) → void` | 写入一个 0 到 255 的整数。 |
| `Fill(value, offset = 0, length = -1) → void` | 从 offset 开始写入同一字节。 |
| `CopyFrom(source: ByteBuffer, dstOffset = 0, srcOffset = 0, length = -1) → void` | 从源区间拷贝字节，支持同一缓冲区重叠。 |
| `Slice(offset, length = -1) → ByteBuffer` | 分配独立的字节副本。 |

偏移和长度须为整数。长度 -1 表示取到源末尾（Fill 取到缓冲区末尾）。越界、非法字节值和错误参数类型会产生 Error。需要把任意文件内容交给宿主时，直接传递这个宿主对象；跨 VM 使用仍由宿主代理边界决定。

用 `StdIoLibrary(Vm&, input, output)` 构造时，模块、Console/IO 命名空间、方法及资源对象均绑定到当前 VM；类型注册管理对象身份与生命周期。ByteBuffer 是固定长度可写的二进制数据，文件句柄应显式关闭。

byte 控制台输出为十进制 0～255，不作为字符打印。IO 的整数参数接受 byte 或符合原范围要求的 number；`f.WriteByte(byte(255))` 恰写一个 0xFF 字节。`Get` 同时支持 byte/number 索引。

路径参数使用 UTF-8，不允许空路径或内嵌 NUL。以下方法位于 `stdio.IO`，系统调用失败会产生 Error。

| 调用 | 返回及行为 |
|---|---|
| `ReadAllBytes(path)` / `ReadAllText(path)` | 读取整个文件，分别返回 ByteBuffer、经验证的 UTF-8 string。保留原始换行、BOM 和 NUL。 |
| `WriteAllBytes(path, buffer)` / `WriteAllText(path, text)` | 创建或截断文件，写入全部内容，关闭成功后返回 true。 |
| `Exists(path)` / `Stat(path)` | Exists 检查目录项（含悬空符号链接）。Stat 对缺失路径产生 Error，否则返回只读的 `stdio.IO.FileStat`。`Exists`、`IsFile`、`IsDirectory`、`IsSymlink` 为 bool，`Size` 为 number，`ModifiedTime` 为 Unix 秒数或 null。文件大小以字节计，其他类型为 0。类型、大小和 Unix 修改时间（秒）取自链接目标，悬空链接的时间为 null。 |
| `ListDir(path): Array<string>` / `TempDir()` | 分别返回直接子项的 UTF-8 名称数组（顺序未指定）和系统临时目录的 UTF-8 路径。 |
| `CreateDirectories(path)` | 递归创建目录，目标目录已存在时也返回 true。 |
| `CopyFile(source, destination, overwrite = false)` | 复制文件，默认在目标已存在时产生 Error。成功返回 true。 |
| `Rename(source, destination)` | 在同一文件系统内重命名，可替换已有普通文件。成功返回 true。 |
| `RemoveFile(path)` / `RemoveDirectory(path)` / `RemoveAll(path)` | 前两者分别删除文件或空目录，成功返回 true，缺失时产生 Error。RemoveAll 递归删除，缺失时返回 false。 |

`stdio.Console.PrintError(value)` 和 `PrintErrorLine(value)` 将基本值输出到标准错误流并刷新。后者追加换行，两者成功时返回 null。

### stdio.Paths

路径采用 UTF-8 和当前平台的路径语法。Windows 支持盘符、UNC 及两种目录分隔符。空路径、内嵌 NUL 和文件系统错误产生 Error。

| 调用 | 语义 |
|---|---|
| `Join(first, second, ...parts)` | 按顺序拼接至少两段，遵循平台的路径追加规则。后续绝对路径可以替换此前的路径。 |
| `Normalize(path)` | 纯词法处理分隔符、`.` 和 `..`。 |
| `Parent(path)` / `FileName(path)` | 返回父路径或最后一个文件名分量。以目录分隔符结尾的普通路径，其文件名为空串。 |
| `Stem(path)` / `Extension(path)` | 遵循 `std::filesystem::path::stem()` 和 `extension()`。扩展名包含最后的点，`a.tar.gz` 返回 `.gz`，`.profile` 返回空串，`a.` 返回 `.`。 |
| `IsAbsolute(path)` | 返回 bool。Windows 的 `C:foo` 属于盘符相对路径。 |
| `Relative(path, base)` | 返回从 base 到 path 的词法相对路径，两者可尚未创建。同一路径返回 `.`，不兼容的根产生 Error。 |
| `RealPath(path)` | 访问磁盘，解析符号链接，返回已有目标的规范绝对路径。目标缺失产生 Error。 |

## json

`json.Parse(text)` 返回 null、bool、number、UTF-8 string、Array 或普通 object。数组和对象保留各自类型，包括空容器。解析器支持 Unicode 代理对转义，拒绝非法 JSON、重复对象键和超出有限 number 范围的数值。

`json.GetOrDefault(value,key,fallback = null)` 读取普通 JSON 对象的字符串键。只在键不存在时返回 fallback，显式 null、false 和 0 保持原值。数组、脚本类和原生类型不能作为对象传入。

`json.Stringify(value, indent = 0)` 返回 UTF-8 JSON 文本。零缩进采用紧凑格式，正整数指定每层空格数。byte 编码为整数。对象仅编码自身存储的字符串键，数组按索引顺序编码。循环引用、非有限数、非字符串对象键、函数和原生对象产生 Error。重复引用同一非循环对象会分别编码。解析和编码采用协议库的 64 层嵌套限制。

## os

| 调用 | 语义 |
|---|---|
| `Args(): Array<string>` | 返回当前 VM 启动参数的字符串数组副本，不含程序名和脚本路径。 |
| `GetEnv(name: string): string` | 返回进程环境变量的 UTF-8 值；缺失或值为空时返回空字符串。 |
| `HasEnv(name: string): bool` | 变量存在时返回 true，包括值为空字符串的情况。 |
| `SetEnv(name, value)` / `UnsetEnv(name)` | 设置或删除进程环境变量，成功返回 true。变量名必须非空且不含等号。 |
| `Cwd()` / `SetCwd(path)` | 读取或更改进程当前目录，设置成功返回 true。 |
| `Platform()` / `Arch()` | 平台标识包括 `windows`、`linux`、`macos`。架构标识包括 `x64`、`arm64`、`x86`、`arm`。 |
| `SetExitCode(code)` / `GetExitCode()` | 设置或读取 VM 的有符号整数退出码，初始值为 0。设置成功返回 true，脚本继续执行。 |

`feather run main.fe -- arg1 arg2`、`feather run main.fbc -- arg1 arg2` 和 `feathervm main.fbc -- arg1 arg2` 都向脚本传入两个参数。普通参数可省略分隔符，传递以 `--` 开头的参数时须先给出分隔符。嵌入宿主可通过 `Vm::SetScriptArgs` 设置参数，使用 `Vm::GetScriptArgs`、`Vm::SetExitCode` 和 `Vm::GetExitCode` 访问同一状态。CLI 正常完成时返回设置的退出码，运行失败沿用原有错误退出码。

## process

`process.Run(executable: string, args: Array<string> = null, options = null): process.ProcessResult` 同步执行命令名或可执行文件路径。参数以字符串数组逐项传递，空格和引号属于参数内容。Windows 使用 CreateProcessW，POSIX 使用 fork/execvp。标准输入为 EOF。

`options.HideWindow: bool` 默认为 `false`。设为 `true` 时 Windows 控制台子程序以无控制台模式启动，POSIX 忽略该值。`options.Cwd` 指定子进程工作目录。`options.Env` 是字符串键值对象，在继承的进程环境上追加或覆盖变量。执行完成后返回只读的 `process.ProcessResult`，其中 `ExitCode` 为 number，`Stdout` 和 `Stderr` 为 string。两个输出流并发读取，分别保留原始 UTF-8 文本。子进程的非零退出码保留在结果中。启动失败、参数类型错误或输出包含非法 UTF-8 时产生 Error。POSIX 信号终止记作 128 加信号编号。

## math

`import math;` 导入数学常量、函数和随机生成器。除分类函数外，以下函数的参数和结果均为 number。

| 模块成员 | 签名 | 结果与边界 |
|---|---|---|
| 数学常量 | `Pi`、`E`、`Tau` | number，分别为 π、自然对数的底和 2π。 |
| 基础运算 | `Abs(x)`、`Sign(x)`、`Floor(x)`、`Ceil(x)`、`Round(x)`、`Trunc(x)` | Round 在半整数处向远离零的方向取整。Sign 返回 −1、0、1 或 NaN。 |
| 区间 | `Min(a,b)`、`Max(a,b)`、`Clamp(x,min,max)`、`Lerp(a,b,t)` | Min/Max 仅一端为 NaN 时返回另一端。Clamp 使用闭区间，反序报 Error。Lerp 允许外推。Clamp/Lerp 传播 NaN。 |
| 幂与对数 | `Sqrt(x)`、`Cbrt(x)`、`Pow(x,y)`、`Exp(x)`、`Log(x)`、`Log2(x)`、`Log10(x)`、`Hypot(x,y)` | Log 为自然对数。浮点定义域错误可产生 NaN，溢出可产生无穷。 |
| 三角与角度 | `Sin(x)`、`Cos(x)`、`Tan(x)`、`Asin(x)`、`Acos(x)`、`Atan(x)`、`Atan2(y,x)`、`Radians(deg)`、`Degrees(rad)` | 三角函数使用弧度。Atan2 的首个参数为 y。 |
| 浮点分类 | `IsNaN(x)`、`IsInfinite(x)`、`IsFinite(x)` | 返回 bool。 |

### 向量、四元数与矩阵

这些原生值对象的分量属性只读，变换和算术方法返回新实例。角度以弧度计。

| 类型 | 工厂及实例成员 |
| --- | --- |
| `Vec2 / Vec3 / Vec4` | `Create(x=0, y=0[, z=0[, w=0]])`、`Zero()`、`One()`。按维数公开 X、Y、Z、W。共有 `Add(other)`、`Sub(other)`、分量乘 `Mul(other)`、`Scale(s)`、`Dot(other)`、`Length()`、`LengthSquared()`、`Normalize()`、`Lerp(other,t)`、`ToArray() → Array<number>`。Vec2 和 Vec3 另有 `Distance(other)`，Vec3 还提供 `UnitX/Y/Z()` 和 `Cross(other)`。 |
| `Quat` | `Create(x=0,y=0,z=0,w=1)`、`Identity()`、`FromAxisAngle(axis: Vec3,radians)`、`FromEuler(pitch,yaw,roll)`。只读 X、Y、Z、W。提供 `Mul(other)`、`Normalize()`、`Conjugate()`、`Inverse()`、`Slerp(other,t)`、`RotateVec3(v) → Vec3`、`ToMat4() → Mat4`。欧拉旋转依次应用绕 Z 的 roll、绕 X 的 pitch 和绕 Y 的 yaw。 |
| `Mat4` 工厂 | `Identity()`、`FromArray(values)`（16 项）、`Translate(v)`、`Scale(v)`、`RotateX/Y/Z(radians)`、`RotateAxis(axis,radians)`、`TRS(position,rotation,scale)`、`LookAt(eye,target,up)`、`Perspective(fovYRadians,aspect,near,far)`、`Ortho(left,right,bottom,top,near,far)`。 |
| `Mat4` 实例 | `Mul(other)`、`Transpose()`、`Inverse()` 返回 Mat4，不可逆产生 Error。`TransformPoint(v)` 使用 w=1 并作透视除法，`TransformDirection(v)` 使用 w=0，两者返回 Vec3。`TransformVec4(v)` 保留齐次分量。`Get(row,col)` 使用从零开始的行列号，`ToArray() → Array<number>` 返回独立数组。 |

矩阵采用列主序、列向量和右手坐标系，数组索引为 `4 * col + row`。平移在索引 12 到 14，`A.Mul(B)` 先作用 B，TRS 先缩放、后旋转、最后平移。LookAt 将前方映射到相机的负 Z。Perspective 和 Ortho 将近平面和远平面分别映射到 NDC 的 −1 和 +1。`device.SetUniform(mat4Uniform, matrix.ToArray())` 直接上传列主序数据，使用 0 到 1 深度范围的渲染管线需另行转换投影深度。

### math.Random

`math.Random.NextFloat()` 等静态方法使用当前 VM 的默认生成器。原生类由工厂创建，且类上的实例方法名和静态方法名共用命名空间。通过 `var r = math.Random.Create(42);` 创建独立实例，然后调用 `r.NextFloat()`。除 Create 外，表中的方法两种入口均可调用。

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

固定种子经 SplitMix64 扩展为 xoshiro256** 的四个状态字。相同种子与调用顺序在各平台上产生相同序列。种子 1 的第一个 NextFloat 为 `0.7029218331588505`。

## time

`time` 是独立 Native 模块。VM 正常执行不主动等待；显式 idle 支持协作式等待；脚本通过
`import time;` 显式取得模块。模块使用固定 GUID，Native 类型名在该
GUID 下唯一。

所有时长和时间点均使用 `number` 表示秒，可包含小数。要求时长和 deadline 为有限
非负数；参数数量或类型错误返回 Error。

| 调用 | 返回及行为 |
|---|---|
| `time.Monotonic()` | 返回单调时钟时间点。只允许在当前运行会话中求差或作为 `SleepUntil` 的 deadline。 |
| `time.UnixTime()` | 返回 Unix epoch 起经过的秒数。系统校时可能使其跳变，不应用于帧 delta。 |
| `time.Sleep(seconds)` | 在当前 VM 线程进入协作式 idle；成功返回 `null`。`0` 是有效时长。 |
| `time.SleepUntil(deadline)` | 阻塞到单调时钟到达 deadline；deadline 已过则给一次零时间 idle 机会。 |
| `time.CreateClock()` | 创建一个 `Clock` NativeObject，并以当前单调时间为基准。 |
| `clock.Tick()` | 返回距该 Clock 上次创建、重置或 Tick 经过的秒数，并更新基准。 |
| `clock.Reset()` | 把 Clock 基准重置到当前单调时间，返回 `null`。 |

`Sleep` 和 `SleepUntil` 会派发已注册的 VM idle 服务（如 network 接收回调），不创建线程，也不自动处理窗口事件。需要在等待期间响应窗口
事件时应使用 `Window.WaitEvent`；帧率、固定时间步、最大 delta、FPS 统计和任务调度
均由脚本框架实现。

### 日历与 ISO 8601

| 签名 | 结果与边界 |
|---|---|
| `ToUtc(unixSeconds)`、`ToLocal(unixSeconds)` | 返回只读的 `time.DateTime`，各日历字段均为 number。Unix 秒可以为负。日期与格式化操作先舍入到最近毫秒，正好半毫秒时取较晚时刻。 |
| `FromUtc(year,month,day,hour=0,minute=0,second=0,millisecond=0)`、`FromLocal(year,month,day,hour=0,minute=0,second=0,millisecond=0)` | 返回带小数的 Unix 秒。参数须为整数，按公历严格校验。夏令时跳过的本地时间报 Error，回拨时重复的时间取较早时刻。 |
| `LocalOffsetSeconds(unixSeconds = null)` | 返回当地墙钟相对 UTC 的有符号秒数，含该时刻的夏令时。null 或省略时使用宿主当前 Unix 时间。 |
| `FormatIso8601(unixSeconds, utc = true)` | 输出 `YYYY-MM-DDTHH:mm:ss`，非零毫秒追加 `.mmm`。UTC 追加 Z，本地追加 ±HH:MM。历史偏移含零散秒且无法用整分钟表示时返回 Error。 |
| `ParseIso8601(text)` | 接受上述日期时间、可选的小数秒及必需的 Z、z 或 ±HH:MM。偏移小时 00..23、分钟 00..59。返回 Unix 秒并保留 number 精度允许的小数。无效日期、缺失时区和多余字符均报 Error。 |

日历对象包含 `Year`（1..9999）、`Month`（1..12）、`Day`（1..当月天数）、`Hour`（0..23）、`Minute` 和 `Second`（0..59）、`Millisecond`（0..999）、`DayOfWeek`（周日为 0，周六为 6）、`DayOfYear`（1..365 或 366）、`OffsetSeconds`（UTC 为 0）。本地转换使用宿主时区规则。非有限时间戳、越出支持年份和不可表示的本地日期产生 Error。

## text

| 调用 | 返回及行为 |
|---|---|
| `text.Format(template, ...values)` | 返回 string。`{}` 依次取值，`{0}` 等显式索引不推进顺序位置，`{{` 和 `}}` 产生字面花括号。支持 null、bool、byte、number、string。非法占位符或缺少参数产生 Error。 |
| `text.FormatNumber(value, precision = -1)` | 默认输出可往返的最短表示。0..100 指定小数位数，使用小数点且与区域设置无关。 |
| `text.FormatInt(value, radix = 10)` | 将 ±(2^53−1) 范围内的整数转为 2..36 进制的小写字符串，保留负号，无进制前缀。 |

`import text;` 提供按 Unicode 码点处理 UTF-8 字符串的接口。

- `Length(value)` 返回码点数。
- `Slice(value, start, count)` 按零基码点索引截取。起点和长度须为非负整数，越界返回 Error。
- `Before(value, delimiter)` 和 `After(value, delimiter)` 取第一次匹配的非空分隔符之前或之后的文本。无匹配时分别返回原字符串和空字符串。

## network

`import network;` 获取可选 Native 模块。Windows 使用 Winsock 2.2，Linux/macOS 使用 POSIX socket，共享脚本 API。所有 socket 始终非阻塞，不启动后台线程。模块仅提供 TCP/UDP；不提供消息分帧、HTTP、TLS 或可靠 UDP。

### 接口

成功的配置操作返回 null，错误返回普通 Error。所有整数参数都接受符合范围的 number/byte。

| 调用 | 行为 |
|---|---|
| CreateTcp(family = "ipv4") / CreateUdp(family = "ipv4") | 创建 socket；family 为 ipv4 或 ipv6，IPv6 为 v6-only。 |
| Bind(socket, address, port) | 绑定数值 IP；port 为 0～65535，0 由系统分配。 |
| Listen(socket, backlog = 16) | 已绑定 TCP 开始监听，backlog 为 1～1024。 |
| Accept(listener) | 返回新的已连接 TCP socket；无连接返回 null。 |
| Connect(socket, address, port) | 启动 TCP 连接；true 完成、false 仍在连接，失败返回 Error 并关闭 socket。 |
| FinishConnect(socket) | 非阻塞查询连接结果；true 完成、false 仍待定、Error 失败并关闭。 |
| Poll(socket, read, write, timeoutMs = 0) | 至少选择一个方向，等待 0～60000 整数毫秒；返回只读的 `network.PollResult`，其 Readable、Writable、TimedOut 为 bool。就绪也可能意味着 EOF/错误，需执行操作确认。不会派发接收回调。 |
| Send(socket, data, offset = 0, count = 剩余长度) | TCP 发送，返回实际发送字节数；-1 表示 would-block。必须按返回数量推进偏移，不能假定一次发完。空数据返回 0。 |
| Receive(socket, maxBytes = 65536) | TCP 读取最多指定正数字节，返回 ByteBuffer；null 为 would-block，空 ByteBuffer 为 EOF。TCP 是字节流，返回值不代表完整应用消息。 |
| SendTo(socket, data, address, port) | UDP 发送一个数据报；返回字节数或 -1（would-block），空数据报成功返回 0。 |
| ReceiveFrom(socket, maxBytes = 65507) | 返回只读的 `network.Datagram`，含 Data: ByteBuffer、Address: string 和 Port: number；null 表示 would-block。maxBytes 可以为 0，以接收空数据报。 |
| OnReceive(socket, callback) | 注册接收回调，callback(event)；null 注销。TCP 必须已连接且未读到 EOF，UDP 必须先 Bind。 |
| ShutdownWrite(socket) | TCP 半关闭发送方向，保留接收，重复调用安全。 |
| Close(socket) | 关闭并注销接收回调，重复调用安全。 |
| LocalAddress(socket) / PeerAddress(socket) | 返回只读的 `network.Endpoint`，含 Address: string 和 Port: number；PeerAddress 仅限已连接 TCP。 |
| Resolve(host, family = "ipv4") | 显式同步系统地址解析，返回该地址族的首个数值 IP。可能阻塞，不在游戏关键循环内调用。 |
| Buffer(...parts) | 拼接 byte、string 或 ByteBuffer，得到固定长度的 ByteBuffer；无参数得到空缓冲区。 |

Send/SendTo 接受 byte、string（原始 UTF-8 字节）或现有 ByteBuffer；缓冲区的 Length/Get/ToString 与 stdio 相同，可在两模块间直接传递。普通收发和 Bind/Connect 只接受数值 IP，不隐式解析域名。IPv6 暂不支持带 scope ID 的地址。

UDP 最大载荷 65507 字节。超过接收上限或发生系统级截断时，整个数据报被消费并丢弃，返回明确 Error，绝不把前缀伪装成完整数据。下一次接收处理下一数据报。UDP 没有 EOF，空数据报仍返回包含空 Data 的对象。TCP 的硬收发故障关闭该 socket；UDP 操作错误通常保留 socket 以便继续使用。参数错误不自动关闭 socket。

### Sleep 驱动的回调

注册后由 VM idle 服务在 `time.Sleep` / `SleepUntil` 期间同线程派发，无需手动 Update。回调事件：

- `Kind == "data"`：包含 Socket 和 Data；UDP 还包含 Address、Port。TCP 一次回调只有当前读到的字节片段。
- `Kind == "eof"`：包含 Socket，TCP 对端结束发送；自动注销接收，仍可发送或 Close。
- `Kind == "error"`：包含 Socket 和 Error，自动注销接收；TCP 硬故障同时关闭。
- 主动 Close 直接注销，不额外排队触发 close 回调。

OnReceive 启用期间，Receive/ReceiveFrom 返回 Error，避免竞争读取。可以在回调中关闭、注销或替换回调；当前调用安全完成，新回调从下一事件起生效。回调返回 Error 时原值由 Sleep 返回并中止本轮，未被替换的失败回调自动注销。VM/C++ 故障以 IdleCallbackFault 向上传播；指令预算仍由外层调用共享。

每次网络 idle 服务最多派发一个事件，在 socket 间轮转。VM 每次 idle 最多调用 256 次服务并遵守单调截止时间。Sleep(0) 只有一个服务调用机会，不保证调用所有模块，也不保证数据已经到达。无事件时 VM 真实等待最多 5 ms 后重新检查，不忙轮询；回调耗时计入 sleep，已运行的回调不能被时间预算抢占。嵌套 sleep 只等待、不递归派发。回调中的长计算或阻塞 Native 调用仍可能造成超时。

回调保存在 socket 的 GC 可见成员中，派发时还临时固定回调和事件。模块只弱引用已订阅 socket；脚本或宿主必须保留 socket 的引用，丢弃最后引用将关闭它。回调注册不使 socket 永久存活。回调可使用全局函数，也可用 `@[state]{ ... }` 按值显式捕获局部状态，或用 delegate 绑定接收者和上下文。

### 生命周期、权限和边界

默认每个 network 实例最多 256 个打开的 socket，单次缓冲区/传输最多 1 MiB；宿主 NetworkLimits 可配置，最大为 65536 个 socket / 16 MiB，UDP 仍受协议载荷上限约束。这些是 Native 资源的显式上限，不能冒充 VM 的全局内存统计。网络记录对象、脚本回调继续受现有对象与指令限制。

Close 与对象销毁均释放句柄；Winsock 初始化由实例共享状态持有，最后相关资源释放后配对清理。POSIX 使用 MSG_NOSIGNAL（Linux）或 SO_NOSIGPIPE（macOS），不会修改进程全局 SIGPIPE 策略。socket 设为不可继承/close-on-exec。

项目的 Native 模块不是权限沙箱。向脚本暴露 network 即授予网络能力，沿用宿主决定允许导入哪些模块的机制；CLI 的模块搜索路径中存在 network 时允许显式 import。构建可用 `-Dbuild_modules=false` 跳过所有随附模块；此选项不会删除安装目录中以前留下的库，部署时也应排除旧库。受限宿主应拒绝该导入，不应把路径搜索当作访问控制。模块不会自行联网或解析域名；所有操作由脚本显式发起。

Socket 和 idle 注册属于进程内资源，由模块负责关闭和释放；网络数据使用共享的 ByteBuffer 实现。

### 示例和验证

`tests/fixtures/network-tcp.fe`、`network-udp.fe` 是同进程回环 echo 示例，分别输出 255，以及 0、255：
`build/feather.exe run tests/fixtures/network-udp.fe`。

正式测试在 tests/Network.cpp 和 tests/Idle.cpp。全部网络测试仅绑定 127.0.0.1/::1，不访问第三方服务。Windows 已实际构建运行；Linux/macOS 分支采用对应系统接口，但本环境没有进行实际运行或交叉编译。

平台边界参考：[Winsock recvfrom](https://learn.microsoft.com/en-us/windows/win32/api/winsock/nf-winsock-recvfrom)、[POSIX recvmsg](https://man7.org/linux/man-pages/man3/recvmsg.3p.html)、[Apple socket SIGPIPE](https://developer.apple.com/library/archive/documentation/NetworkingInternetWeb/Conceptual/NetworkingOverview/CommonPitfalls/CommonPitfalls.html)。

## audio

`import audio;` 使用 SDL3 在默认设备上播放 WAV 和 Ogg Opus。构建默认包含该模块，可通过 `-Dbuild_modules=false` 一并关闭随附模块。路径为 UTF-8。打开时解码整个文件，输入和解码后的音频分别限制为 128 MiB。

| 接口 | 行为 |
|---|---|
| `audio.Open(path)` | 打开声音，返回声音对象。它的只读属性 `Duration` 以秒计。 |
| `sound.Loop` | 读写布尔值，默认 false。开启后由 SDL 音频线程连续循环，不依赖脚本线程让出时间。关闭后播完当前一轮。暂停、定位和停止保留此设置。 |
| `sound.Play()` | 播放或从暂停处恢复。自然播完后再次播放会从头开始。 |
| `sound.Pause()` | 暂停并保留当前播放位置。 |
| `sound.Seek(seconds)` | 跳到指定秒数，保留正在播放或暂停状态。 |
| `sound.Stop()` | 停止并将位置重置为开头。 |
| `sound.Close()` | 释放音频数据、设备和回调。 |

把可调用值赋给声音对象的 `OnPlay`、`OnPaused`、`OnStoped` 或 `OnFinished`。每个回调接收声音对象作为一个实参。赋值 `null` 可清除回调。兼容拼写为 `onPlay` 和 `OnStopped`。显式播放、暂停和停止在状态改变时同步通知。每次循环接回开头不触发 OnFinished 或 OnPlay。自然结束通过 VM 空闲服务通知，脚本可用 `time.Sleep` 派发。保留声音对象即可保持播放和回调有效。

```feather
import audio;
import time;
import stdio;

def main() {
    var sound = audio.Open("music.opus");
    if (sound is Error) { return sound; }
    var tag = "播放结束";
    sound.OnFinished = @[tag](s) {
        stdio.Console.PrintLine(tag);
    };
    var result = sound.Play();
    if (result is Error) { return result; }
    time.Sleep(sound.Duration + 0.2);
    return sound.Close();
}
```

## window

`window.Create(config = null) -> window.Window` 在视频主线程创建窗口。配置对象中各字段均可省略。默认值为 `Title = "Feather"`、`Width = 1280`、`Height = 720`、`Resizable = true`、`Fullscreen = false`、`HighDpi = true`、`Hidden = false`。设置 `Hidden = true` 会在创建时隐藏窗口，可用于后台 GPU 测试和离屏截图。尺寸单位为逻辑窗口坐标，取正整数。

| Window 实例方法 | 行为 |
|---|---|
| `IsOpen() -> bool`、`Close() -> void` | 关闭释放窗口，可重复关闭。 |
| `GetMetrics() -> window.WindowMetrics` | 返回只读快照，`Minimized` 为 bool，其余字段为 number：`WindowWidth`、`WindowHeight`、`PixelWidth`、`PixelHeight`、`PixelDensity`、`DisplayScale`、`Minimized`。关闭后尺寸和缩放为零。 |
| `SetTitle(title)`、`SetSize(width, height)`、`SetFullscreen(enabled)`、`SetResizable(enabled)` | 更新标题、逻辑尺寸、全屏和可调整大小状态。窗口系统可能异步应用调整，可在 Resize 后重读指标。 |
| `PollEvent() -> window.WindowEvent`、`WaitEvent(timeoutMs: number = -1) -> window.WindowEvent` | 返回此窗口的下一个事件对象。队列为空时 Poll 返回 null。Wait 接受整数毫秒，-1 无限等待，0 轮询，超时返回 null。 |
| `CaptureMouse(captured)`、`SetCursorVisible(visible)`、`SetCursor(cursor)` | 捕获鼠标、切换光标可见性或设置系统光标样式（`window.Window.Cursor` 枚举：`Default`、`Text`、`Wait`、`Crosshair`、`Progress`、`Pointer`、`Move`、`NotAllowed`、`ResizeNWSE`、`ResizeNESW`、`ResizeEW`、`ResizeNS`）。 |
| `StartTextInput()`、`StopTextInput()`、`SetTextInputArea(x, y, width, height, cursor = 0)` | 启停此窗口的文本输入，并设置 IME 候选框的输入矩形和光标偏移。 |
| `GetClipboardText() -> string`、`SetClipboardText(text)` | 读取或写入系统剪贴板的 UTF-8 文本。 |
| `ShowMessageBox(title: string, message: string, kind: string = "info") → void` | 同步显示消息框。实例方法使用当前窗口作为父窗口，同签名的模块函数 `window.ShowMessageBox` 无父窗口。类型可取 `info`、`warning`、`error`。 |
| `OpenFileDialog(filters = null, defaultLocation = "", allowMany = false) -> number`、`SaveFileDialog(filters = null, defaultLocation = "") -> number`、`OpenFolderDialog(defaultLocation = "", allowMany = false) -> number` | 异步打开系统原生文件或目录选择框，返回请求 ID；结果以 `FileDialogEvent` 投递到事件队列。`filters` 为 `{ Name, Pattern }` 对象数组。 |
| `Wake()` / `window.Wake()` / `window.WaitEvents(timeoutMs = -1) -> bool` | 线程安全地唤醒主循环；`window.WaitEvents` 等待任意已打开窗口的事件或唤醒通知，用于多窗口事件循环。 |

设置方法均返回 void。窗口操作和事件泵应在视频主线程执行。关闭后仅可查询指标、查询打开状态或重复关闭。

所有事件都继承或直接使用 `window.WindowEvent`。只读属性 `Type` 的类型为名义枚举 `window.WindowEvent.Kind`。例如，退出请求可用 `ev.Type == window.WindowEvent.Kind.Quit` 判断。覆盖全部成员的 `select (ev.Type)` 表达式可省略 default。

| 事件的 `Type` | 附带字段与语义 |
|---|---|
| Quit | 系统请求退出时分发给所有窗口，单个窗口的关闭请求只发给该窗口。脚本决定何时 Close。 |
| Resize | `ResizeEvent.Metrics: WindowMetrics` 为处理尺寸、像素密度、显示缩放或最小化状态变化时取得的指标。 |
| KeyDown、KeyUp | `KeyEvent.Key: string` 为 SDL 键名，`Repeat`、`Ctrl`、`Shift`、`Alt`、`Super` 为 bool。 |
| TextInput | `TextInputEvent.Text: string` 为已提交的 UTF-8 文本。 |
| TextEditing | `TextEditingEvent` 包含 IME 预编辑串 `Text` 及选区 `Start`、`Length`。 |
| MouseMove | `X`、`Y` 为窗口逻辑坐标，`DeltaX`、`DeltaY` 为相对移动量。 |
| MouseDown、MouseUp | `X`、`Y`、`Button`、`Clicks`。按钮编号 1、2、3 分别为左、中、右键，`Clicks` 为连击次数。 |
| MouseWheel | `X`、`Y` 为鼠标位置，`DeltaX`、`DeltaY` 为滚轮量，正方向为右和上。 |
| FocusGained、FocusLost | 键盘焦点进入或离开此窗口。 |
| DropFile | `DropFileEvent` 包含拖入的文件路径 `Path` 及落点 `X`、`Y`。 |
| FileDialog | `FileDialogEvent` 包含 `RequestId`、`Error`（无错为空串）及 `GetPaths() -> Array<string>`（取消时为空数组）。 |
| Wake | 由 `Wake()` 投递的唤醒事件，使用基类 `WindowEvent`。 |

鼠标事件均为 `window.MouseEvent`，五个字段均为 number。所有事件字段均为只读。检查 `ev is window.MouseEvent` 后，可用 `(ev as window.MouseEvent).X` 读取逻辑坐标。

原生消费者使用 [WindowSurface.hpp](modules/WindowSurface.hpp)，从已加载的 `window.felib` 显式解析 `FeatherGetWindowSurfaceV1`，传入 Feather 值地址、快照地址和缓冲区大小。返回 1 表示查询成功。快照包含平台、借用的句柄、指标、打开状态及版本号。Win32/Cocoa 的 Window 为 HWND/NSWindow*，X11 为 Display* 与 XID，Wayland 为 wl_display* 与 wl_surface*。无原生表面的驱动返回 Unknown 和零句柄。应持有窗口对象并在视频线程使用句柄。关闭后句柄归零。相邻查询的版本不同表示表面状态发生变化。

## render

`window` 与 `render` 组成统一图形栈：前者管理窗口和输入，后者通过 `render.Device.Create(w, config)` 在该窗口绘制。内置文本绘制使用的 quad shader 源码和预编译头文件位于 `modules/render/`。Meson 根据原生注册信息生成 `render.fdecl`。路径参数使用 UTF-8。资源加载和解码可以在打开设备之前执行。以下属性均为只读。

### 设备与绘制

| 类 | 工厂、方法与属性 |
|---|---|
| `Device` | `Create(win=null, config=null)`、`IsOpen()`、`Close()`、`GetBackend()`、`GetCapabilities() → render.Capabilities`、`GetStats() → render.RenderStats`、`GetSize() → render.Size`（只读数值 Width、Height）、`Resize(width, height)`。帧内依序调用 `BeginFrame()`、一组或多组 `BeginPass(target=null, clear=null)` / `EndPass()`、`EndFrame()`。 |
| `Device` 的 pass 方法 | `SetViewport(x,y,width,height)`、`SetViewTransform(view=null,projection=null)`、`SetTransform(model=null)`、`SetScissor(x,y=null,width=null,height=null)`（传 null 清除）、`SetPipeline(pipeline)`、`SetVertexBuffer(vb,startVertex=0,vertexCount=-1)`、`SetIndexBuffer(ib,firstIndex=0,indexCount=-1)`、`SetTexture(stage,uniform,texture)`、`SetUniform(uniform,data)`、`Draw()`、`DrawText(font,text,x,y,size,color=null)`、`DrawInstanced(instanceCount,stride,instanceBytes)`。 |
| `VertexLayout` | `Create(attributes)`，属性为 `Stride` 和 `AttributeCount`。每项指定 `Semantic`、`Type`、`Count`（1–4），可加 `Normalized`、`AsInt`。类型支持 Float、Uint8、Int16、Half。语义支持 Position、Normal、Tangent、Bitangent、Color0–3、Indices、Weight 和 TexCoord0–7。 |
| `VertexBuffer` | `Create(device,layout,data,isDynamic=false)`、`Update(startVertex,data,srcOffset=0,byteLength=-1)`。传入 ByteBuffer，动态缓冲区也可传入字节长度。 |
| `IndexBuffer` | `Create(device,data,is32Bit=false,isDynamic=false)`、`Update(startIndex,data,srcOffset=0,byteLength=-1)`。无符号索引默认为 16 位。两个缓冲区类都有 `Count`、`ByteLength`、`IsDynamic`，只有动态缓冲区可更新。源偏移和长度以字节计，均须按顶点步长或索引宽度对齐。-1 表示读到源末尾。源与目标都须在界内，长度为零可用于空更新。 |
| `Shader` | `Create(device,vertexBytes,fragmentBytes)`，两个 ByteBuffer 分别包含匹配后端的 bgfx 顶点和片元着色器二进制。`CreateHlsl(device,vertex,fragment)` 直接编译两个 HLSL 源码字符串，返回同一种 Shader。 |
| `Pipeline` | `Create(device,config)`。必填 `Shader`。可选 `Blend`（none、alpha、additive、premultiplied）、`DepthTest`（none、less、lequal、greater、gequal、equal、notequal、always）、`Cull`（none、cw、ccw）、`Topology`（triangles、triangle_strip、lines、line_strip、points）、`ColorWrite`、`DepthWrite`、`AlphaWrite`。 |
| `Uniform` | `Create(device,name,type,count=1)`，属性为 `Name`、`Type`、`Count`。Vec4、Mat3、Mat4 分别需要每项 4、9、16 个浮点分量，可传数组或 float32 ByteBuffer。Sampler 通过 `SetTexture` 绑定。 |
| `Texture` | `Create(device,width,height,format="RGBA8",pixels=null,flags=null)`、`CreateFromImage(device,image,flags=null)`、`CreateCube(device,size,format="RGBA8",compare=false)`、`Update(x,y,width,height,pixels)`。属性为 `Width`、`Height`、`Format`、`IsCube`、`MipCount`。支持后端可用的 R8、RG8、RGB8、RGBA8、BGRA8、RGBA16F、RGBA32F、D24S8、D32F。可指定 `Mipmaps`、`MinFilter` / `MagFilter`（linear、point）、`WrapU` / `WrapV`（repeat、clamp、mirror）。 |
| `RenderTarget` | `Create(device,width,height,colorFormat="RGBA8",hasDepth=true)`、`CreateDepth(device,width,height,compare=false)`、`CreateCubeFace(device,cube,face,hasDepth=true)`、`CreateForWindow(device,win)`、`Resize(width,height)`（仅窗口目标）、`GetColorTexture()`、`GetDepthTexture()`、`ReadImage() → Image`，属性为 `Width`、`Height`。缺少附件或使用窗口目标时对应纹理返回 null。获取的纹理视图各自持有附件。 |
| `Canvas2D` | `Create(device)`、`Dispose()`、`IsDisposed()`。复用内置 2D 着色器在当前 pass 内绘制 2D 图元与嵌套裁切：`PushClip(x,y,width,height)`、`PopClip()`、`ClearClip()`、`FillRect(x,y,width,height,color)`、`StrokeRect(x,y,width,height,color,thickness=1)`、`FillRoundedRect(x,y,width,height,radius,color)`、`StrokeRoundedRect(x,y,width,height,radius,color,thickness=1)`、`FillCircle(cx,cy,radius,color)`、`StrokeCircle(cx,cy,radius,color,thickness=1)`、`DrawLine(x1,y1,x2,y2,color,thickness=1)`、`DrawTexture(texture,x,y,width,height,color=null,srcX=0,srcY=0,srcWidth=-1,srcHeight=-1)`、`DrawText(font,text,x,y,size,color=null)`。 |

`SetViewTransform` 设置整个 pass 的 bgfx view/projection，建议在首次绘制前调用。两个参数分别接受 null（单位矩阵）、列主序的 16 个有限数值、64 字节 float32 ByteBuffer 或具有 ToArray 方法的对象（例如 math.Mat4）。也可显式传入 `ortho.ToArray()`。

纯深度目标 `CreateDepth` 使用 D24S8，清除时传入 `{Depth:1}`。立方体纹理通过 `CreateCubeFace` 逐面渲染，面编号 0 至 5 对应 +X、−X、+Y、−Y、+Z、−Z。颜色立方体可为每个面附加独立深度缓冲区，RGBA8 面可在帧外调用 ReadImage。深度立方体每面只有深度附件。对任一面渲染时禁止采样同一立方体，Update 仅支持二维纹理。

`CreateDepth` 和深度格式的 `CreateCube` 传入 compare=true 时启用小于等于比较。在 HLSL 中配合 `Texture2D<float>` 或 `TextureCube<float>` 及 `SamplerComparisonState` 使用 `SampleCmpLevelZero`。普通采样保持 compare=false。颜色格式不支持比较。

`SetTransform` 设置后续 `Draw` 和 `DrawInstanced` 的模型矩阵，格式与 `SetViewTransform` 相同。省略参数或传 null 恢复单位矩阵，pass 结束自动重置。文本和 Canvas2D 独立管理模型矩阵。

`GetStats()` 返回 bgfx 最近一次统计的只读快照，可能比提交滞后数帧。DrawCalls 是绘制次数，VertexBuffers、IndexBuffers、Textures 和 FrameBuffers 是资源数量。TextureBytes 与 TargetBytes 分别估算纹理和渲染目标占用。GpuBytes 和 GpuBudget 来自后端报告的 GPU 使用量和预算，可能包含其他进程的分配，非正值表示缺少有效读数。所有内存数值均用字节表示。

`GetCapabilities()` 返回只读快照。HomogeneousDepth 为 true 时 NDC 深度范围为 −1 到 1，否则为 0 到 1。OriginBottomLeft 表示后端纹理坐标原点是否在左下角。

`DrawText` 在当前 viewport 和 scissor 内绘制 UTF-8 文本，左上角为 (x,y)，第一行基线为 y + Ascent，换行增加 LineHeight。显式设置视图矩阵后使用当前 pass 的坐标系，否则使用 viewport 左上角为原点的像素坐标。color 默认白色，可传 [r,g,b,a] 或具有 R/G/B/A 字段的对象，分量范围为 0..1。文本使用 Alpha 混合并保留已有绘制绑定。设备按字体和 1/64 像素字号增量缓存分页字形纹理，同页连续字形合批提交。

一个进程同时打开一个设备。可传入 `window.Window`，设备借用窗口。配置接受 `Width`、`Height`、`VSync`、`Backend`（auto、noop、d3d11、d3d12、vulkan、opengl、metal）。省略窗口默认使用 noop。帧间可调整尺寸。默认 pass 指向后备缓冲区；`clear` 可含 `Color`（四分量数组或 R/G/B/A 对象，范围 0–1）、`Depth`、`Stencil`。

绘制前至少绑定管线与顶点缓冲区。绑定范围以元素计，数量 -1 表示从起点到结尾。实例数据步长是 16 字节的正整数倍，数据长度等于实例数乘步长。每个 pass 结束时清除绑定。VertexBuffer、IndexBuffer、Shader、Uniform、Texture、RenderTarget 提供 `Dispose()`、`IsDisposed()`。关闭设备会使其 GPU 资源失效；跨设备绘制或采样本 pass 的附件产生 Error。

### 运行时 HLSL 和离屏读回

Windows 上使用 D3D11 或 D3D12 设备时，`Shader.CreateHlsl` 在内存中调用系统 D3DCompiler 编译 Shader Model 5.0 的顶点和像素着色器。两个入口均为 `main`。Windows noop 可用于检查编译和反射。其他平台或后端抛出 Error，跨后端发布可用 `Shader.Create` 加载预编译资源。建议在加载或更新材质时编译，逐帧复用管线。

```feather
import render;

def MakeShader(d: render.Device) {
    var vs = "float4x4 u_modelViewProj; float4 main(float3 p:POSITION):SV_POSITION " +
             "{ return mul(u_modelViewProj,float4(p,1)); }";
    var ps = "float4 u_color; float4 main():SV_TARGET { return u_color; }";
    return render.Shader.CreateHlsl(d,vs,ps);
}
```

- `DrawInstanced` 的实例流按连续 float4 存储，每 16 字节一个属性。在当前 bgfx 配置下，HLSL 实例输入从 TEXCOORD31 递减至 TEXCOORD16，独立于 VertexLayout。声明的语义应与 stride 覆盖的范围匹配。
- 顶点语义与 VertexLayout 对齐，例如 POSITION、NORMAL、TEXCOORD0、COLOR0。两个阶段的插值参数采用相同的结构体和寄存器顺序。顶点阶段须输出 float4 SV_POSITION。
- 每个阶段可用一个 b0 常量缓冲区，或直接声明全局常量。支持 float4、列主序 float3x3 和 float4x4 及其数组（至多 255 项）。使用同名 Uniform 传值，将单个标量打包到 float4.x。bgfx 内置矩阵如 u_modelViewProj 由设备填入。Texture2D 或 TextureCube 与采样器使用成对的 tN 和 sN，SetTexture 的 stage 为 N，Uniform 使用采样器的名称。
- 源码不解析外部 include。编译错误的 `err.message` 包含 vertex.hlsl 或 fragment.hlsl 和编译器诊断。接口不匹配、常量布局或资源种类不受支持时也抛出 Error。
- `target.ReadImage()` 在 EndFrame 后、下一次 BeginFrame 前同步读回 RGBA8 离屏目标，返回原点在左上角的独立 Image。窗口目标和 noop 不支持。该操作会等待 GPU 并推进内部帧，适合截图和测试。

### HDR 环境纹理

`Texture.LoadKtx2(device,path,flags=null)` 和 `Texture.DecodeKtx2(device,bytes,flags=null)` 创建不可 Update 的二维纹理。输入为 Basis Universal ETC1S、UASTC 或 RGBA8 KTX2，允许单级或完整 mip 链。Basis 在设备支持时转为 BC7，其他设备使用 RGBA8。采样返回编码值，颜色空间由材质决定。需要下文说明的 ktx.dll。

`Texture.LoadHdr(device,path)` 和 `Texture.DecodeHdr(device,bytes)` 分别从文件和 ByteBuffer 加载 Radiance RGBE，返回线性 RGBA16F 纹理。支持 -Y +X 排列、未压缩扫描行和按通道 RLE。RGB 保留大于 1 的值，上限 65504，Alpha 固定为 1。U 循环、V 钳制，适合经纬度全景。需要支持 RGBA16F 的设备。普通 Image 接口仍使用 8 位通道。

### CPU 图像与字体

| 类与签名 | 返回值与约定 |
|---|---|
| `Image.Load(path, desiredChannels=4)`、`Image.Decode(bytes, desiredChannels=4)` | 返回每通道 8 位的 Image。按文件签名识别 JPEG XL（内置 jxldec，支持裸码流和容器，读取首帧），其余格式如 PNG、JPEG、BMP、TGA 由 stb_image 解码。1、2、4 分别请求灰度、灰度加 alpha、RGBA。0 保留解码器报告的通道数，三通道对应 RGB8。 |
| `Image.Create(width,height,channels=4,pixels=null)` | 返回 Image。宽高为正整数，channels 为 1、2 或 4。省略像素时填零，给定 ByteBuffer 时复制恰好 width × height × channels 字节。 |
| `Image.EncodePng() → ByteBuffer`、`Image.SavePng(path: string) → void` | 将非空图像编码为 PNG 字节或写入文件。R8、RG8 按 Blit 的通道规则扩展。写入失败抛错。 |
| `Image.SampleRect(srcX: number, srcY: number, srcW: number, srcH: number, dstW: number, dstH: number) → Image` | 生成独立 RGBA8 图像。源矩形使用有限浮点数，宽高为正，目标宽高为正整数。按像素中心对齐，使用预乘 alpha 双线性插值，源图外按透明黑处理。整数对齐的等尺寸采样保留像素值。 |
| `Image.GetPixels() → ByteBuffer` | 每次返回独立拷贝。行自上而下、行间无填充，可直接传给同格式的 Texture.Create 或 Update。只读属性为 `Width`、`Height`、`Channels`、`Format`。 |
| `Image.Clone() → Image`、`Crop(x,y,width,height) → Image` | 深拷贝整图或正宽高子矩形。坐标原点在左上角。 |
| `Image.Blit(src,dstX,dstY,srcX=0,srcY=0,width=-1,height=-1) → void` | -1 取源区间剩余宽或高，支持自拷贝和重叠。跨格式依次复制 R、G、B、A，缺失 G/B 填 0，缺失 A 填 255，多余通道舍弃。 |
| `Image.Clear(r,g=0,b=0,a=255)`、`SetPixel(x,y,r,g=0,b=0,a=255)`、`FlipY()` | 分别原地填色、写入像素和上下翻转，返回 void。分量为 0 到 255 的整数，按实际通道数写入。 |
| `Image.GetPixel(x,y) → Array<number>` | 返回该像素的所有实际通道。像素和矩形操作严格检查边界，非法区间产生 Error。 |
| `Font.Load(path,faceIndex=0)`、`Font.Decode(bytes,faceIndex=0)` | 返回 Font，持有自己的 TTF/OTF/TTC 字体数据。TTC 的 faceIndex 从零起算，单字体仅接受 0，索引越界或字体目录损坏产生 Error。stb_truetype 用于读取可信字体资产。 |
| `Font.GetMetrics(size)` | 返回只读的 `render.FontMetrics`，像素单位的数值字段为 `{Ascent, Descent, LineGap, LineHeight}`。size 按 ascent 到 descent 的高度缩放；LineHeight = Ascent − Descent + LineGap。 |
| `Font.GetKerning(codepoint1,codepoint2,size) → number` | 两个 Unicode 标量值在指定字号下的字偶距调整量，单位为像素。 |
| `Font.MeasureText(text,size)` | 返回只读的 `render.TextMetrics`，数值字段为 `{Width, Height, Baseline, LineHeight}`。Width 取最长行的 advance，含字偶距。LF 开启新行，空串占一行。Baseline 为首行 Ascent。 |
| `Font.RasterizeGlyph(codepoint,size)` | 返回只读的 `render.RasterizedGlyph`，字段为 `{Image, Width, Height, Advance, BearingX, BearingY}`。Image 是 R8 覆盖率。以屏幕 Y 向下为例，位图左上角为 (penX + BearingX, baselineY − BearingY)。空格返回 0×0 图像、空 ByteBuffer，并保留 Advance。 |
| `Font.BakeAtlas(textOrCodepoints,size,atlasWidth=512,atlasHeight=512,padding=1,format="R8")` | 返回只读的 `render.GlyphAtlas`，字段为 `{Image, Width, Height, LineHeight, Ascent, Descent, Glyphs}`。接受 UTF-8 文本或 Unicode 标量值数组，保留首次出现顺序并去重，按行打包。R8 保存覆盖率，RGBA8 的 RGB 恒为 255，Alpha 等于 R8 的覆盖率。Glyphs 为 `Array<render.AtlasGlyph>`，每项含 `Codepoint, X, Y, Width, Height, U0, V0, U1, V1, Advance, BearingX, BearingY`。XY 从左上起算，UV 为矩形边界除以图集尺寸。空格不占像素，空间不足产生 Error。 |

### glTF 场景文档

`render.GltfDocument` 读取 glTF 2.0 的结构和二进制资源，无需创建设备。场景选择、节点变换和材质绑定由上层场景库完成。只取全部局部几何时可直接使用 `Mesh.Load`。

| 签名 | 结果 |
|---|---|
| `GltfDocument.Load(path)`、`GltfDocument.Parse(bytesOrText,baseDir="")` | 从文件、ByteBuffer 或 JSON 字符串读取文档。加载时解析 JSON 和 buffers，外部文件相对于模型所在目录或 baseDir。 |
| `GltfDocument.LoadAsync(path) → GltfLoad` | 后台读取文件、构建网格、读取图像并解码 PNG、JPEG 和 JPEG XL。用 `Progress` 查看 0 到 1 的阶段进度。`IsReady()` 为真时调用一次 `Take()` 取得文档或接收错误。`Cancel()` 在工作项之间生效，已取消的请求不可再取结果。销毁任务会等待后台线程退出。 |
| `GetImage(index) → Image` | 取得独立的可修改 RGBA8 图像。异步预解码的像素可直接交给 Texture.CreateFromImage。KTX2 使用 GetImageBytes 配合 Texture.DecodeKtx2。 |
| `GetRoot()` | 返回根对象的独立快照。可用 `as object`、`json.GetOrDefault` 读取可选字段。修改快照不影响后续读取。 |
| `GetAccessor(index) → Array<number>` | 读取 SCALAR、VEC2、VEC3、VEC4 或 float32 MAT4，按元素顺序展开为独立的一维数组。处理步长、偏移、归一化与 sparse 覆盖，未提供基础 bufferView 时从零开始。可用于动画采样器的 input 和 output。 |
| `GetMesh(index) → Mesh` | 读取 meshes 中指定项的局部几何，保留各 primitive 的索引范围和文档级材质索引，不应用节点变换。 |
| `GetImageBytes(index) → ByteBuffer` | 按 images 索引读取编码后的图像，支持 bufferView、base64 data URI 和相对文件路径。交给 `Image.Decode` 解码。textures 中的 source 才是图像索引。 |

EXT_meshopt_compression、KHR_meshopt_compression 由内置 meshoptimizer 解码。KHR_draco_mesh_compression 支持带索引的三角形。解压结果供 GetMesh、GetAccessor 和 Mesh.Load 共用，GetRoot 保留原始扩展信息。

Windows 可设置环境变量 `FEATHER_RENDER_CODECS` 指向可信的绝对目录。Draco 使用 Blender 5.3 的 `bf_intern_draco_bridge.dll` 与 `draco.dll`，KTX2 使用 `ktx.dll`。库仅在首次解码对应格式时加载，不从模型目录搜索。发行包不包含这些 DLL。

### CPU 网格

| 签名或属性 | 结果 |
|---|---|
| `Mesh.Load(path)`、`Mesh.ParseObj(text)`、`Mesh.ParseGltf(bytesOrText,baseDir="")` | 返回 Mesh。Load 自动识别 OBJ、glTF JSON 或 GLB。读取文件时，相对 buffer URI 以模型所在目录为基准；直接解析时使用 baseDir。 |
| `VertexCount`、`IndexCount`、`Is32BitIndex` | 顶点数最多 65536 时使用 uint16 索引，更多时使用 uint32。顶点步长取决于调用方的 VertexLayout。 |
| `HasAttribute(semantic) → bool` | 查询源网格的属性，如 Position、Normal、Tangent、TexCoord0、TexCoord1、Color0、Indices、Weight。缺省生成的法线也计入。 |
| `PackVertices(layout,skinExtras=false) → ByteBuffer` | 按 VertexLayout 的顺序、分量数和格式打包顶点，可只取部分属性。缺省颜色为白，其他缺省通道为零。将同一份 layout 传给 VertexBuffer.Create。skinExtras 为 true 时，TexCoord6、TexCoord7 改为第二组关节索引和权重，各用四个 Float 分量。 |
| `GetIndices() → ByteBuffer` | 返回三角形索引的独立拷贝。 |
| `RequiredJoints`、`MorphCount` | 分别表示有效权重所引用的最大关节索引加一，以及形变目标数。无蒙皮或无目标时对应值为零。 |
| `PackMorphTargets(rowWidth) → ByteBuffer` | 按目标、顶点的顺序打包，每个顶点使用三个 RGBA32F 纹素，依次保存位置、法线和切线增量。行宽以纹素为单位，末行补零。 |
| `GetSubMeshes()` | 按输入顺序返回 `Array<render.SubMesh>`，元素的只读字段为 `{Name, FirstIndex, IndexCount, MaterialIndex}`。索引已重定位到共用顶点缓冲区。MaterialIndex 缺省为 -1。 |
| `GetMaterials()` | 返回 `Array<render.MaterialInfo>`，元素的只读字段为 `{Name, BaseColor, Metallic, Roughness, BaseColorTexture}`。BaseColor 为 `Array<number>`，表示线性 RGBA 四分量；BaseColorTexture 是 glTF textures 数组下标，缺省为 -1。 |
| `GetBounds()` | 返回只读的 `render.Bounds`；Min 和 Max 是包含局部坐标 x、y、z 的 `Array<number>`。 |

OBJ 读取 v、vt、vn、f，支持正负索引、简单平面多边形三角化以及 o/g 分组。缺省法线按面计算。glTF 2.0 使用 Feather 的 JSON 解析器，接受 GLB BIN、base64 data URI 和相对路径 buffer。支持紧密或交错的 POSITION、NORMAL、TANGENT、TEXCOORD_0–7、COLOR_0–3、JOINTS_0/WEIGHTS_0 和 JOINTS_1/WEIGHTS_1。颜色支持归一化整数和浮点分量。每顶点最多八个关节影响，两组权重合并归一化。形变目标支持 POSITION、NORMAL 和 TANGENT 增量。同一 Mesh 的各 primitive 需有相同数量的目标。多网格场景应使用 GltfDocument.GetMesh 逐个读取。三角形列表、条带和扇形均输出三角形列表，可使用显式索引或顶点顺序。每个 primitive 对应一个子网格；读取 mesh 局部几何和基础 PBR 参数。稀疏 accessor 的覆盖索引必须严格递增且不越界。不支持点线拓扑。


## 外部函数声明（Windows x64）

```feather
export declare def GetCurrentProcessId(): uint32 from "kernel32.dll" as GetCurrentPID;
declare def GetExitCodeProcess(process: pointer, byref code: uint32): int32 from "kernel32.dll";
```

模块顶层可以声明固定参数的外部函数。函数名指定 DLL 导出符号；可选的 `as` 指定 Feather 中的名称。函数可用 `export` 导出。编译器与编辑器使用源码声明，VM 首次调用时按平台默认调用约定绑定并缓存。相对 DLL 路径相对进程工作目录。

ABI 整数类型包括 int8、uint8、int16、uint16、int32、uint32，以及 intptr（按有符号指针宽度传递，数值须处于脚本安全整数范围），与 float32、float64 一样，在脚本侧使用 number。传给整数参数的值必须为范围内的整数。pointer 接受指针或 null；utf8z、utf16z 接受 string 输入，编码缓冲区存活至本次调用结束。void 仅用于返回值。调用带 byref 的参数时写 `GetExitCodeProcess(handle, byref code)`。实参必须为可写局部变量，同一调用中两次引用同一变量共享存储，且须采用相同 ABI 类型。

Meson 的 `-Dffi=disabled` 同时移除外部函数运行时、libffi 依赖及视图的指针方法。关闭版编译器拒绝外部声明，VM 在校验阶段拒绝含 FFI 指令的 .fbc。默认 `auto` 在 Windows x64 启用，也可显式指定 `-Dffi=enabled`。Feather 原生模块由独立的加载器管理，嵌入宿主可继续提供自己注册的类型和函数。

### stdio.IO.ByteBufferView

`var view = stdio.IO.ByteBufferView(buf);` 创建共享视图。只读属性 `Buffer` 返回原 ByteBuffer，`Length` 返回字节数。`LittleEndian` 默认 true，可设为 false 以读写大端数值。

`GetInt8(offset)` 和 `SetInt8(offset, value)` 等方法按字节偏移访问字段，允许未对齐访问。数值后缀包括 Int8、UInt8、Int16、UInt16、Int32、UInt32、Float32、Float64 和 IntPtr。读取返回 number，写入返回 void。整数必须在字段范围内，IntPtr 还须在 ±(2^53−1) 内。越界访问或超出范围会抛出 Error。

启用 FFI 时，`view.Ptr(offset = 0)` 返回持有底层缓冲区的 pointer，可直接传给外部声明。偏移等于 Length 时取得尾后指针。若原生代码保存地址，脚本需保留缓冲区或指针直到使用结束。`stdio.IO.ByteBufferView.SamePtr(a, b)` 比较两个指针、回调或 null 的原生地址。`GetPointer(offset)` 和 `SetPointer(offset, value)` 始终按本机字节序访问地址。

SetPointer 接受 null、FFI 指针或回调，并持有目标。脚本覆盖字段或其部分字节后，解除原字段对目标的持有。循环缓冲区引用返回 Error。GetPointer 读取通过 SetPointer 存入且仍然匹配的地址时保留其所有者；原生函数写入的新地址按外部借用指针处理，其有效期由该函数决定。

无 `from` 的 `declare def` 在模块内声明原生回调签名。调用方直接传入签名匹配的 Feather 函数。需要写入结构体时，用 `函数 as 回调类型` 取得同一个原生入口，例如 `stdio.IO.ByteBufferView(wc).SetPointer(8, WndProc as WindowProc)`。

```feather
declare def LocaleProc(pointer, uint32, intptr): int32;
declare def EnumSystemLocalesEx(callback: LocaleProc, flags: uint32, data: intptr, reserved: pointer): int32 from "kernel32.dll";
def Visit(locale: pointer, flags: number, data: number): number { return 0; }
def main() { return EnumSystemLocalesEx(Visit, 0, 0, null); }
```

编译器按 Feather 参数类型、引用模式和返回类型检查目标函数。每个 VM 在首次转换时按目标函数和完整 ABI 签名缓存入口，直到 VM 销毁。相同 ABI 的声明共享入口。宿主销毁 VM 前应结束原生侧回调。支持 Windows x64 默认调用约定、数值和指针参数（含 byref）、数值、指针或 void 返回。外线程调用、脚本错误和数值转换错误返回 ABI 零值；读取 `(Visit as LocaleProc).LastError` 取出并清除错误。

#### 日历与 ISO 8601

| 签名 | 结果与边界 |
|---|---|
| `ToUtc(unixSeconds)`、`ToLocal(unixSeconds)` | 返回只读的 `time.DateTime`，各日历字段均为 number。Unix 秒可以为负。日期与格式化操作先舍入到最近毫秒，正好半毫秒时取较晚时刻。 |
| `FromUtc(year,month,day,hour=0,minute=0,second=0,millisecond=0)`、`FromLocal(year,month,day,hour=0,minute=0,second=0,millisecond=0)` | 返回带小数的 Unix 秒。参数须为整数，按公历严格校验。夏令时跳过的本地时间报 Error，回拨时重复的时间取较早时刻。 |
| `LocalOffsetSeconds(unixSeconds = null)` | 返回当地墙钟相对 UTC 的有符号秒数，含该时刻的夏令时。null 或省略时使用宿主当前 Unix 时间。 |
| `FormatIso8601(unixSeconds, utc = true)` | 输出 `YYYY-MM-DDTHH:mm:ss`，非零毫秒追加 `.mmm`。UTC 追加 Z，本地追加 ±HH:MM。历史偏移含零散秒且无法用整分钟表示时返回 Error。 |
| `ParseIso8601(text)` | 接受上述日期时间、可选的小数秒及必需的 Z、z 或 ±HH:MM。偏移小时 00..23、分钟 00..59。返回 Unix 秒并保留 number 精度允许的小数。无效日期、缺失时区和多余字符均报 Error。 |

日历对象包含 `Year`（1..9999）、`Month`（1..12）、`Day`（1..当月天数）、`Hour`（0..23）、`Minute` 和 `Second`（0..59）、`Millisecond`（0..999）、`DayOfWeek`（周日为 0，周六为 6）、`DayOfYear`（1..365 或 366）、`OffsetSeconds`（UTC 为 0）。本地转换使用宿主时区规则。非有限时间戳、越出支持年份和不可表示的本地日期产生 Error。

## text 二进制编解码

`text.Encode(string, encoding)` 返回ByteBuffer，`text.Decode(buffer, encoding)` 解码整个缓冲区，保留内嵌 NUL。`text.UTF8` 和 `text.UTF16LE` 均按指定编码直接转换，不额外添加 BOM。EncodeZ 拒绝内嵌 NUL 并追加一个零码元，DecodeZ 在边界内按码元寻找终止符。非法编码序列、缺失终止符均返回 Error。

## collections

使用 `import collections;` 导入。泛型实参在编译期检查，具名泛型静态工厂将实参传给原生调用。原生回调可通过 `NativeCallFrame::GetTypeEnvironment()` 读取实例或工厂环境。快照为浅拷贝，元素保留原引用。实例通过 GC 可见成员持有一个 VM 数组，数组中的键和值参与主代和年轻代追踪。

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

## 内建 type 模块

解析方法挂在内置类型描述符上，均要求完整字符串，不删除前后空白。直接调用时编译器检查参数类型、数量和返回类型。`Parse` 和 `ParseInt` 遇到格式或范围错误时产生 Error。

| 调用 | 解析规则 |
|---|---|
| `type.Number.Parse(text: string): number` | 有限十进制 number，支持符号、小数和十进制指数。 |
| `type.Number.ParseInt(text: string, radix: number = 10): number` | 带可选正负号的整数，结果范围 ±(2^53−1)。显式进制为 2..36，数字字母不区分大小写。radix 为 0 时识别 0x、0b、0o（大小写均可），无前缀按十进制解析。 |
| `type.Byte.Parse(text: string, radix: number = 10): byte` | 同样的进制规则，结果为 0..255 的 byte。 |
| `type.Bool.Parse(text: string): bool` | 仅接受小写 `"true"` 和 `"false"`。 |
| `type.Number.TryParse(text: string, byref result: number): bool` | 按 Number.Parse 规则解析，失败时写入 0。 |
| `type.Number.TryParseInt(text: string, byref result: number, radix: number = 10): bool` | 按 Number.ParseInt 规则解析，失败时写入 0。 |
| `type.Byte.TryParse(text: string, byref result: byte, radix: number = 10): bool` | 按 Byte.Parse 规则解析，失败时写入 byte(0)。 |
| `type.Bool.TryParse(text: string, byref result: bool): bool` | 按 Bool.Parse 规则解析，失败时写入 false。 |

`TryParse` 和 `TryParseInt` 成功时写入解析值并返回 true，输入格式错误或数值越界时写入表中的默认值并返回 false。调用方必须用 `byref` 传入类型匹配的变量。非法 radix（非整数或不属于 0、2..36）和运行时缺少有效引用均产生 Error。

`type.String.Join(items: Array<string>, separator: string): string` 按顺序连接字符串。`type.String.FromCodePoint(codePoint: number): string` 将 Unicode 标量值编码为 UTF-8；小数、代理码点和越界值产生 Error。`type.String.IsEmpty(value: string): bool` 检查字符串长度是否为零。

使用 `import type;`。`type.Of(value)` 返回运行时类型描述符（枚举成员的运行时类型是 number）。`type.From(target)` 接受脚本类、接口、枚举命名空间、原生类及描述符，其他目标产生 Error。`type.Is(value, target)` 使用相同的目标形式，null 只匹配 type.Null。模块提供 Null、Bool、Byte、Number、String、Array、Object、Function、Error、ByteBuffer、NativeObject 描述符。

描述符提供 Name、Kind、Base、IsClass、IsInterface、IsEnum、IsNative、IsPrimitive。IsAssignableTo 检查类型兼容性，GetInterfaces 枚举实现的接口。GetFields、GetMethods、GetStaticMethods 返回成员列表，GetField(name)、GetMethod(name) 返回实例成员或 null。CreateInstance() 构造具体脚本类实例。

字段记录提供 Name、TypeName、Type 和 Get(instance)、Set(instance, value)。方法记录提供 Name、IsStatic、ReturnTypeName、ParameterTypeNames、ParameterCount 和 Invoke(receiver, argsArray)，静态方法可传 null 接收者。GetEnumEntries() 返回声明顺序的 Name、Value 记录；GetEnumName(value) 返回首个匹配项，GetEnumValue(name) 返回数值，未找到时均返回 null。
