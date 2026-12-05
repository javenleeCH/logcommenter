# LogCommenter for VSCode

C++ 源码日志工具薄壳：右键一键 **注释日志**（默认 `pengtest` 标记，可配置）/ **注入类型感知观测日志**（可自定义模板）/ **移除观测日志**（文件/目录批量）。
语义决策全部在短生命周期 CLI（LogEngine，基于 Clang/LibTooling）内完成，本插件只做
选区 → 调进程 → applyEdit 落地，不常驻、不解析源码、不与 clangd 抢内存。

## 构建（TypeScript）

```bash
cd vscode
npm install          # devDeps: typescript / @types/node / @types/vscode
npm run build        # tsc → dist/（package.json main 指向 dist/src/extension.js）
npm test             # build + node --test dist/test/protocol.test.js
```

源码在 `src/`（`extension.ts` 薄壳主逻辑 + `protocol.ts` 协议层），单测在 `test/`。
`dist/` 为编译产物（gitignore），发布/CI 时构建。

## 安装

1. 安装插件本体：Marketplace 搜索 LogCommenter，或 `vsce package` 生成 `.vsix` →
   扩展面板 `...` → 从 VSIX 安装。
2. CLI **无需手动安装**：`logcommenter.cliPath` 留空时，首次运行命令会自动从
   [GitHub Releases](https://github.com/javenleeCH/logcommenter/releases/latest)
   下载对应平台 zip 并解压到插件 globalStorage（Windows/Linux）。
   也可手动安装：下载 `logcommenter-<platform>-x86_64.zip`，**保持目录布局解压**
   （exe 与 `lib/clang/` 目录同级），再把 exe 绝对路径填入 `logcommenter.cliPath`
   或把解压目录加入 PATH。

## 使用

打开任意 `.cpp/.c/.cu` 文件：

| 右键命令 | 行为 |
|---|---|
| **注入观测日志** | 选中变量（或光标置于变量上）→ 在声明后插入 `std::cout << "[obs] name=" << name << std::endl;`。STL 容器（vector/map 等）自动生成内容打印；其余不可 `<<` 的对象降级为打印地址。 |
| **注入观测日志（Friend 注入）** | 同上，但对象不可流式且类型为非模板完整类时，向类定义处注入 `friend operator<<`（可能修改头文件，执行前二次确认）。 |
| **注释日志** | 注释当前文件中带标记（默认 `pengtest`，`logcommenter.marker` 可改）的日志行（可逆）。 |
| **移除观测日志** | 按 `"[obs]` 标记整行删除注入的观测日志（含被注释掉的观测行），与注入构成闭环、字节级还原。资源管理器右键可对**目录**递归批量（模态确认）；无需 compile_commands。 |

重复调用幂等：已注入的观测行（`[obs] var=` marker）与已注释语句自动跳过。

## 配置

| 配置项 | 默认 | 说明 |
|---|---|---|
| `logcommenter.cliPath` | 空（自动下载/PATH） | CLI 可执行文件路径：绝对路径直接使用；相对路径按 workspace 根解析；留空优先已自动下载的 CLI，其次 PATH（Windows 裸名 `logcommenter.exe`），均无则首次运行自动下载。**手动安装时注意保持 release 解压目录布局：`lib/clang/` 必须与 exe 同级。** |
| `logcommenter.compileCommands` | 空（自动探测） | `compile_commands.json` 绝对路径；留空时从当前文件目录向上逐级探测（结果缓存） |
| `logcommenter.marker` | `pengtest` | 「注释日志」识别的日志标记字符串（对应 CLI `--marker`）：字符串字面量含该标记的日志才会被注释 |
| `logcommenter.template` | 空（内置 cout 形式） | 「注入观测日志」自定义模板（对应 CLI `--template`）：`{var}/{expr}/{type}` 占位符，如 `std::cerr << "[obs] {var}=" << {expr} << std::endl;` 或 `SPDLOG_INFO("[obs] {var}={}", {expr});`。**应保留 `"[obs]` 前缀**（移除观测日志按此约定识别） |

`settings.json` 示例（Windows，路径写正斜杠或双反斜杠）：

```json
{
  "logcommenter.cliPath": "D:/Tools/logcommenter/logcommenter.exe"
}
```

若 CLI 路径不存在，插件会在命令面板与 Output 频道（LogCommenter）给出中文诊断，
不再透传 `spawn ... ENOENT`。

## 协议与坐标系

- CLI 输出 1-based JSON TextEdit：单文件 `{file, edits}`，跨文件（friend 注入到头文件）
  输出 `[{file, edits}, ...]` 数组。
- 行列：CLI 用 1-based UTF-8 字节列（LibTooling spelling column）；VSCode 用 0-based
  UTF-16 code units。插件在两侧做换算，中文/多字节字符列不会偏移。
- 纯插入（start==end）：text 插入到 (line,col) 字符之前；col=行长+1 为行尾。
  区间替换（start<end）：「移除观测日志」的整行删除即 text 为空的区间替换。
