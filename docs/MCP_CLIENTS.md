# MCP 客户端 / 编辑器接入指南

logcommenter 内置 **MCP（Model Context Protocol）stdio 服务模式**：`logcommenter --mcp`。
任何支持 MCP stdio 传输的客户端（Claude Desktop、Cursor、支持 MCP 的编辑器 / Agent 框架）
都可以把 logcommenter 当作一个常驻工具：索引与探查过的 TU 的 AST 缓存在会话内常驻，
重复观测未修改的文件只重跑 matcher（实测毫秒级）。

> 只需要 CLI（不接 MCP）时见主 [README](../README.md)；`--mcp` 与 CLI 输出同一种
> 1-based JSON TextEdit 协议，语义完全一致。

## 1. 准备

1. 从 [Releases](https://github.com/javenleeCH/logcommenter/releases) 下载对应平台 zip 并解压，
   保持 `logcommenter` / `logcommenter.exe` 与 `lib/clang/` 目录同级（资源头随包分发）。
2. 自检：

   ```bash
   ./logcommenter --version     # 例如 logcommenter 0.6.1
   ./logcommenter --help
   ```

   用绝对路径写进客户端配置最稳妥（Windows 示例 `D:/tools/logcommenter/logcommenter.exe`）。

3. 可选：先用 `--prewarm` 同步构建 PCH 前置头缓存（重模板 TU 推荐，尤其 CI / 编辑器启动时）：

   ```bash
   ./logcommenter --prewarm --file /path/to/heavy.cpp \
       --compile-commands /path/to/compile_commands.json
   ```

   `--prewarm` 成功后退出 0（无 JSON 输出）；之后首次 `inject` / `comment` 直接命中 PCH，
   重 TU 首次实际观测从秒级冷解析降到暖解析（合成重 TU 实测 `--prewarm` 1.65s，
   之后 inject 0.60s；未预热冷解析约 1.8–2.2s）。`--prewarm` 与后台自动构建共用同一
   `<compile_commands>.logc-pch/<hash>/` 缓存；删掉 `.logc-pch` 即强制重建。

## 2. 客户端配置（通用 `mcpServers` 形态）

大多数 MCP 客户端使用如下 JSON 配置（Windows 示例；Linux / macOS 换成对应绝对路径）：

```json
{
  "mcpServers": {
    "logcommenter": {
      "command": "D:/tools/logcommenter/logcommenter.exe",
      "args": ["--mcp"],
      "env": {
        "LOGC_AST_CACHE_MB": "2048"
      }
    }
  }
}
```

- 客户端若支持 `cwd` / 工作目录，建议指向工程根目录（或直接使用绝对路径参数）。
- `--mcp` 进程使用 stdio（stdin/stdout）通信；**stdout 只承载 JSON-RPC 消息**，
  诊断日志/计时走 stderr。不要用 shell 重定向包裹 `--mcp`。
- Windows 上不需要也不应经过 `cmd /c`；直接给 `logcommenter.exe` 绝对路径。
- 客户端可设置的进程环境变量：

| 变量 | 默认 | 含义 |
|---|---|---|
| `LOGC_AST_CACHE_MAX` | `8` | AST 缓存最多保留的 TU 数（`0` 禁用缓存） |
| `LOGC_AST_CACHE_MB` | `2048` | AST 缓存内存预算 MB（`0` 不限；按解析前后 RSS 差估算，超预算从 LRU 尾驱逐，至少保留当前 TU） |
| `LOGC_DISABLE_PCH` | 未设置 | `=1` 禁用 PCH 前置头缓存（测试隔离用） |
| `LOGC_TIMING` | 未设置 | `=1` 时把分阶段耗时打到 **stderr**（不进入协议） |
| `LOGCOMMENTER_DEBUG` | 未设置 | 调试资源头/PCH 解析（stderr） |

## 3. 工具（tools）

会话通过 `initialize` 握手（`protocolVersion` 回显客户端版本，`serverInfo.version` 同
`--version`），之后 `tools/list` 可见四个工具：

| tool | 作用 | 关键参数 |
|---|---|---|
| `inject` | 注入类型感知观测日志，返回 TextEdit JSON | `file`（必填，绝对路径）、`compile_commands`（可省略，自 file 目录向上探测）、`var` 或 `vars[]`、`position` 或 `positions[]`（1-based `"line:col"`）、`template`、`friend`、`write` |
| `comment` | 注释含标记的日志语句（`file` 可为目录批量） | `file`、`compile_commands`、`marker`（默认 `pengtest`）、`write` |
| `strip` | 纯文本整行移除观测日志（无需 compile_commands） | `file`（文件或目录）、`write` |
| `stats` | 查询当前会话统计 | 无参数 |

### `stats` 返回示例

```json
{
  "cacheEntries": 1, "cacheCap": 8,
  "usedBytes": 45948928, "budgetBytes": 2147483648,
  "cacheHits": 1, "cacheMisses": 1, "evictions": 0,
  "parses": 1, "fallbacks": 0, "indexes": 1
}
```

- `usedBytes` 是各 TU 解析前后 RSS 差的估算之和（启发式，用于预算驱逐，不等同精确堆占用）。
- 调优重模板工程：缓存未命中多 → 调大 `LOGC_AST_CACHE_MB` / `LOGC_AST_CACHE_MAX`；
  频繁 `fallbacks` → 检查 `compile_commands` 与解析错误 warning。

### `inject` 调用示例

```json
{"jsonrpc":"2.0","id":2,"method":"tools/call",
 "params":{"name":"inject","arguments":{
   "file":"/repo/src/sample.cpp",
   "compile_commands":"/repo/build/compile_commands.json",
   "vars":["total","cfg"]}}}
```

返回：

```json
{"jsonrpc":"2.0","id":2,"result":{
  "content":[{"type":"text","text":"{\n  \"file\": ..., \"edits\": [ ... ]\n}"}]}}
```

- `content[0].text` 是 TextEdit JSON（与 CLI stdout 完全同格式：单文件对象或跨文件数组）。
- 若发生模板降级，`content` 追加一项 `{"type":"text","text":"warning: ...已降级..."}`；
  `isError` 仅在参数错误等硬失败时为 `true`。
- `write: true` 直接落盘（含跨文件 friend 头文件），响应仍返回 JSON 便于校验。
- 多目标 `vars[]` / `positions[]`（`positions` 优先）一次引擎执行产出全部 edit。
- `positions[]` 中未命中任何目标的位置各自走整行兜底（`[obs] line N`），不会因同批其他
  位置命中而丢失。

### 进度通知

`tools/call` 的 `params._meta.progressToken` 存在时，服务端在执行期间立即发一条
`notifications/progress`，之后每秒一条（重 TU 冷解析可达数秒），结束时才发送结果；
不给 token 则一条都不发。客户端可据此展示「仍在解析」。

## 4. 缓存与性能模型

- 键 = 文件绝对路径 + 清洗后编译参数哈希 + 主文件 mtime/size。任一变化即重建；
  clang 没有增量 Sema，文件修改后必须重 parse（与 clangd 同模型），未修改文件重复
  调用命中缓存只重跑 matcher。
- 实测（Windows，sample.cpp）：冷调用 0.92s → 命中 **0.026s**；
  合成重模板 TU（80 头 / 960 模板类）：冷 1.8–2.2s → PCH 暖 0.58s →
  MCP AST 缓存命中 **0.034s**。
- 后台 PCH 构建以低优先级运行（Windows `BELOW_NORMAL_PRIORITY_CLASS`；POSIX `nice(10)`），
  尽量不与前台冷解析抢 CPU；需要确定性低延迟时用 `--prewarm` 预热。
- 会话只持有探查过的文件，不做后台任务；ASTUnit 构建失败自动回退 ClangTool；
  `compile_commands` 不可读/损坏或解析失败降级为模板日志 + warning（不返回 `isError`）。

## 5. 最小可运行客户端示例

仓库自带仅依赖 Python 标准库的 [`examples/mcp_smoke.py`](../examples/mcp_smoke.py)：
启动 `--mcp`、握手、调用 `stats` / `inject` 两次（第二次命中缓存）、打印耗时与统计。

```bash
python3 examples/mcp_smoke.py ./logcommenter src/sample.cpp compile_commands.json
```

它同时是一份可复制的协议实现参考（行分帧、id 配对、通知处理）。
