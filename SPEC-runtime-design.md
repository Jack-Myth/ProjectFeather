# 语言运行时设计规范

本文说明 VM 的值、对象、GC、指令和 C++ 嵌入接口。源码文法见 [源码语法](SPEC-syntax.md)。

## 固定类布局与字节码验证

模块冻结时按直接父类拓扑顺序构建 `BoundClassLayout`。字段前缀长度须等于父类字段数，名字、类型投影与偏移逐项匹配。虚槽按声明顺序追加，override 校验签名、默认值和可见性后覆盖父槽。接口方法序号映射到实际类的虚槽。每个 VM 用自己的类型描述符绑定这些映射。导入语句在模块初始化期间校验依赖指纹及声明后发布链接。私有、静态和 super 调用使用声明函数，依赖类型环境的工厂保留环境绑定。

`Bytecode::VerifyFunction` 先验证编码、操作数、窗口和 handler，再计算基本块不动点。不可达块没有入口状态。寄存器状态用连续相同事实的起始槽表示，调用后缀通过区间更新。模块内的函数以及重放基本块的原生编译器共享同一份不可变类型索引。可抛指令从提交前状态向最内层 handler 传播。异常路径丢弃被调用方占用的窗口，清空 live temporaries 之后的寄存器，并把普通 Error 写入 catch local。被取地址的局部在使用前丢弃可能因外部写入而失效的事实。类型应用使用模块类型表达式，汇合不同实参时只能保留共同的原始声明。工作表去重，并限制分析总工作量。

冻结映像保存每个函数的 `VerifiedFunction`，其中包含块边界、后继、异常区域、潜在抛出位置、入口类型和调用窗口。调试器通过 `Bytecode::StateAt` 从块入口重建暂停 PC 的写入约束。该接口也为原生恢复适配器和根映射生成提供逐槽输入。解释器在这些证明下直接读写固定字段，泛型字段通过实例绑定的契约检查写入。两条写入路径都执行 GC 屏障。验证器能证明输入为 byte 时，将显式转为 number 的操作与算术中的字节提升统一为 ByteToNum。动态输入保留运行时转换。

VM 以内部驻留的具体类型描述符为键绑定实例布局。每份布局保留声明模块和类索引，并统一提供字段位置、默认值、需要扫描的引用偏移、实例大小和接口映射。开放类型表达式的分配缓存与其当前类型环境一起失效。原生代码不能把某次实例化的字段偏移套用到其他实例化上。

可调用对象的标记由 NativeObject 保存，脚本对象无需为这些标记保留空间。固定类的字段区紧邻对象头，两者一次分配，字段地址在对象生存期内保持不变。已验证的字段指令直接访问对象内的字段。若字段偏移或宽度取决于泛型参数，则从具体实例布局读取缺失的信息。按名称查找字段时，先核对形状，再依据外部容量定位字段。开放对象的前四个字段直接存放在对象头后，与数组头共用同一档内存池。增长到第五个字段时，原内联区改存外部字段区的指针。转为字典后，该区域持有字典，外部容量清零。数组单独保存元素存储信息，扩容仅移动元素区。

对象和可增长的存储区共用 VM 内的分级内存池，按一个 VmValue 的宽度对齐。开放对象在扩容和字典转换后仍按最初的块大小回收。GC 只遍历具体类布局中标为引用的槽及数组中的装箱元素。小块循环使用，超出池上限的块按实际大小单独分配和释放。

AsmJit 和 LLVM 共用经过验证的 SSA，固定字段访问、调用及异常恢复规则见 [原生执行规范](SPEC-jit-aot.md)。

---

## 0. 项目目标与非目标

### 0.1 设计目标

- 核心目标：小巧、可嵌入、正确性优先于性能
- 主要使用场景：嵌入游戏的简单小脚本。由宿主维护一个 VM 实例，VM 内单线程
      执行（不做协程/多任务，见 0.2）
- 实现语言为 C++，内部采用面向对象接口风格，标识符使用帕斯卡命名法；
      第一版只提供 C++ 嵌入接口，不提供 C ABI（见第 6 节）。

### 0.2 已确定不做的特性（非目标）

- 不做原生闭包 / upvalue 捕获（函数是一等值，闭包语义可由用户手动用 函数 + 容器 组合实现）
- 不做异常处理机制（不做 try/catch，不做栈展开）。所有错误统一表示为
      Error 值类型，详见 5.2 节
