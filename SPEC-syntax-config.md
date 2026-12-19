# Feather 可配置语法规范（`.fgrammar`）

本规范定义 Feather 的**外挂式可配置语法前端**。
核心原则：**Feather 原生手写 `Lexer` + `Parser` 保持不变**；自定义语法配置文件仅作为可选前端，经由通用的可配置词法器 + Packrat/Pratt 语法引擎，最终产出与原生前端完全一致的 `ProgramAst`，复用后续全部语义分析、字节码生成、VM、JIT 与 AOT 管线。

> **关于词法匹配的重要说明**：`[lexer]` 采用**结构化词法配置**，**不是正则表达式引擎**。注释前缀、字符串引号与转义模式、换行与缩进块、数字字面量、标识符字符集以及关键字/多字符符号（按最长前缀自动从 `[operators]` 与 `[grammar]` 提取）均由内置固定状态机处理，不引入 `std::regex` 或第三方正则库，确保零外部依赖、线性时间与跨平台一致行为。

---

## 一、配置文件格式与结构总览

配置文件使用极简 TOML 子集（UTF-8，支持 `#` 注释、表头 `[section]`、字符串/布尔/整数/数组/内联表 `{ k = v }`），由 6 个顶层区块组成：

| 区块 | 职责 |
| :--- | :--- |
| `[meta]` | 方言名称、版本、关联文件扩展名 |
| `[lexer]` | 结构化词法规则（注释、引号、换行/分号、缩进块、大小写、字面量关键字） |
| `[types]` | 脚本类型名映射表（映射到 Feather 规范类型名，如 `number` / `string` / `bool` / `void`） |
| `[ffi_types]` | FFI ABI 类型映射表（映射到 `Foreign::Lookup` 规范名，如 `i32` / `ptr` / `cstr`） |
| `[operators]` | 表达式运算符表（`prefix` / `infix` / `type_infix` / `postfix`），驱动内置 Pratt 解析器 |
| `[grammar]` | PEG 有序选择文法规则与 Feather AST 原语映射 |

---

## 二、各区块详细规范

### 1. `[meta]`
```toml
[meta]
name = "dialect-name"
version = 1
extensions = [".ext"]
```

### 2. `[lexer]`（结构化词法配置，非正则）

| 字段 | 类型 | 默认值 | 说明 |
| :--- | :--- | :--- | :--- |
| `keyword_case_sensitive` | `bool` | `true` | 关键字、字面量及 `[types]`/`[ffi_types]` 是否区分大小写 |
| `identifier_case_sensitive` | `bool` | `true` | 普通标识符是否区分大小写（建议保持 `true` 以兼容标准库与跨模块调用） |
| `unicode_ident` | `bool` | `false` | 是否允许非 ASCII UTF-8 字节出现在标识符中（如中文变量名/函数名） |
| `statement_terminator` | `"semicolon" \| "newline"` | `"semicolon"` | 为 `"newline"` 时发出 `NL` token 并折叠连续空行 |
| `indentation_blocks` | `bool` | `false` | 开启后维护缩进栈，自动发出 `INDENT` / `DEDENT` 虚拟 token（用于 Python 风格） |
| `paren_ignores_newline` | `bool` | `false` | 开启后在 `()` / `[]` / `{}` 内部忽略 `NL`、`INDENT`、`DEDENT` |
| `line_continuation` | `string` | `""` | 行尾续行符（如 VB 的 `"_"`、Python 的 `"\\"`） |
| `line_comments` | `string[]` | `["//"]` | 行注释前缀列表 |
| `block_comments` | `string[][]` | `[]` | 块注释起止对，如 `[["/*", "*/"]]` |
| `string_quotes` | `string[]` | `["\""]` | 允许的字符串定界符（如 `["\"", "'"]`） |
| `string_escape` | `"backslash" \| "doubled"` | `"backslash"` | 转义方式：反斜线转义或双写引号转义 |

子表 `[lexer.literals]` 定义语言内建常量关键字：
```toml
[lexer.literals]
true  = "True"
false = "False"
null  = "None"
```

