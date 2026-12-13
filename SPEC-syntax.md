# Feather 源码语法（第一版）

本规范定义 Feather 源码语法。运行时值、错误、真值、调用和对象语义以 [SPEC-runtime-design.md](SPEC-runtime-design.md) 为准。源码为 UTF-8；关键字、运算符及标识符限 ASCII，字符串内容允许 UTF-8。语法区分大小写。

## 命名约定

语言自带的全局操作使用小写和下划线，例如 `array()`。入口 `main` 和快捷行处理函数 `__quick_operator_*` 使用语言指定的拼写。模块名小写。库函数、脚本具名函数及公开方法使用 PascalCase，例如 `vm.GetArgumentCount()`、`items.RemoveAt(0)`。局部变量和参数使用 lowerCamelCase，公开属性沿用 PascalCase。普通标识符的命名是风格约定。

## 固定长度字节缓冲区

`ByteBuffer(n)` 分配 n 个初始化为零的字节。变量可以共享同一缓冲区，`Length` 为只读字节数。

```feather
var bytes = ByteBuffer(4);
bytes.Fill(65);
bytes.Set(1, byte(66));
bytes.CopyFrom(bytes, 2, 0, 2);
var text = bytes.Slice(1, 2).ToString(); // "BA"
```

`Get(index)` 返回 byte。写入值可以是 byte 或 0 到 255 的整数。偏移、长度均以字节计，非法范围产生 Error。`Fill`、`CopyFrom`、`Slice` 的长度默认值 -1 表示取至末尾，拷贝长度以源区间计算。

## 函数类型与类型别名

`typedef 名称 = 类型;` 在模块顶层声明编译期别名。别名可以引用稍后声明的别名。编译器拒绝循环引用，导出的函数签名在字节码中保存展开后的类型。

```feather
typedef Score = number;
typedef Transform = (value: Score) -> Score;

def Double(n: number): number { return n * 2; }
def Apply(f: Transform, n: Score): Score { return f(n); }

var transform: (number) -> number = Double;
var score = Apply(transform, 21);
```

参数名可逐项省略，只用于说明。函数类型按顺序匹配参数类型、`byref` 和返回类型。通过函数类型调用时须提供签名中的全部参数。`() -> void` 表示无参且无返回值，`(byref number) -> void` 表示通过引用接收一个数值。别名只在声明模块的类型位置可见。

顶层 `def` 创建不可变的模块绑定。给该名称赋值或复合赋值会产生编译错误。函数可以作为参数或返回值，也可以用 `var callback = MyDef` 创建可重绑的变量。函数内的同名局部变量按词法作用域解析。

## 泛型与实例类型契约

类和接口可以声明有序、无约束的类型参数。类的字段、实例方法、静态方法和元方法共用类声明的类型参数。目前顶层函数和方法不能声明独立的类型参数。普通函数可以接收或返回实例化类型。

```feather
interface Reader<T> { def Read(): T; }
class Box<T> : Reader<T> {
    var Value: T;
    def Read(): T { return this.Value; }
    static def Create(x: T): Box<T> {
        var b = Box<T>();
        b.Value = x;
        return b;
    }
}
class IntBox : Box<number> {}
var b = Box<number>.Create(7);
var nested = Box<Box<number>>.Create(b);
var xs: Array<number> = array();
xs.Add(b.Read());
var first: number = xs[0];
```

