# Feather for VS Code

Project Feather 的 VS Code 语言服务与调试扩展，适用于 `.fe` 源码文件（支持原生 Feather 语法以及通过 `// <!syntax ...>` 声明的任意 `.fgrammar` 自定义语法）。

## 功能

### 语言服务（由 `featherc --lsp` 驱动）
- **实时诊断**：显示编译器精确语法与类型报错。
- **动态语义高亮**：自动适配原生 Feather 语法与任意 `.fgrammar` 方言。
- **代码补全**：支持作用域符号、`.` 成员补全（含类、枚举、内置类型、导入模块及 `.fdecl` 原生模块）与方言关键字/类型。
- **悬停与跳转**：悬停查看类型与签名，`F12` 跳转到同文件或跨文件（含多语法混编）定义。
- **签名提示与内联类型提示**：函数调用参数提示，以及局部变量推导类型提示。

### 调试支持
- 支持源码断点、条件断点、Error 断点、继续/暂停/单步、调用栈、变量与对象属性查看/修改，以及 Debug Console / Watch 表达式求值。

## 配置项

| 设置项 | 说明 |
| :--- | :--- |
| `feather.compilerExecutable` | `featherc` 可执行文件路径或命令名（默认 `featherc`，直接从环境变量 `PATH` 读取；留空时自动搜索工作区 `build/{release,debug,custom-syntax}/featherc` 后回退到 `PATH`）。 |
| `feather.modulePath` | 原生模块声明（`.fdecl`）目录，相对路径基于工作区解析。 |

## 调试使用

### Launch 模式
在 `.vscode/launch.json` 中添加：

```json
{
  "version": "0.2.0",
  "configurations": [
    {
      "type": "feather",
      "request": "launch",
      "name": "Debug Feather program",
      "program": "${workspaceFolder}/main.fe",
      "runtimeExecutable": "${workspaceFolder}/build/debug/feather.exe",
      "console": "integratedTerminal"
    }
  ]
}
```

### Attach 模式
先启动带调试监听的目标：
```powershell
feather debug --listen 127.0.0.1:4711 --wait-debugger main.fe
```
再在 `launch.json` 中配置 `"request": "attach"`、`"host": "127.0.0.1"`、`"port": 4711` 和 `"program"`。

## 打包与安装

在仓库根目录运行：
```powershell
pwsh -NoProfile -File scripts/package-vsix.ps1
code --install-extension editors\vscode-feather\feather-0.5.0.vsix
```