### 3. `[types]` 与 `[ffi_types]`
- `[types]`：左侧为方言写法，右侧为 Feather 规范类型名（`number` / `string` / `bool` / `byte` / `dynamic` / `void` / `object` / `Array`）。未命中的名称按普通用户类型/类/枚举名保留。
- `[ffi_types]`：左侧为方言 ABI 类型名，右侧为 `Foreign::Lookup` 规范名（`i8`..`u64`、`f32`、`f64`、`ptr`、`cstr`、`void`）。

### 4. `[operators]`（驱动内置 Pratt 表达式解析器）
分为 4 张子表，优先级 `prec` 为正整数（越大越优先），`assoc` 为 `"left"` 或 `"right"`：
- `[operators.prefix]`：一元前缀运算符，`op` 取 Feather 运算符名（`Minus` / `Not` / `BitNot`）。
- `[operators.infix]`：普通二元运算符（`Plus` / `Minus` / `Star` / `Slash` / `Mod` / `Equal` / `NotEqual` / `Less` / `LessEqual` / `Greater` / `GreaterEqual` / `And` / `Or` / `BitAnd` / `BitOr` / `BitXor` / `ShiftLeft` / `ShiftRight` / `Assign` 及复合赋值）。支持空格分隔的多词运算符。
- `[operators.type_infix]`：右操作数为 `type_ref` 而非 `expr` 的运算符（对应 `Is` 与 `As`）。
- `[operators.postfix]`：后缀链规则数组或命名规则表（按定义顺序匹配），`$lhs` 引用左侧表达式，用于 `.member`、`[index]`、`(args)`、泛型实参 `(Of T)` / `[T]`。

### 5. `[grammar]` 模式语法
每条规则是候选分支数组，按 **PEG 有序选择**（先写先试）匹配；引擎使用 **Packrat 记忆化** 保证线性时间，并记录**最远失败位置**以输出精确行列诊断。

| 模式元素 | 含义 |
| :--- | :--- |
| `'kw'` | 匹配关键字或符号字面量（受 `keyword_case_sensitive` 控制） |
| `Ident` / `Number` / `String` | 内置词法终结符 |
| `NL` / `INDENT` / `DEDENT` | 换行与缩进块虚拟终结符 |
| `expr` | 调用内置 Pratt 表达式解析器（原子项由 `atom` 规则提供） |
| `$var:rule` | 匹配 `rule` 并绑定到变量 `$var` |
| `x?` / `x*` / `x+` | 可选（0 或 1 次）/ 0 或多次 / 1 或多次 |
| `sep(rule, ',')` | 分隔符列表（允许空时加 `?`） |
| `sep_trail(rule, ',')` | 允许末尾多余分隔符的列表 |
| `&(pattern)` / `!(pattern)` | 正向前瞻 / 负向前瞻（不消耗 token） |

### 6. 内置 Feather AST 构造原语白名单（`emit`）

- **程序与模块**：`Program(items)`、`Import(alias, path)`、`Export(decl)`、`Noop()`
- **声明**：
  - `Function(name, params, return_type, body)`
  - `Param(name, type, default, byref)`
  - `Var(name, type, init)`
  - `TypeAlias(name, type)`
  - `Enum(name, members)`、`EnumMember(name, value)`
  - `Class(name, type_params, parent, interfaces, members)`
  - `Interface(name, type_params, bases, members)`
  - `Field(name, type, init, access)`
  - `Method(name, params, return_type, body, access, static, override)`
  - `Constructor(params, body, access)` *(自动填为所在类名)*
  - `MetaMethod(kind, params, return_type, body, override)` *(`"index"` / `"index_set"` / `"call"`)*
  - `ForeignFunction(name, lib, symbol, params, return_type)`
  - `ForeignCallback(name, params, return_type)`
  - `ForeignParam(name, type, byref)`