- 在类型位置可以嵌套类型实参，也可以限定模块名，如 `m.Map<string, Array<number>>`。连续的 `>` 分别结束各层实参。表达式中，名称或成员后的尖括号只有在组成完整类型列表且后接 `(` 或 `.` 时才作为实参解析。因此 `Box<number>()` 和 `m.Set<string>.Create()` 可以和 `f(a < b, c > d)` 共用同一语法。布尔表达式 `a < b && c > d` 从左向右短路求值。
- 类型实参按位置替换。不变的可写容器要求实参一致。`Box<number>` 可以赋给其声明实现的 `Reader<number>`。继承可写作 `extend Base<T> implement I<T>`，也可在冒号后列出一个基类和若干接口。编译器在替换实参后检查接口实现及 `override`。
- 省略类或接口的实参时，各类型参数取 `dynamic`。`Array` 保留既有渐进类型行为。显式的 `Array<T>` 在索引读取时产生 `T`，在索引写入以及 `Add`、`Remove`、`Insert`、`Contains` 和 `IndexOf` 调用时检查元素类型。`array()` 可在期望数组类型的位置创建相应的空数组。
- 同一泛型声明的各实例共享字段槽序，实例保存类型实参。编译器可为封闭的接收者生成专用方法字节码，按实参确定字段存储类型和字节偏移。动态调用、跨模块调用及超出特化预算的调用可执行共享方法。反射的 `type.Of` 返回类声明描述符，泛型实参由 `is` 和 `as` 检查。隐式字段默认值按实际类型生成，例如 `Box<number>.Value` 为 `0`，`Box<bool>.Value` 为 `false`，`Box<string>.Value` 为空字符串，可空类引用为 `null`。具体类型没有合法默认值时，实例化失败。普通赋值、索引写、反射及原始写入均在修改字段前检查实例契约。
- `x is Box` 检查声明身份。`x is Box<number>` 检查实参，`x as Box<number>` 在不匹配时当场失败。`IntBox : Box<number>` 保留基类投影，若基类实现 `Reader<T>`，该实例也满足 `Reader<number>`。嵌套应用逐层匹配。静态工厂和构造器使用隐藏的类型环境，脚本实参数量遵循原调用。
- 编译依赖模块时，编译器可从 `.fe` 或原生模块的 `.fdecl` 读取泛型声明，也可从 `.fbc v33` 的类记录读取泛型类签名。编译后的调用方可直接运行字节码。
- C++ 注册示例为 `auto map = registry.Class<MapStorage>("Map", {"K", "V"});`。注册方法、静态方法和属性时可以用 `map.Type("K")`、`map.Type("Array<K>")` 或 `map.Type("Map<K, V>")` 构造类型。使用 `map.Method("meta:index", ...)` 和 `map.Method("meta:index_set", ...)` 注册索引操作。`feather export-native` 会将类型参数和签名写入声明文件。

## 类、接口和类型标注

类可以在类体中声明 `class`、`interface` 和 `enum`。同一类内的嵌套类型、字段、实例方法和静态方法共用名称空间。嵌套类型可以前向引用，也可以继续嵌套。在声明它的类及其嵌套类型中可以使用短名，在类外使用完整路径。类型属于类对象，访问时无需创建外层实例。

```feather
export class Outer {
    def Make(): Inner { return Inner(); }
    class Inner { enum Kind { A, B } }
    class Box<T> { var Item: T; }
}
```

导入该模块后，`m.Outer.Inner()` 构造实例，`m.Outer.Inner.Kind.A` 读取枚举值。导出外层类后，嵌套类型仍遵循各层声明的访问权限。限定名由任意多段标识符组成，适用于变量和函数签名、基类和接口、`typedef`、泛型实参、`is` 和 `as`。例如 `var b: m.Outer.Box<number> = m.Outer.Box<number>();`。嵌套类型拥有独立的类型参数。引用泛型外层类的嵌套类型时，外层名称不带实参，例如 `Outer.Box.Entry<string>`。内层声明可以定义同名参数；直接使用外层类型参数会产生编译错误。嵌套枚举沿用枚举的转换和 `select` 穷尽性规则。反射返回声明路径，例如 `type.From(m.Outer.Inner).Name` 为 `"Outer.Inner"`。

原生 SDK 可以通过 `auto io = registry.Class<IO>("IO");` 注册外层类，再通过 `io.Class<Handle>("Handle")`、`io.ResourceClass<Resource>("Resource")` 或 `io.Enum("State", {{"Closed", 0}, {"Open", 1}})` 注册成员。类签名可使用注册结果的 `Key.Id`，资源类和枚举使用注册时返回的类型。嵌套原生类调用 `Constructor(parameters, callback)` 注册构造函数，在声明文件中表现为返回本类的静态工厂 `New`；脚本可以直接调用 `m.IO.Handle(...)`。原生模块导出工具将嵌套声明写入外层类体。

```feather
interface Damageable {
    def Hit(amount: number): number;
}

class Enemy implement Damageable {
    var health: number = 20;
    def Hit(amount: number): number {
        this.health = this.health - amount;
        return this.health;
    }
    static def Spawn(): Enemy { return Enemy(); }
}

class Boss extend Enemy {
    override def Hit(amount: number): number {
        this.health = this.health - amount * 2;
        return this.health;
    }
}

def Example(): number {
    var boss = Boss();
    var onHit = Enemy.Hit;
    onHit.Invoke(boss, 3);
    var value: dynamic = boss;
    var target = value as Damageable;
    return target.Hit(1);
}
```