- 不做协程 / 多任务。VM 单线程执行，由宿主负责维护/驱动一个 VM 实例
- 不做传统面向对象（class / 继承），不做任意层级的 metatable 查找链或
      运算符重载。ScriptObject 支持名义类和固定字段，
      NativeObject 仍通过虚函数接口实现行为，详见 1.4～1.5 节。

---

## 1. 值表示（Value Representation）

### 1.1 物理布局

- 采用 Tagged Union（而非 NaN-boxing），优先保证正确性与可读性
- 当前 `Value` 有六种顶层 tag，内部为 tagged union：bool、double、uint8_t byte、
      引用计数不可变 UTF-8 string、非拥有的 ScriptObject 指针、拥有型的
      NativeObject `shared_ptr`。object 内部子标记区分 Script 与 Native，
      不增加脚本可见的顶层类型。NativeObject 的具体种类由其 ObjectType 标记。
      C++ 类的确切字段以当前头文件为准，公开嵌入 API 仍处实验阶段。

### 1.2 基础类型清单

- `null`（不使用 "nil" 这个名称）
- `bool`
- `byte`：无符号 8 位整数，范围 0～255；有效载荷为 `std::uint8_t`。
- `number`：不区分 int / float，底层统一使用 `double` 存储
      （精度权衡：放弃 2^53 以上的精确整数表示；若未来需要精确大整数，
      作为独立的 BigInt 类型单独引入，不改变 number 的既有语义）
- `object`：所有复合类型（脚本自定义数据、数组、函数、宿主对象、
      Error）统一归为 object，细分为 ScriptObject 与 NativeObject 两类，
      详见 1.4 节

除已确定的独立 string 类型外，table / array / function / error 不另设顶层
类型标签；它们归于 object 的具体子类（见 1.4）。

- `string` 是独立的顶层值类型，不作为 NativeObject。脚本层采用值语义：
      不可变、按内容比较、无可观察的引用身份；赋值和传参得到同样内容的值。
      底层可以共享不可变存储，不要求每次赋值都复制全部字符。
- 初版 string 使用引用计数的不可变 UTF-8 字节缓冲区；构造时校验编码，
      比较和哈希均按字节。`Value` 拷贝/销毁负责缓冲区引用；string 不参与 Object GC。