- **语句与控制流**：
  - `Block(stmts)`、`ExprStmt(expr)`、`Assign(target, value)`
  - `Return(value)`、`If(cond, then, elifs, else)`、`Elif(cond, body)`
  - `While(label, cond, body)`、`For(label, init, cond, step, body)`、`ForRange(label, var, start, stop, step, body, inclusive)`
  - `Break(label)`、`Continue(label)`
  - `Try(body, catch_name, catch_body, finally_body)`、`Throw(expr)`
  - `SelectStmt(value, cases, default)`、`SelectExpr(value, cases, default)`、`CaseArm(labels, body)`、`Out(value)`
- **表达式与类型**：
  - `Literal(tok)`、`Bool(v)`、`Null()`、`Name(id)`、`This()`、`Super()`
  - `Member(target, name)`、`Index(target, index)`、`Call(callee, args)`、`Arg(value, byref)`、`TypeArgs(target, args)`、`ApplyChain(base, chain)`
  - `ArrayLiteral(items)`、`ObjectLiteral(entries)`、`ObjectEntry(key, value)`
  - `Unary(op, value)`、`Binary(op, left, right)`、`TypeOp(op, left, type)`
  - `ByteCast(expr)`、`NewObject()`
  - `Lambda(captures, params, return_type, body)`、`Capture(name, value, is_this)`
  - `MapType(id)`、`ApplyType(base, args)`、`FuncType(params, return_type)`、`MapFfiType(id)`

---

## 三、文件头属性指令（`// <!key value>`）

源码文件可在文件开头使用连续的 `// <!key value>` 注释行声明文件级属性（目前内置识别 `syntax`）：

```vb
// <!syntax vb-like.fgrammar>
// <!aabb xxx>
Sub FunctionA(Param1 as Number)
    Exit Sub
End Sub
```

### 解析规则
1. 从第 1 行（允许跳过可选 UTF-8 BOM）开始逐行扫描，**遇到第一行不符合标准的行即立即停止扫描**（包括空行、普通注释、带尾部额外文本的行、代码行等）。
2. 单行合法格式：`[水平空白] // [水平空白] <!key 水平空白+ value [水平空白]> [水平空白]`
   - `!` 与 `key` 之间**不能有空白**（`key` 匹配 `[A-Za-z_][A-Za-z0-9_-]*`）；
   - `value` 不能为空且不能包含 `>`；
   - `>` 之后只允许水平空白，出现任何非空白文本则该行不合法并立即终止头部扫描。
3. 合法头部属性行在进入可配置词法器前会被替换为**等字节数空格（保留换行符）**，既不会干扰非 `//` 注释方言（如 VB / Python），也保证后续报错行列号与字节偏移完全准确。
4. 路径解析与优先级：
   - 命令行显式传入 `--syntax` 时覆盖文件头；
   - 未传 `--syntax` 时自动读取 `// <!syntax ...>`，先相对于当前 `.fe` 目录查找（无扩展名时自动补 `.fgrammar`），再查可执行文件旁边的 `syntaxes/` 目录；
   - 多模块互相 `import` 时，每个 `.fe` 文件各自解析自身的文件头，支持原生 Feather、VB 风格、Python 风格在同一项目中无缝混编互调。

---

## 四、集成方式与构建选项

- **Meson 构建开关**：`option('custom_syntax', type : 'boolean', value : true)`；关闭时不编译可配置前端，产物增量 0 字节。
- **C++ API**：
  - `Feather::ParseSourceDirectives(Source)`：解析源码开头连续的 `// <!key value>` 属性。
  - `Feather::CompileWithSyntax(Source, GrammarConfig, Resolve, HostGlobals)`（不传配置或调用 `Feather::Compile` 时始终走原生手写前端）。
- **CLI 用法**：
  - `feather run <source.fe>`（自动读取文件头 `// <!syntax ...>`）
  - `feather run --syntax <config.fgrammar> <source>`（显式指定/覆盖语法配置）
  - `featherc [--syntax <config.fgrammar>] <source> -o <output.fbc>`
- **内置参考配置**：见 `syntaxes/` 目录（`vb.fgrammar`、`py.fgrammar`、`lisp.fgrammar`、`epl.fgrammar`、`lua.fgrammar`、`verse.fgrammar`）。