- 类支持一个父类和多个显式接口。成员名称唯一。首次实现接口使用 `def`，覆盖继承方法使用 `override def`，参数类型、返回类型和默认实参须一致。父类已有的方法可以满足接口。
- `ClassName(args...)` 创建实例，先为全部字段设置基础默认值或常量初值，再执行构造流程，表达式的结果是该实例。基础类型字段默认分别为零、空字符串或 false，类、接口和 `object` 引用默认是 `null`。实例字段在类声明中确定。
- 类内的 `def ClassName(...)` 声明构造函数。泛型类和嵌套类均使用本类的简单名称，例如 `class Box<T> { var item:T; def Box(v:T) { this.item=v; } }`。每个类最多声明一个构造函数，支持类型标注、默认参数、`byref` 和提前执行 `return;`。构造函数不能声明返回类型、返回表达式、标记为 `static` 或 `override`，接口不能声明构造函数。
- 派生类构造函数可以用第一条语句 `super(args...);` 在同一实例上执行直接父类的构造函数。省略时编译器插入无参父类调用。未声明构造函数的类也遵循此规则。父类有必填参数时，派生类必须声明构造函数并显式传参。派生类的实例方法和构造函数可用 `super.Method(args...)` 调用最近的父类实现，跳过虚派发。
- 字段、方法、构造函数和嵌套类型默认为 `public`。在声明前加 `private` 将访问限制到声明类及其嵌套类型，`protected` 还允许子类访问。接口成员和接口方法的实现必须公开。覆盖方法可以扩大可见性，不能缩小可见性。父类私有方法不能被覆盖，子类可以声明独立的同名方法。
- 实例调用自动提供 `this`。保存方法时使用 `ClassName.Method`，通过 `ref.Invoke(receiver, ...)` 调用。引用保留虚派发。静态方法按普通函数调用。
- `var items: Array<T> = [];` 在每次分配类实例时创建独立空数组。元素类型按实例的泛型实参绑定，继承的数组字段也遵循此规则。
- `object` 接受开放对象和 `null`。字段 `var A: object;` 与 `var A: object = null;` 等价。赋值、参数、返回值及 `as object` 遵循同一规则。`null is object` 仍为 false。保存普通类实例时使用对应的类或接口类型。
- 类字段可以直接用对象字面量、`object()` 或类构造调用初始化，例如 `var options = { A: 123, B: 123 };`、`var data: object = {};` 和 `var child: Child = Child(7);`。每个实例独立求值。派生类先完成 `super(...)`，再按声明顺序执行本类的这些初值，最后执行本类构造函数的其余语句。没有显式构造函数时，编译器自动生成。直接或相互递归的字段构造会报编译错误。
- 参数、字段、局部变量和返回值接受类型标注。省略形参类型时，只有非空字面量默认值或匿名函数的上下文签名可以提供参数类型。否则必须写明具体类型或 `dynamic`。局部变量、全局变量和类字段可以从具体类型的初值推断类型。单独的 `null` 或动态读取不能确定变量类型。
- 函数体的所有返回路径一致时可以推断结果类型。只有空返回或没有返回值时推断为 `void`。返回值类型冲突、仅返回 `null` 或 `dynamic`、带值返回与隐式结束混合、递归调用依赖自身未确定的结果时，必须声明返回类型。接口方法和原生声明必须给出结果类型。
- 开放对象的字段读取和裸 `Array` 的下标读取产生 `dynamic`。例如 `var count = row.count as number;`，保存异构值则写 `var value: dynamic = row[key];`。调用开放对象的函数字段需要明确签名，如 `(row.visit as (number)->void)(count);`。将 `dynamic` 表达式用于具体类型的参数、赋值或返回值时，必须显式使用 `as T`。例如 `F()` 返回 `dynamic` 时，返回 `number` 的函数应写 `return F() as number;`。转换失败会抛出可捕获的 Error。
- 模块可以 `export class` 或 `export interface`。例如顶层声明 `import combat from "./combat";` 后可以写 `class Boss extend combat.Enemy`，或在形参位置写 `target: combat.Damageable`。CLI 从相对路径读取源码或字节码声明；顶层初始化按运行时导入顺序执行。嵌入宿主可以向 `Compile` 提供声明解析器。

## 词法