- string 内容使用 UTF-8 编码；长度按字节计，不按 Unicode 字符数计。`Length` 与内置方法由 VM 统一派发，提取的方法绑定接收者的不可变字符串。成员、字节边界与错误规则见 [字符串](SPEC-syntax.md#字符串)。

### 1.3 值语义 vs 引用语义

- `null`、`bool`、`number`、`byte` 为值语义（栈上直接存储，赋值/传参即拷贝）
- `string` 为脚本层值语义；其内容可由共享的不可变堆存储承载，
      赋值/传参不要求逐字节复制，但共享关系不可被脚本观察。
- `object`（含其所有子类：ScriptObject、NativeObject 及其具体种类）为引用
      语义（堆分配，赋值/传参传递引用，多处持有共享同一实例）
- 物理所有权按子类区分：ScriptObject 由所属 VM 的非移动堆独占持有，
      `Value` 对它保存非拥有引用；NativeObject 由 C++ `shared_ptr` 持有。
      宿主需要让 ScriptObject 跨越 GC 时点时必须使用第 2 节根句柄。

### 1.4 Object 体系：ScriptObject 与 NativeObject

C++ 宿主通过 `Value::FromObject(std::shared_ptr<NativeObject>)` 传入原生对象，通过 `Value::FromScript(ScriptObject*)` 传入 VM 堆上的脚本对象。原生模块与运行时使用同一版本的 C++ 头文件构建。

- 划分依据：由**脚本代码**定义的 object 实例 → `ScriptObject`；由 **VM 或
      宿主**定义的 object 实例 → `NativeObject`
- 类实例按所属模块和类索引保存身份。每种类布局共享一张字段槽位表。实例拥有独立的字段值，虚方法按实际类选择实现。
- 普通 `object()` 支持字符串和数值键。NativeObject 通过虚函数提供成员访问和调用。
- NativeObject 涵盖：`Function`（脚本中定义的函数，其本质是创建了一个
      Function 类型的 NativeObject 实例）、Native 容器、宿主对象、`Error`
  - `array()` 返回由 VM 管理的 ScriptObject 数组，元素由内联的 `ArrayStorage` 管理。精确的 `number` 元素连续存放 binary64，`byte` 和 `bool` 各占一字节，GC 跳过这三种元素区。其余元素使用 `VmValue`。原生代码可对所有用途可见且写入类型单一的局部动态数组采用相同的物理布局，退出原生执行时仍保留动态元素契约。切片保留元素描述符，清空保留描述符和容量。
        数组索引读写、增删方法和 Length 的规则见 [SPEC-syntax.md](SPEC-syntax.md)。
  - `Function` 必须是 NativeObject、不能是 ScriptObject：若 Function 本身是
        ScriptObject，则"调用 ScriptObject"需要委托给它内部的某个 Function
        字段，而该 Function 又是 ScriptObject 的话将导致无限递归定义，因此
        Function 只能落在"不可再分解"的 NativeObject 一侧
- **每个 object 都有一个 Type 标记，标识其是 ScriptObject 还是
      NativeObject**（具体到 NativeObject 还需能区分其种类，如 Function /
      宿主对象 / Error，用于虚函数分派与 运行时类型查询）

### 1.5 三个基础原语操作（调用 / 取成员 / 写成员）

- 普通对象读取缺失成员返回 Error，写入合法的新键会创建成员。类实例仅允许写入声明的字段，并检查字段类型。数组只允许覆盖已有元素。
- 实例方法接收隐式的 `this`。类型限定的实例方法引用通过 `Invoke(receiver, ...)` 调用，静态方法按普通函数调用。
- `vm.RawSet` 通过 C++ 的 `ScriptObject::SetRaw` 直接写入字段。脚本类实例只接受已声明的字段名和值类型，类型错误或未知字段在修改槽位前返回 Error。普通字段写、计算索引、反射、调试器属性编辑和消息恢复都遵守该契约。类定义的 `meta:index_set` 可以处理虚拟属性，实例布局保持固定。
- NativeObject 的 `set_member` 返回一个 Value：成功必须返回传入的写入值，
      语言层失败返回新的 Error。未知 key 的 `get_member` 默认返回新的 Error。

---

### 字符串驻留

VM 按字节内容复用不超过 32 字节的字符串。单字节用无符号字节值直接索引 256 个弱指针，其余短字符串按内容查表。空串和单字节 NUL 有各自的条目。两张表都不延长字符串的生命期。全堆回收在释放字符串前移除未标记的条目。

## 2. 内存管理（GC）

- ScriptObject 使用非移动分代标记清除 GC。小对象从同尺寸的空闲块分配，晋升时地址保持稳定。跨 VM 传值通过消息归档重建对象图。
- 年轻代收集从根集和记忆集出发，只追踪和清扫年轻对象。第一次存活的对象留在年轻代，第二次存活时晋升。老对象写入脚本对象引用时进入记忆集，收集结束时只保留仍指向年轻对象的老对象，包括本轮刚晋升的对象。
- 年轻代阈值随本轮存活对象数（含晋升对象）调整。老年代增长、字符串和原生包装对象增长或脚本对象总数达到硬上限时触发完整收集。完整收集回收两代及不可达包装对象，将存活脚本对象全部晋升并清空记忆集。
- 分配达到阈值时设置待收集标记，包括宿主空闲时的分配。VM 在安全的指令边界处理请求，宿主可在 VM 空闲时调用 `CollectGarbage()` 强制完整收集。
- 达到 ScriptObject 硬上限前，VM 在可收集的指令安全点强制尝试完整收集；
      收集后仍无空间、或 native 回调中无法安全收集时，以
      `std::bad_alloc` 走宿主致命故障通道，不生成语言层 Error。不提供 fatal 回调。
- 宿主显式 GC 仅允许 VM 未执行指令、没有 native 回调活跃时调用；运行中
      显式请求仍是宿主 API 错误。自动 GC 只由 VM 自己在已知安全的指令边界触发。
- 根集包括全部模块的私有全局表、运行中帧的寄存器和实参快照、
      宿主根句柄、native 回调登记的临时值及仍存活 NativeObject 的 GC 可见成员。
- 单条指令执行和 native 回调期间不触发 GC。回调中的分配达到软阈值时只
      记录待收集请求，返回值压回 VM 栈后在下一指令边界处理。native 回调若持有
      跨回调时点的 GC 对象，必须通过根句柄持有；回调期间显式 GC 仍被拒绝。
- VM 维护 native 调用深度；进入 NativeObject `Call` 时加一，离开时
      （包括 C++ 异常离开）减一。回调的实参与外层 VM 帧在同步调用期间保持
      有效；此期间 GC 被拒绝。回调若在返回后仍需持有 ScriptObject，必须
      使用 RootHandle。
- GC 根集由 VM 创建和维护，不直接暴露给脚本或宿主修改；宿主通过
      `AddToRoot` 取得 RootHandle，并通过句柄析构或 `Reset()` 释放根。
      底层 `RemoveFromRoot` 仅供句柄内部调用。
- NativeObject 本体由宿主或 VM 显式持有，不参与 GC 回收。
- NativeObject 可把 ScriptObject 等 GC 管理的值存入其 GC 可见成员表；
      VM 在 GC 时遍历所有仍存活 NativeObject 的该成员表，并追踪其中的引用。
      其他未登记在该成员表中的原生状态/引用由 NativeObject 自行管理；初版
      不为任意 C++ 成员变量提供自动扫描。
- 宿主通过 `RegisterNativeObject(shared_ptr<NativeObject>)` 登记需要被 GC
      扫描的原生对象。VM 保存弱引用；登记表达到自身阈值时清除过期项，完整 GC 也会在扫描时清理。
      清理后按剩余登记数加上 `max(1024, 剩余登记数)` 设置下次阈值。登记时清表不会触发脚本 GC。
      NativeObject 的 GC 可见成员由专用 setter/移除接口维护，不扫描任意
      C++ 字段。NativeObject 本体由 C++ `shared_ptr` 持有，不由 ScriptObject GC 释放。
      string 生命周期见 1.2 节。公开宿主 API 返回
      的 GC 对象需由根句柄持有，VM 销毁后句柄失效，重复释放为 API 误用。
- `AddToRoot(Value)` 返回不可复制、可移动的 `RootHandle`；析构或一次
      `Reset()` 解除根。VM 销毁后读取句柄报 API 错误。裸 ScriptObject Value
      在下一次 GC 后可能失效；宿主不可在未持根时跨 GC 使用它。
- 收集器从函数对象、全部模块全局表、宿主根句柄、登记的
      NativeObject 成员以及自动收集时的物理寄存器、原实参副本和挂起的 setter 输入开始标记，沿
      ScriptObject 的字段、成员和数组元素遍历，清除未标记对象。宿主显式收集
      仍只发生在空闲安全点，因而没有活跃帧。
- `GetGcStatistics()` 提供 ScriptObject 总数、老对象数、记忆集大小、成员数、估算字节数、分代收集次数、
      累计分配/回收数和下一对象数阈值。估算值不包含所有 C++ 分配器开销、
      NativeObject 本体或引用计数字符串，不承诺精确总内存占用。

---

## 3. 字节码格式（Bytecode ISA）

每条指令占 8 字节，包括 opcode、flags（各 8 位）、A（16 位）及一对 16 位操作数 B/C 或一个 32 位立即数。PC 是函数内的指令槽索引。每个函数最多使用 65,536 个寄存器，包含形参和所有局部变量。磁盘编码见 [SPEC-artifacts.md](SPEC-artifacts.md)。

### 3.1 指令和控制流

公开操作码在 [Runtime.h](include/Feather/Runtime.h) 中顺序定义，各操作数的格式、用途与允许的标志见 [指令描述表](src/Bytecode/Instruction.h)。算术、比较和成员读取从源寄存器取值，成功后写入目的寄存器。成员赋值返回 setter 的实际结果。普通跳转使用 32 位有符号位移，融合比较分支使用 16 位有符号位移，均相对于下一条指令。远距离条件边使用反向条件跳过一条长跳转。

编译器在函数内预先分配局部槽，按词法范围绑定名称，在局部槽之后分配临时寄存器。接收者、键和实参按源码顺序求值。点调用先执行 ResolveMethod，再计算显式实参。在同一基本块内，编译器可以把已证明无异常的临时副本替换成原寄存器。源被改写后禁止替换，连续实参窗口保留原布局。空返回使用无操作数的 ReturnNull，直接返回 null。

计数循环先检查入口条件，短回边可用 `IncrementBranchLessConst A, K, delta` 将 A 加一、按 number 写回，并在结果小于常量 K 时跳转。`GetIndexOffset A, B, C` 将 flags 解释为有符号 8 位偏移，用 C 的数值加偏移读取 B 的成员。`MinAssign A, B` 仅在 B 严格小于 A 时复制 B，保留所选值的类型及有符号零。SetField、SetIndex 的 Discard 标志丢弃成功结果，保留输入寄存器并传播 setter 错误。

### 3.2 调用、错误和资源

普通调用窗口保存目标和连续实参。脚本被调函数直接将实参区域作为自己的寄存器起点。直接调用脚本闭包也复用此区域，按需保存原实参，再为捕获值腾出前缀并填入创建时的快照。绑定参数、工厂和 Invoke 等需要转发的调用仍按目标约定整理实参。调用者的局部变量和需要保留的临时值均位于窗口之前。返回时丢弃整个窗口及其后缀，并按指令约定写入结果或丢弃成功结果。含默认值、额外参数与原实参查询的规则见 5.1 节。

`CallGlobal` 的窗口从第一个实参开始，A 同时是返回寄存器。指令按调用点缓存全局变量的地址，每次调用都读取当前值。源码中的显式实参可能在求值期间修改绑定或抛出错误，调试器也能在指令边界修改绑定，因此编译器保留这些调用原先的目标求值顺序。

验证器在控制流图上反向计算每个 PC 入口处活跃的临时寄存器，涵盖隐式窗口、回边和异常保护区保留的前缀。分析超出预算时保留全部槽位。函数入口初始化局部变量和可能先读后写的临时槽。若调用后的代码可能读取已消费的窗口，返回时仍将对应后缀清为 null。其余死槽可保留旧位模式，不能读取或作为 GC 根。GC 从当前指令的入口状态扫描局部变量和活跃临时值，并清空扫描范围内的死槽。挂起的调用方只扫描调用窗口之前的部分。

保护区外直接返回的普通调用可以标记 Tail，保留随后的 Return。实参数量匹配且可借用、当前帧无需额外返回处理、没有调试观察和指令预算时，VM 可原地复用帧。启用额外的返回类型检查时，VM 保留调用帧以验证返回值。

异常表按外层优先排列，保护范围为半开区间。故障处理从内层开始检查发生故障的指令；跨帧回溯时检查调用点。匹配后清空该帧临时寄存器，将解除抛出标志的 Error 写入 catch 局部槽。VM 故障与预算耗尽仍抛宿主异常。

同一个分派循环执行源码编译、反序列化、调试求值和宿主构造的程序。每条取出的指令消耗一个预算单位，宿主重入共用当前预算。断点、GC 安全点及预算检查位于指令边界。VM 在私有快照上执行已验证的指令，各函数实例按 PC 缓存字段槽、方法目标与全局绑定地址。缓存独立于产物及其指纹。

模块校验检查每个脚本字段的字面默认值。导入枚举先按声明成员表校验，实例布局首次绑定时按已解析的类型再检查，然后缓存默认槽值。原生类的属性由宿主提供，属性类型记录在类声明签名中。VM 在发布模块时独立复制类布局与函数原型。活动函数和实例共享只读模块，导入初始化只绑定 VM 本地的类型身份。

---

## 4. 编译流水线（Compiler Pipeline）

- 保留 AST 中间表示：lexer → parser → AST → 字节码生成，最后校验模块。
- 词法 token 与 EBNF 文法见独立的 [SPEC-syntax.md](SPEC-syntax.md)。
- AST 第一版包含字面量、名称、对象创建、成员访问、调用、一元/二元运算、
      赋值，以及声明、返回、条件、循环、块、表达式语句和顶层函数声明。

### 4.1 作用域与变量解析

- 变量仅有局部和全局两种，不含 upvalue；形参和块内 `var` 分配独立局部槽位，
      编译期按词法作用域解析，内层可遮蔽。离开作用域后槽位不复用。
- 顶层 `var` 和未解析为局部的名称使用当前函数所属模块的字符串键全局表；顶层声明函数
      在初始化函数中先绑定到该模块全局，再执行顶层语句。编译结果由模块、初始化函数、
      函数名到常量索引的映射及显式导出名组成，见 `Feather/Program.h` 与 [SPEC-modules.md](SPEC-modules.md#文件模块)。

---

## 5. 运行时语义

### 5.1 函数调用约定

字符串、ByteBuffer 和数组的绑定方法在编译和运行时使用同一份参数及返回类型声明。函数类型检查允许省去末尾的可选参数，也允许调用方要求显式提供这些参数。数组方法按接收者的实际元素类型解析 T 和 Array<T>，比较时保留模块内的类型身份。裸 Array 的绑定方法也接受元素为 dynamic、切片结果为 Array 的签名，写入仍检查接收者的实际元素类型。校验签名不执行方法体。

脚本函数调用在所有构建配置下校验形参，包括宿主 `Run` / `Call`、动态调用、反射、`vm.Invoke` 和原生回调。校验覆盖省略参数的默认值、活跃 byref 引用的实际值及声明的可变参数。类型不符时在执行函数体前返回或抛出 Error。Meson 的 `type_contracts` 选项控制额外的脚本返回值检查，默认在 Debug 构建启用。显式 `as` 始终检查实际值。

- 仅支持位置参数，函数固定返回一个值。
- 赋值是表达式，成功时留下被写入的值；语言层写入失败时留下 Error。
      丢弃成功结果的调用仍会传播抛出的 Error。
- 实参不足时，形参取声明的默认值或 `null`。默认值只允许 null、bool、number、byte 和 string 常量。其余局部槽位初始为 null。
- 调用帧保留实参，含超出形参数量的值，并将它们纳入 GC 根扫描。读取接口见 [当前函数的实参](SPEC-modules.md#当前函数的实参)。
- 不支持多返回值。
- 调用帧结构及 Return 语义见 3.2 节。局部变量占用固定寄存器，可由运算直接写入或由 Move 复制。
      全局变量存入 VM 私有的字符串键哈希表；全局名称索引必须引用 string
      常量。`GetGlobal` 读取不存在的名称返回新 Error；`SetGlobal` 创建或覆盖。
- 调用不可调用的值时返回 Error。
- 普通 number 相等比较遵循浮点语义：NaN 不等于自身；`+0` 等于 `-0`。
- 普通赋值操作成功时留下右侧值，失败时留下 Error；独立的赋值语句
      可以丢弃成功结果，操作失败时进入异常处理。

### 5.2 错误处理

枚举值在寄存器中使用 number 表示，同模块成员读取折叠为常量。运行时枚举类型检查按成员值匹配。类型描述符按 VM 缓存，脚本类、接口及枚举按链接后的定义模块和表索引标识，原生类按 VM 内注册类型标识。反射数组每次返回新容器，数组元素共享只读元数据对象。

脚本创建的 Error 是普通对象，可以返回、比较并读取 message。throw 指令和失败的运算会抛出 Error，转入最内层匹配的 catch；跨调用传播时保留首次故障的源码位置。catch 绑定接收普通 Error，再次 throw 可继续传播。

安装调试控制器时，VM 在故障指令同步调用 OnError，并区分操作故障与函数返回的失败结果。待处理的 Error 独立于可编辑局部变量。指令 PC 和调用点均以函数内的槽索引表示。

- Error 仅表示语言层操作错误。OOM、VM 内部故障及宿主故障不进入语言的
      Error 体系；由宿主自行处理，或走 VM 的致命故障路径。

源码诊断由编译器和 VM 提供。编译器生成可选的内存指令位置表，也可写入独立 `.fbs`；VM 为首次观察到的 Error 记录每 VM 独立来源，宿主通过 `Vm::GetErrorLocation(value)` 查询。执行预算、分配和宿主回调等未捕获故障继续抛原有 C++ 异常，宿主可在捕获后通过 `Vm::GetFaultLocation()` 查询位置。最外层新执行会清除上次故障位置；继承 `std::exception` 的同一异常穿过宿主重入时保留内层位置，宿主改抛的新异常标在当前调用点。这些位置不进入 Error 值本身，也不改变 Error 的普通值语义。普通来源查询记录对象的首次位置；Error 调试事件观察每个结果边界，两者相互独立。

通用嵌入式调试见 [SPEC-debugging.md](SPEC-debugging.md)。核心在指令前安全点及 Error 结果边界调用可选 `VmDebugController`，并提供回调期间有效的帧、全局和对象属性视图；默认检查为只读，受控调试接口可修改槽位/global/属性，或在同一 VM 中运行由上层编译好的临时表达式函数。临时执行屏蔽安全点、Error 与结束回调，避免递归进入控制器；它仍使用当前 VM 的预算，调试宿主应保证传入值归属正确。JSON 命令、暂停等待、表达式编译和宿主 channel 位于可剥离的调试实现。暂停时执行帧仍在 `ExecutionState` 中，继续作为 GC 根；协议线程不得直接访问该上下文。

### 5.3 条件真值与数值边界

> 条件不要求 bool；编译器无须做静态类型推断。条件分支在运行时按以下
> 规则将条件值解释为 true/false。此处定义的真值不改变该值本身的类型。

| 值类型 | 条件真值 |
|---|---|
| `null` | false |
| `bool` | 其自身的 true/false |
| `byte` | 0 为 false，1～255 为 true |
| `number` | `+0`、`-0` 为 false；其他有限非零数及正负无穷大为 true |
| `string` | UTF-8 字节长度为 0 时 false，否则 true |
| `object` | true；包括 Error、ScriptObject、NativeObject |

- NaN 的条件真值为 true；number 中只有 `+0` 和 `-0` 为 false。
- 不存在脚本可观察的“无效 Object 引用”值；缺少对象使用 `null`。
      因此 object 的条件判断不检查底层指针是否仍有效。
- Error 是普通 object，故在条件中按 object 规则为 true；`if (error)`
      不表示错误检测。需要显式检查其类型或字段。
- 普通相等比较中 `NaN == NaN` 为 false，`+0 == -0` 为 true；
      ScriptObject 的 key 规则另见 1.5 节（NaN 禁止作 key）。
- `Equal`：同类型的 null、bool、number、byte 按值比较，string 按 UTF-8
      字节内容比较，object 按对象身份比较；不同顶层类型返回 false，但 byte/number 按无损数值提升后比较。
      NaN 不等于任何数，`+0` 等于 `-0`。
- 源码 `a != b` 是 `a == b` 结果的布尔取反；编译器生成 `NotEqual`，其 NaN、跨类型和对象身份比较规则与 `Equal` 一致。
- `Less` 和 `LessEqual` 对 number/byte 无损提升后分别执行 `<` 和 `<=`。源码 `>` 和 `>=` 先从左到右求值，再交换指令的源寄存器。任一操作数为 NaN 时四种比较均返回 false。正负零之间严格比较为 false，非严格比较为 true。非数值操作数抛出 Error。
- 编译器仅允许同一枚举类型的成员直接比较，运行时按底层有符号整数的精确 number 值排序，同值别名相等。
- `Add` 对 number/byte 数值组合执行 IEEE 754 双精度加法，对 string/string
      执行字节拼接；不做隐式转换。`Sub`、`Mul`、`Div`、`Negate` 接受 number 或 byte，
      结果采用 IEEE 754 双精度；除以零可得到无穷大或 NaN，不生成 Error。
      其他非法操作数组合生成新 Error。

---

## 6. 嵌入式 API（Embedding API）

- 内部实现与主要嵌入接口使用 C++、面向对象风格和帕斯卡命名。
- 第一版只提供 C++ 嵌入 API，不提供 C ABI。宿主跨 GC 时点持有
      ScriptObject 使用 `AddToRoot(Value) -> RootHandle`；句柄不可复制、可移动，
      析构或 `Reset()` 自动解除根。重复 Reset 为 API 误用；VM 销毁后句柄失效。
- 独立宿主函数通过 `Compile` 的 `HostGlobals` 提供签名，手工构造模块时可用
      `DeclareBinding` 在可写全局槽上声明函数类型。宿主实现 `NativeObject` 的
      `IsCallable()` 和 `Call(args)`，并通过 `RegisterNativeFunction` 绑定该名称。
      注册时必须找到函数声明，每次调用都会核对实参和返回值。原生模块声明的参数、
      返回值、字段和导出值也都需要类型。动态值使用 `dynamic`，无返回值的回调使用
      `void`。其他持有 GC 可见成员的原生对象通过 `RegisterNativeObject`
      登记，再使用专用 GC 可见成员 setter/移除接口。
- 宿主对象通过 `Vm::CreateNativeObjectType` 管理类型身份、创建和销毁；单例命名空间与静态函数可使用 `NativeSingletonType`。
- `Vm(shared_ptr<Module>, MaxScriptObjects, MaxInstructionsPerInvocation)` 构造时验证并冻结模块；
      析构销毁 VM 堆及全局状态。宿主用 `Run(functionConstantIndex, args)`
      调用主模块入口。`GetGlobal(name)`/`SetGlobal(name, value)` 访问主模块全局表；
      未定义全局读取返回新 Error。宿主负责传入本 VM 的 ScriptObject 和脚本函数，可在入口显式调用 `Vm::ValidateOwnedValue` 检查归属。
- 宿主对返回 Value 先看顶层类型，再看 `GetObjectType()` 或 `IsError()`；
      Error 的 `message` 可通过其 `get_member` 或 C++ ErrorObject 接口读取。
      语言 Error 是正常返回值；无效模块/API 误用与 `std::bad_alloc` 走 C++
      异常通道。`Compile(source)` 返回 `CompiledProgram`；宿主用其模块构造 VM，
      注册 native 后调用 `Initialize(vm)` 一次，再按 `Functions` 映射调用脚本函数。该接口仍处
      实验阶段。`SerializeProgram` / `DeserializeProgram` 处理实验版磁盘模块，
      格式及严格加载边界见 [SPEC-artifacts.md](SPEC-artifacts.md)。
- 编译器将顶层导入声明编译为对模块内部全局函数 `#` 的调用。宿主通过 `RegisterModuleImport(vm, callback)` 为每个 VM 注册一次解析函数。
- 单 VM 多文件模块通过 `LoadModule` / `RunModule` / `InitializeModule` 维护私有全局和代码身份；
      `RegisterModuleImport` 是另一种宿主适配器，可返回同一 VM 的脚本值。VM 不读取文件，
      逻辑模块 ID、`export`、循环初始化、GC 边界见 [SPEC-modules.md](SPEC-modules.md#文件模块)。
- 调试钩子以 `Vm::SetDebugController` 注册；`VmDebugController` 接收安全点、
      Error 结果边界和执行结束回调，Error 来源区分 Operation / FunctionReturn。

---

## 7. 协作式空闲服务

宿主 `Vm::RegisterIdleHook(function<Value(double remainingSeconds)>)` 返回共享注册令牌；保留令牌即保持注册，释放即注销，VM 只弱持有令牌。服务必须执行有限、非阻塞工作并返回 bool（是否完成工作）或 Error。注册上限 1024，注册仅属于该 VM。

`Vm::Idle(seconds, monotonic, wait)` 在单调 deadline 内轮转服务；宿主可提供时钟/等待器，默认使用 steady_clock 和真实 sleep。无服务时等待剩余时长，无工作时每轮最多等待 5 ms。每次最多 256 次服务调用，达到上限后只等待剩余时间；截止时间前停止启动新工作。Idle(0) 给一个服务一次机会。回调不能被时间预算抢占，超时回调可能使 Idle 超时；嵌套 Idle 只等待，不递归派发。调度中的注销安全，新增服务下一轮生效。

`Vm::Call(value, args)` 使用已有 callable 规则，校验 VM 归属并固定参数根；脚本回调的嵌套 Execute 共用外层 InstructionsRemaining，不重置配额。嵌套调用期间沿用现有禁止重入 GC 的边界，对象分配硬上限仍生效。IsCallable 可预检注册值。脚本 Error 由 Idle 原样返回并停止该轮；抛出的故障通过 IdleCallbackFault 携带原异常继续传播。time 的 Sleep/SleepUntil 已接入该机制。

## 8. byte 的存储边界

脚本转换见 [byte 转换](SPEC-syntax.md#byte-转换)。C++ `Value::Byte(double)` 越界或收到非整数时抛 `invalid_argument`。`AsByte()` 仅接受 byte，`AsNumber()` 可无损读取 byte，`IsNumeric()` 接受两类数值。

ByteBuffer 的每个元素占 1 字节。存储固定长度且可写，写入保持底层地址稳定。`Set`、`Fill` 和 `CopyFrom` 在写前验证完整区间，清除与目标字节重叠的 FFI 指针字段记录。零长度写入保留记录。`CopyFrom` 和 `Slice` 仅复制字节，复制指针的位模式不会延长其所有者的生命周期。需要保留指针所有者时使用 `stdio.IO.ByteBufferView(buf).SetPointer`。数组和类字段可按元素或字段类型紧凑存储。通用栈槽和动态值使用带标记的 VmValue。

## 模块声明与泛型实例

冻结的模块包含类型表达式、声明绑定、类成员契约和基类投影。VM 解析模块声明身份，并按类型种类、声明和子描述符驻留 `TypeDescriptor`。`Box<T>`、`Map<K,V>` 和 `Array<T>` 使用相同的 `Apply` 节点和替换规则。具名类实例引用其实际描述符。同一声明的各实例共享函数常量和方法代码。同一实例化的形状、替换后的字段类型及默认值在 VM 内复用，字段缓存守卫该形状。 字段使用按声明顺序对齐的字节偏移，派生类保留基类前缀。类型参数字段预留一个字宽，实例化时选择实际表示。GC 只遍历布局记录的装箱字段偏移。

初始化器通过 `PublishDef` 发布声明指定的函数常量。验证器检查发布位置、绑定种类和目标，拒绝对 `Def` 的普通全局写入。宿主、原生注册和调试器经相同的绑定检查。可变调用目标使用 `Var`。

`IsType` 和 `CheckType` 引用映像类型表。静态泛型工厂携带类型环境，实例方法及构造器从接收者取得环境。类型参数经基类或接口投影后替换。显式类型的脚本数组可以携带应用描述符，数组继续使用现有 boxed 元素存储。元素写入契约与原生数组生产方迁移属于里程碑 1D。