- 空格、制表符和换行分隔 token；词法器跳过 `//` 至行尾的注释，以及 `/*` 至第一个 `*/` 的块注释。块注释可跨行，不能嵌套；未闭合时在开头的 `/*` 报错。注释中的换行和字节仍计入源码位置。
- 标识符：`[A-Za-z_][A-Za-z0-9_]*`；保留字为 `def var export return if else while for select out case default break continue null true false object byte class interface extend implement this super public protected private override static as is dynamic import try catch finally throw declare byref enum typedef`。
- `import Name;` 等价于 `import Name from "Name";`。导入是顶层声明，模块路径必须是字符串字面量。别名在当前文件内可见。
- 数字：十进制 `DIGIT+ ('.' DIGIT+)? ([eE] [+-]? DIGIT+)?`，无符号；负号为一元运算。词法阶段拒绝超出有限 double 范围的字面量。
- 双引号字符串；支持 `\\`、`\"`、`\n`、`\r`、`\t`，其他反斜线转义报错。原始换行不得出现在字符串中；解码后的字节必须是合法 UTF-8。
- 普通语句以及 `break`/`continue` 以分号结束；块语句、函数声明、`if`、`while`、`for`、语句形式的 `select` 和快捷行后不加分号。

### 行首快捷调用

一行的第一个非空白字符若是 `#`、`$`、`&`、`>`，词法器把它识别为快捷调用。可在顶层或块中使用；缩进不属于正文，符号后直到未转义的 `//` 或行结束符之间的文本是唯一字符串实参。去掉正文末尾的空格和制表符，保留符号后的前导空格及正文内部空格；空正文允许。正文不解析引号、普通字符串转义或插值。只有 `\//` 有特殊含义：它产生字面量 `//`，不开始注释；其他反斜线原样保留。例如 `>https:\//example.com // 备注` 传入 `"https://example.com"`。

| 前缀 | 展开后的调用 |
|---|---|
| `#` | `__quick_operator_hash(text);` |
| `$` | `__quick_operator_dollar(text);` |
| `&` | `__quick_operator_ampersand(text);` |
| `>` | `__quick_operator_right_angle_bucket(text);` |

快捷行是调用语句，复用普通 `GetGlobal` 和带 Discard 标志的 `Call` 指令；四个目标都是普通全局可调用值，编译器不创建或访问 `Env`。成功结果按普通表达式语句规则丢弃，抛出的 Error 继续传播。编译结果用 `UsesQuickOperators` 标记该程序缺少同名顶层函数，需要宿主提供对应的 `__quick_operator_…` 函数，磁盘格式保留此标记。前缀只在物理行首的第一个非空白字符位置有效；同一行已有其他 token 后，`>` 和 `>=` 按普通比较运算符解析。

## 文法

以下 EBNF 中 `{ X }` 表示重复，`[ X ]` 表示可选；`IDENT`、`NUMBER`、`STRING` 是词法 token。

```ebnf
program       = { [ "export" ] function | [ "export" ] top_var | statement } EOF ;
top_var       = "var" IDENT [ "=" expression ] ";" ;
function      = "def" IDENT "(" [ parameter { "," parameter } ] ")" block ;
parameter     = IDENT [ "=" literal ] ;
block         = "{" { statement } "}" ;
statement     = "var" IDENT [ "=" expression ] ";"
              | "return" [ expression ] ";"
              | "if" "(" expression ")" block { "else" "if" "(" expression ")" block } [ "else" block ]
              | [ IDENT ":" ] "while" "(" expression ")" block
              | [ IDENT ":" ] "for" "(" [ declaration | expression ] ";" [ expression ] ";" [ expression ] ")" block
              | "try" block ( catchClause [ "finally" block ] | "finally" block )
              | "throw" expression ";"
              | selection | "out" [ expression ] ";"
              | ( "break" | "continue" ) [ IDENT ] ";"
              | block | expression ";" | QUICK_LINE ;
catchClause   = "catch" "(" IDENT [ ":" "Error" ] ")" block ;
selection     = "select" "(" expression ")" "{" { ( "case" expression | "default" ) ":" { statement } } "}" ;
expression    = assignment ;
declaration   = "var" IDENT [ ":" type ] [ "=" expression ] ;
assignment    = logicalOr [ ( "=" | "+=" | "-=" | "*=" | "/=" | "%=" | "&=" | "|=" | "^=" | "<<=" | ">>=" ) assignment ] ;
logicalOr     = logicalAnd { "||" logicalAnd } ;
logicalAnd    = bitOr { "&&" bitOr } ;
bitOr         = bitXor { "|" bitXor } ;
bitXor        = bitAnd { "^" bitAnd } ;
bitAnd        = equality { "&" equality } ;
equality      = comparison { ( "==" | "!=" ) comparison } ;
comparison    = typeTest { ( "<" | "<=" | ">" | ">=" ) typeTest } ;
typeTest      = shift { ( "is" | "as" ) type } ;
shift         = term { ( "<<" | ">>" ) term } ;
term          = factor { ( "+" | "-" ) factor } ;
factor        = unary { ( "*" | "/" | "%" ) unary } ;
unary         = ( "-" | "!" | "~" ) unary | postfix ;
postfix       = primary { "(" [ expression { "," expression } ] ")"
              | "." IDENT | "[" expression "]" } ;
anonymous     = "@" [ "[" [ capture { "," capture } [ "," ] ] "]" ]
                    [ "(" [ parameter { "," parameter } ] ")" ] [ ":" Type ] block ;
capture       = IDENT [ "=" expression ] | "this" ;
arrayLiteral  = "[" [ expression { "," expression } [ "," ] ] "]" ;
objectLiteral = "{" [ field { "," field } [ "," ] ] "}" ;
field         = ( IDENT | STRING ) ":" expression ;
primary       = arrayLiteral | objectLiteral | selection | anonymous | literal | IDENT | "object" "(" ")" | "byte" "(" expression ")" | "(" expression ")" ;
literal       = "null" | "true" | "false" | NUMBER | STRING ;
```

`QUICK_LINE` 是上文定义的整行词法 token，不参与普通表达式文法。

## 名称、作用域和执行

- 顶层允许函数声明及语句。`export` 只可修饰顶层 `var` 或 `def`，记录该模块公开的名字；在块内或其他语句前使用报编译错误。具名函数声明只允许在顶层；同名函数、同一作用域重复 `var`、重复形参均报编译错误。匿名函数可以显式捕获值。
- 形参和 `var` 占用函数局部槽位；块按词法作用域查找，允许内层遮蔽。离开块后名字不可见。其他标识符读写当前函数所属模块的字符串键全局表。顶层 `var` 声明该模块的全局名；顶层不支持局部变量。
- 赋值右结合，左边只允许标识符、点成员或方括号成员。赋值是表达式。`var` 无初值、`return;`、函数末尾和初始化函数末尾均产生 `null`。
- 函数默认参数只能是字面量，且带默认值的形参后面不允许无默认值的形参。调用参数从左到右求值，可用 [VM 实参接口](SPEC-modules.md#当前函数的实参) 读取。
- 编译结果包含一个模块、初始化函数索引、声明函数名到常量索引的映射及导出名表。宿主可用此模块构造主 VM，或调用 `CompiledProgram::LoadInto(vm, id)` 装入已有 VM，再以 `InitializeModule(vm, id)` 初始化；后者只执行顶层代码一次。主模块的 `Initialize(vm)` 接口仍可重复执行顶层代码。初始化先将所有声明函数写入所属模块的全局表，再按源码顺序执行顶层语句。因此函数可相互递归，顶层语句可调用任意声明函数。宿主随后可按映射索引调用函数。装入多个模块后的运行契约见 [SPEC-modules.md](SPEC-modules.md#文件模块)。
- `if`、`while` 和 `for` 条件遵循 VM 真值规则。`else if` 按顺序测试条件，只执行第一个命中的块。`for` 的初始化只执行一次；初始化中声明的变量在条件、循环体和更新表达式中可见。省略条件表示恒真。
- `break;` 退出最近的循环，`continue;` 开始其下一次迭代。`outer: for (...)` 和 `outer: while (...)` 为循环命名。循环体内的 `break outer;` 或 `continue outer;` 可穿过内层循环及选择分支，转向该循环。在 `for` 中继续时先执行更新表达式，再测试条件；在 `while` 中直接测试条件。活动循环的标签不能重名，相邻循环可以复用名字。标签只允许用于循环，跳转不能跨函数边界。
- `select (expr)` 只求值一次选择表达式，按源码顺序用 `==` 测试各个 `case`，首次命中即进入对应分支。没有命中时进入唯一的 `default:`（如有）。连续标签共享其后的分支体。每个分支有独立的词法作用域，执行完就离开整个选择。
- 语句开头的 `select` 按语句解析，结尾不加分号，可省略 `default:`，可用 `out;` 提前退出。在表达式位置（包括括号中）写 `select` 可取得分支值，如 `var text = select (n) { case 0: "zero"; default: Log(n); out "other"; };`。
- 表达式分支若恰好只有一条表达式语句，等同于 `out expr;`。其他分支的每条可达路径都必须产生值或通过 `break`、`continue`、`return`、`throw` 等转移离开。表达式形式必须有 `default:`，或以同一名义枚举的成员常量覆盖其所有不同的声明值。枚举别名只需覆盖一次。
- `out` 总是指向当前函数内最内层的选择，语句形式仅接受 `out;`，表达式形式仅接受 `out expr;`。产生值的分支共享上下文期望类型（例如 `Array<number>` 可传给分支中的 `array()`）。各结果同型时推断为该类型，混合类型或没有结果时必须提供上下文类型，需要异构值时可显式使用 `dynamic`。直接跳出的分支不参与结果类型合并。
- 标签支持 number、byte、string、bool、null 和枚举。静态类型已知时，标签须与选择表达式同型；number 和 byte 可混用。枚举按名义类型检查，同值别名可匹配。
- `&&`、`||` 的静态操作数类型为 bool。从左到右求值；`&&` 在左值为假时返回左值，`||` 在左值为真时返回左值，否则返回右值。`!` 按 VM 真值规则取反，结果为 bool。
- `%` 对 number 或 byte 求浮点余数，结果为 number，符号随被除数。除数为零或被除数为无穷时结果为 NaN。`~ & ^ | << >>` 接受 number 或 byte，将有限值向零截断并按 2³² 取模，非有限值视为零。结果是有符号 32 位整数对应的 number。位移量取低五位，右移扩展符号位。
- 复合赋值先求值并保存接收者和索引，读取原值，再求右侧并执行运算，最后写回并返回新值。`meta:index` 和 `meta:index_set` 分别参与读取和写入。按普通赋值规则检查结果类型，数值运算结果不能隐式窄化为 byte。
- `<`、`<=`、`>`、`>=` 同级且左结合，优先级低于加减、高于相等比较。操作数从左到右求值，结果为 bool。number 和 byte 可混合比较，byte 无损提升为 number。任一侧为 NaN 时四种比较均为 false。正零与负零相等。
- `!=` 与 `==` 具有相同优先级并左结合，其结果严格等于对应 `==` 结果的布尔取反。编译器可直接生成 `NotEqual` 或条件分支 `BranchNotEqual`。

## 诊断与边界

词法或语法错误、非法赋值目标、重复声明、过多形参/实参/常量/局部槽位、超过 256 层嵌套及字节码校验失败，均使编译失败，不产生可执行的部分模块。诊断至少包含源码字节偏移及行列；行列按 UTF-8 字节计数。编译器生成的每个函数最终由 `Module::Validate()` 校验。

编译成功时，内存函数原型可附带每条指令起始 PC 对应的源码字节偏移与行列，供 VM 查询 Error 来源。表达式操作一般对应运算符或调用符号；跨函数、跨模块返回保持原 Error 的来源。当前 `.fbc` 不保存位置表，可由独立 `.fbs` 提供。

## byte 转换

`byte` 是保留字，`byte(expression)` 是单参数内建转换，一般映射为 `ToByte`，合法的常量转换直接编码为 byte 常量，无需宿主注册。十进制字面量仍为 number；`byte(255)` 产生 byte，`byte(256)`、`byte(-1)`、`byte(1.5)` 与非数值输入在执行时产生 Error，与动态类型检查一致。空参数、多个参数或缺少括号属于编译错误。

默认参数另外允许常量形式 `byte(NUMBER)`，例如 `def send(x = byte(255))`；编译时检查范围和整数性。默认值不允许计算表达式或嵌套转换。普通转换可嵌套；`byte(byte(1))` 保留 byte。运行时运算提升和存储规则见运行时规范的 byte 条目。

### 类型查询

`value is Type` 按运行时值返回 bool，与 `as` 具有相同优先级，支持函数签名、类型别名及导入的限定名。null 只匹配 null。使用 `import type;` 和 `type.Of(value).Name` 查询运行时类型名。

## 枚举

`export enum State { Idle = -1, Busy, Done = 10, }` 声明名义类型。成员值为有符号 32 位整数字面量，省略时从零开始或取上一项加一。允许末尾逗号及同值别名，成员名唯一且至少有一项。枚举没有底层类型标注。
同一枚举类型的成员按底层整数值支持 `==`、`!=`、`<`、`<=`、`>`、`>=`，同值别名相等。不同枚举之间、枚举与 number 或 byte 之间不能直接比较。`State.Busy as number` 取得底层数值，`n as State` 检查数值是否属于已声明的成员，失败产生 Error。枚举字段默认取首项；可显式指定成员或有效的整数字面量。导入后使用 `m.State` 和 `m.State.Busy`。

## 匿名函数

表达式 `@(参数列表) { ... }` 产生普通的 Feather 函数值。零参数时可省略括号，`@{ ... }` 等价于 `@() { ... }`。函数体在调用时执行。参数、默认值和返回值遵循 `def` 的规则。全局名解析到定义模块。省略捕获列表或使用空列表（如 `@[]{ ... }`）时，直接复用函数常量，不分配闭包。

`@[x, sum = a + b](n: number): number { return x + sum + n; }` 从左到右在创建时求值。裸名字须是外层局部变量、形参或外层闭包的捕获值。`@[this]{ ... }` 保存当前实例，并保留定义处的成员访问权限。捕获名不得重复或与形参同名。捕获绑定只读，不能赋值或作为 `byref` 实参。捕获对象或数组会保存同一对象的引用，仍可修改其成员或元素。函数类型及 VM 的实参接口只包含调用者可见的参数。

```feather
var add = @(a, b = 1) { return a + b; };
var answer = @{ return add(41); };
var result = answer();
```

## 字符串

`string` 是不可变的 UTF-8 字节序列。两个字符串用 `+` 拼接，`==`、`!=` 和 `Equals` 按字节比较。所有字符串成员只读，名称区分大小写。编译器拒绝访问未知字符串成员和写入只读成员，并检查直接调用和绑定方法调用的参数。通过 `vm.Invoke` 调用时由运行时检查参数。

| 成员 | 语义 |
| --- | --- |
| `Length: number` | UTF-8 字节数。 |
| `Equals(other: string): bool` | 内容完全相同。 |
| `Contains(value: string): bool` | 包含指定子串。 |
| `StartsWith(prefix: string): bool`、`EndsWith(suffix: string): bool` | 匹配指定前缀或后缀。空串始终匹配。 |
| `IndexOf(value: string, start?: number): number` | 返回起点大于等于 `start` 的首个匹配的字节位置。默认从 0 开始。 |
| `LastIndexOf(value: string, start?: number): number` | 返回起点小于等于 `start` 的最后一个匹配的字节位置。默认从 `Length` 开始。 |
| `ByteAt(index: number): byte` | 读取指定位置的 UTF-8 原始字节（从零开始，可读取多字节字符的任一字节）。索引也可为 `byte`，必须是小于 `Length` 的非负有限整数，否则抛出 `Error`。 |
| `Substring(start: number, length?: number): string` | 从字节位置 `start` 取 `length` 字节，省略长度则取到末尾。起点和终点必须都在 UTF-8 字符边界上。 |
| `Split(separator: string): Array` | 从左向右按非空分隔符切分，保留首尾和相邻分隔符之间的空字段。空输入得到只含一个空串的数组。空分隔符引发 `Error`。 |
| `Trim(): string`、`TrimStart(): string`、`TrimEnd(): string` | 去掉两端、开头或末尾的 ASCII 空白（空格及 0x09–0x0D）。 |
| `ToLower(): string`、`ToUpper(): string` | 只转换 ASCII 字母，保留其他所有字节。 |
| `Replace(oldValue: string, newValue: string): string` | 从左到右替换全部不重叠的匹配。空 `oldValue` 引发 `Error`，空 `newValue` 删除匹配内容。 |

索引和长度必须是有限的非负整数，越界会引发 `Error`。搜索的起点可取 0 到 `Length`（含两端）的任何字节位置，找不到返回 `-1`，搜索空串返回起点。提取子串时，即使长度为零也要检查两个端点。

## Arrays

Array literals evaluate elements from left to right. `[]`, `[1, 2, 3]`, and `[1, 2,]` each allocate a fresh array. In an `Array<T>` context the compiler checks every element against `T`, including nested literals. Otherwise a non-empty literal with a common concrete element type infers `Array<T>`. Empty and mixed literals infer `Array`. Each array retains its element descriptor for its lifetime. An unannotated empty array uses `dynamic`. Mutable applications are invariant. A raw `Array` accepts any application and reads dynamically. Every write checks the actual object’s contract. Slicing preserves the descriptor, including on empty slices.

Object literals allocate an ordinary `object()` and evaluate field values from left to right. Keys can be identifiers or strings, as in `{ Width: 1280, "Content-Type": "json", }`. Empty objects and trailing commas are valid. Repeating a key is a compile error. A leading brace at statement start opens a block. Parentheses put a literal in expression position.

`array()` returns an empty, zero-indexed array. `a[i] = value` replaces an existing element and returns the assigned value. Both reads and writes outside the array bounds return Error. Named members, including `Length`, are read-only; unknown members return Error. Indices must be finite non-negative integers. Arrays can hold any Feather value and `a is Array` returns true. Ordinary `object()` values use numeric keys as properties.

- `a.Add(value)` appends an element and returns `true`.
- `a.Remove(value)` removes the first element that compares equal under `==`. It returns `true` when it removes an element and `false` otherwise.
- `a.RemoveAt(index)` removes the indexed element and returns `true`. An invalid index returns Error.

- `a.Pop()` removes and returns the last element. An empty array raises `Error`.
- `a.Insert(index, value)` shifts later elements right, inserts the value and returns `true`. The index may equal `Length`.
- `a.Clear()` removes all elements and returns void.
- `a.Reserve(capacity)` ensures room for at least `capacity` elements without changing `Length` or existing elements. Smaller requests do nothing.
- `a.SetLength(length, fill?)` preserves the common prefix. Shrinking drops the suffix without releasing capacity. Growing initializes each new element with the supplied value (a shallow copy) or the element type's implicit field default. Numeric and byte defaults are zero, bool defaults to false, string to the empty string, and enums to the first enumerator. Other types use null where allowed. Supply a fill value when the element type has no valid default.
- Both operations return void and require a finite non-negative integral size that fits array storage. An explicit fill must satisfy the actual array element contract even when shrinking or keeping the same length. Invalid sizes and fills raise `Error` without changing the elements or length.
- `a.Slice(start, count?)` returns a fresh shallow copy of the specified range, retaining the static array element type. Omitting the count copies through the end. Bounds must be finite non-negative integers, with `start <= Length` and `count <= Length - start`. Invalid indices and counts raise `Error`.
- `a.Contains(value)` tests membership using `==`. `a.IndexOf(value)` returns the first matching index, or `-1`. On `Array<T>`, insertion and search check the value against `T`, and popping checks the returned value when the element type has a runtime contract.

Removing an element shifts the later elements left and updates `Length`.

```feather
var items = array();
items.Add("first");
items.Add("second");
items[0] = "updated";
var first = items[0];
items.RemoveAt(0);
```

### 引用参数

`def Swap(byref a: number, byref b: number) { var t = a; a = b; b = t; }` 可通过 `Swap(byref x, byref y);` 调用。实参须为类型相同的可写局部变量或参数，引用参数必须显式标注类型且没有默认值。转传以及同一变量作为多个实参时，读写都作用于原变量。接口、覆盖方法和成员方法引用的 Invoke 遵循相同规则。引用只在同步调用中有效；FFI 关闭时仍支持脚本引用参数。

### 类的元方法

类和接口可以声明 `def meta:index(key: string): number`、`def meta:index_set(key: string, value: number): void` 和 `def meta:call(...)`。它们是实例方法，通过 `this` 取得接收者，并遵循普通方法的继承和 `override` 规则。

`obj.name` 和 `obj["name"]` 优先访问已声明成员。即使字段值为 null，也算命中。缺失时，读调用 index，赋值调用 index_set；二者可以独立声明。赋值表达式成功时的值为右侧值。下标也可接受元方法签名指定的其他键类型。`obj(args)` 使用 meta:call 的参数和返回类型。

已知字段名沿用字段声明的类型，已知缺失名使用 index 的返回类型。运行时计算出的字符串键可能选中不同类型的字段时，读取结果按 dynamic 处理，实际写入时检查命中字段或 setter 的类型。

## Exceptions

A `try` requires a `catch`, a `finally`, or both in that order. The `finally` block runs after normal completion, after a handled exception, and before propagating an unhandled exception from either protected block. An exception raised by cleanup supersedes the pending exit.

A `return` or `out` evaluates its value first. Every `finally` crossed by that transfer, a `break`, or a `continue` runs from innermost to outermost. Control transfers may target loops and selects within the same `finally`. Leaving a `finally` via any of these four statements is a compile error. Anonymous functions declared inside cleanup have their own return scope.

```feather
def ReadLevel(): number {
    throw Error("level is missing");
}
try {
    ReadLevel();
} catch (err: Error) {
    var reason: string = err.message;
}
```

A successful expression produces its normal value. A script operation or native
call that raises an Error stops evaluation immediately, including remaining
arguments and pending assignments. The nearest enclosing catch runs, unwinding
script calls as necessary. Its local variable has type Error. The annotation is
optional. Error(message) constructs an ordinary value with a read-only string
member `message`. Use `throw err;` to propagate the same object. Completed
side effects remain visible. An uncaught exception reaches the embedding caller
as a failed Value. VM instruction budgets and invalid bytecode remain host faults.
