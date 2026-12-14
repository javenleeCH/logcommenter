# MCP 注册表（MCP Registry）发布指南

> 状态：仓库已备好 `server.json`，**尚未发布**。发布需要 `mcp-publisher` CLI 与 GitHub 认证（由仓库 owner `javenleeCH` 本人操作）。

## 1. 是什么

- 官方 MCP Registry（<https://registry.modelcontextprotocol.io>）目前处于 **preview**，官方说明 GA 前可能有破坏性变更或数据重置。
- 注册表**只托管元数据，不托管产物**：用户仍从 GitHub release 下载 `logcommenter-{windows,linux}-x86_64.zip`。
- 发布是在**本项目目录里跑 `mcp-publisher`** 完成的，不是给 `modelcontextprotocol/registry` 提 PR——往那个仓库加 `server.json`、server 目录或 `data/seed.json` 条目都不会让服务器被发布或列出。

## 2. `server.json` 字段

| 字段 | 值 | 说明 |
|---|---|---|
| `$schema` | `https://static.modelcontextprotocol.io/schemas/2025-12-11/server.schema.json` | 注册表当前的 schema 版本（registry 源码 `CurrentSchemaVersion = 2025-12-11`）。`2025-09-29` 仍可访问、也仍在校验器内置列表里，但已不是 current，registry 会按其策略提示 `schema version … is not the current version`。本文件用到的字段在两版 schema 下都合法。 |
| `name` | `io.github.javenleeCH/logcommenter` | GitHub 认证 → 名字必须是 `io.github.<GitHub 用户名>/*`。大写按用户名原样写（schema 正则允许大小写字母）。 |
| `description` | 英文一句话 | 注册表限制 **≤ 100 字符**，超长校验失败。当前 95 字符，与 README 首段一致。 |
| `repository` | `url` + `source: github` | 源码仓库，便于用户与安全审查。 |
| `version` | `v0.5.0` | **必须与 release tag 一致**（见 §4）。 |
| `websiteUrl` | README 链接 | 安装/接入说明。官方要求每个版本至少提供 `packages`、`remotes`、`websiteUrl` 之一；本项目没有包也没有远端端点，靠它满足要求。 |

### 为什么没有 `packages`

官方注册表只支持 npm / PyPI / NuGet / Cargo / OCI / MCPB 六种包类型（其他 `registryType` 直接报 `unsupported registry type`）。logcommenter 是 GitHub release 分发的原生二进制，没有对应的包类型，也没有远端 HTTP 端点，所以走官方"需要手动安装的服务器"路径：省略两个数组，用 `websiteUrl` 指向安装说明。

将来若要可自动安装：把产物打成 `.mcpb` 挂到 GitHub release，再加 `packages` 条目——

```json
"packages": [
  {
    "registryType": "mcpb",
    "identifier": "https://github.com/javenleeCH/logcommenter/releases/download/v0.5.0/logcommenter.mcpb",
    "fileSha256": "<64 位小写 hex>",
    "transport": { "type": "stdio" }
  }
]
```

MCPB 有两条硬性校验：URL 必须含 `mcp`（`.mcpb` 扩展名即可）；`fileSha256` 必填（`openssl dgst -sha256 <file>`）。目前仓库没有 `.mcpb` 产物，所以**不要**加这段。

## 3. 发布步骤

前置条件：GitHub 账号 `javenleeCH`；对应 release tag 已存在（当前 `v0.5.0`）；`server.json` 在仓库根。

### 3.1 安装 mcp-publisher

```bash
# macOS / Linux
curl -L "https://github.com/modelcontextprotocol/registry/releases/latest/download/mcp-publisher_$(uname -s | tr '[:upper:]' '[:lower:]')_$(uname -m | sed 's/x86_64/amd64/;s/aarch64/arm64/').tar.gz" | tar xz mcp-publisher && sudo mv mcp-publisher /usr/local/bin/
```

```powershell
# Windows（PowerShell）
$arch = if ([System.Runtime.InteropServices.RuntimeInformation]::ProcessArchitecture -eq "Arm64") { "arm64" } else { "amd64" }; Invoke-WebRequest -Uri "https://github.com/modelcontextprotocol/registry/releases/latest/download/mcp-publisher_windows_$arch.tar.gz" -OutFile "mcp-publisher.tar.gz"; tar xf mcp-publisher.tar.gz mcp-publisher.exe; rm mcp-publisher.tar.gz
# 把 mcp-publisher.exe 移到 PATH 里的目录
```

```bash
# 或 Homebrew
brew install mcp-publisher
```

`mcp-publisher --help` 应列出 `init / login / logout / publish / status / validate`。

### 3.2 本地校验（无需登录）

```bash
cd <仓库根>
mcp-publisher validate            # 默认读 ./server.json
```

期望 `✅ server.json is valid`。它会一次性报出全部问题（JSON 语法 / schema / 语义），带 JSON 路径与严重级别。

### 3.3 登录

```bash
mcp-publisher login github
```

终端打印 `https://github.com/login/device` 与一次性 code，浏览器里授权后回到终端看到 `✓ Successfully logged in`。GitHub 认证授予 `io.github.<你的用户名>/*`（本项目即 `io.github.javenleeCH/*`）。

- 无浏览器 / CI 环境：`mcp-publisher login github --token <PAT>`。PAT **不需要**任何仓库 scope（注册表不读写你的代码）；只有发组织命名空间才需要 `read:org`。
- 组织命名空间（`io.github.<org>/*`）有限制：交互式 device flow 目前拿不到组织命名空间，需走 GitHub Actions OIDC 或 PAT。本项目是个人命名空间，不受影响。
- token 存在 `~/.config/mcp-publisher/token.json`；`mcp-publisher logout` 清除。

### 3.4 发布

```bash
mcp-publisher publish             # 默认读 ./server.json
```

期望输出：

```text
Publishing to https://registry.modelcontextprotocol.io...
✓ Successfully published
✓ Server io.github.javenleeCH/logcommenter version v0.5.0
```

### 3.5 发新版本 / 下架

- 注册表按 `name + version` 记录，**同一版本只能发布一次**；内容变了要发新版本。
- 流程：先打 release tag（如 `v0.6.0`）→ 把 `server.json` 的 `version` 改成同一个字符串（带 `v` 前缀，与 tag 逐字符一致）→ `mcp-publisher validate` → `mcp-publisher publish`。
- 响应丢失等需要重跑时用 `mcp-publisher publish --skip-existing`：仅当 payload 完全一致且该版本仍为 active 时放行。
- 弃用 / 下架：`mcp-publisher status --status deprecated|deleted --message "..." io.github.javenleeCH/logcommenter v0.5.0`（`--all-versions` 作用于全部版本）。

## 4. 版本号与 release tag 对齐

| 位置 | 值 |
|---|---|
| git tag / GitHub release | `v0.5.0` |
| `server.json` → `version` | `v0.5.0` |
| release 资产 | `logcommenter-{windows,linux}-x86_64.zip` |

- `version` 必须是**具体版本**：schema 文档明确 `Version ranges are rejected`（`^1.2.3`、`~1.2.3`、`>=1.2.3`、`1.x`、`1.*`），registry 的语义校验同样拒绝范围写法，并另拒绝 `latest`。
- schema 建议 semver（`1.0.2`），但注册表**不强制严格 semver**，非 semver 字符串允许（排序可能不可预期）。这里按仓库约定保留 `v` 前缀，使它与 release tag 逐字符一致——这是刻意的取舍，不要在 tag 与 manifest 之间做前缀/大小写转换。
- 插件版本以 release tag 为唯一来源（见 `AGENTS.md`）；`vscode/package.json` 的 version 可能滞后，**不要**拿它判断该发哪个版本。

## 5. 验证

1. **注册表 API**（发布后）：

   ```bash
   curl "https://registry.modelcontextprotocol.io/v0.1/servers?search=io.github.javenleeCH/logcommenter"
   ```

   返回 JSON 的 `servers` 里应出现该 `name` 与 `version`；响应级 `_meta` 带 `status`（active / deprecated / deleted）、`publishedAt`、`updatedAt`、`isLatest`。

2. **客户端侧**：`claude mcp list`（或 `claude mcp get logcommenter`）看到 `✔ Connected`；会话里 `/mcp` 能看到 `inject` / `comment` / `strip` 三个 tool。

3. **协议级手工冒烟**（不依赖客户端；参数与 `tools/e2e_mcp.py` 的 P1 一致）：

   ```bash
   printf '%s\n' \
     '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05","capabilities":{},"clientInfo":{"name":"smoke","version":"0"}}}' \
     '{"jsonrpc":"2.0","method":"notifications/initialized"}' \
     '{"jsonrpc":"2.0","id":2,"method":"tools/list"}' \
     | logcommenter --mcp
   ```

   期望：initialize 响应 `result.protocolVersion == "2024-11-05"`、`result.serverInfo.name == "logcommenter"`；tools/list 的 tool 名集合恰为 `{inject, comment, strip}`，每个都带 `inputSchema`。stdout 只有协议消息，日志/计时在 stderr。权威回归以第 4 项为准。

4. **回归**：`python tools/e2e_mcp.py <logcommenter> <source.cpp> <compile_commands.json>`（协议握手 / AST 缓存命中省时 / 多目标单趟 / write+strip 闭环 / 错误协议；CI `ast` job 双平台跑）。

## 6. 客户端配置

通用块（README 里的接入示例，也是仓库根 `.mcp.json` 的内容）：

```json
{ "mcpServers": { "logcommenter": {
    "command": "logcommenter", "args": ["--mcp"] } } }
```

- `command` 需在 PATH 里；否则写绝对路径（如 `D:/codespace/logcommenter/build/<preset>/logcommenter.exe`）。除 `--mcp` 外不要加别的参数——`file` / `compile_commands` 等由各 tool 的参数传入。
- 服务端是 stdio、**按行分帧的 JSON-RPC 2.0**，stdout 只承载协议消息，所以不要套会在 stdout 打日志的包装脚本。

### Claude Code

| 范围 | 位置 | 命令 |
|---|---|---|
| 项目（团队共享，随版本控制） | 仓库根 `.mcp.json`（已提供） | `claude mcp add --scope project logcommenter -- logcommenter --mcp` |
| 本地（默认，仅自己当前项目） | `~/.claude.json` | `claude mcp add logcommenter -- logcommenter --mcp` |
| 用户（所有项目） | `~/.claude.json` | `claude mcp add --scope user logcommenter -- logcommenter --mcp` |

- `--` 之后的内容原样传给服务端；`--scope` 等 Claude 自己的选项必须写在 `--` 之前。
- 项目级 `.mcp.json` 里的服务器在交互式会话中**首次需要批准**（状态 `⏸ Pending approval`，跑一次 `claude` 按提示确认）；`claude -p`、Agent SDK、云端会话不弹批准，直接加载。
- 同名服务器按 local > project > user 的优先级取**整条**定义，不做字段合并。
- 查看 / 移除：`claude mcp list`、`claude mcp get logcommenter`、`claude mcp remove logcommenter`；会话内 `/mcp` 看状态。
- `.mcp.json` 支持 `${VAR}` 与 `${VAR:-default}` 展开（如 `"command": "${LOGCOMMENTER_BIN:-logcommenter}"`）。

### Cursor

项目级 `.cursor/mcp.json` 或全局 `~/.cursor/mcp.json`，同一 `mcpServers` 块：

```json
{
  "mcpServers": {
    "logcommenter": {
      "command": "logcommenter",
      "args": ["--mcp"]
    }
  }
}
```

> 注：Cursor 的文档站在本指南核对时不可达，路径按其通用约定写；如 Cursor 版本调整了配置位置，以其当前文档为准。

### 其他客户端

Claude Desktop 等使用 `mcpServers` 配置块的客户端同样可用上面的通用块（stdio：command + args）。VSCode 插件不走这里——它自己起 `--mcp` 子进程（`logcommenter.useMcp` 默认开，失败回退短生命周期 CLI）。

## 7. 常见错误

| 报错 | 处理 |
|---|---|
| `You do not have permission to publish this server` | 认证方式与命名空间不匹配：GitHub 认证只能发 `io.github.<你的用户名>/*`。确认 `mcp-publisher login github` 登录的是 `javenleeCH`。 |
| `Invalid or expired Registry JWT token` | 重新 `mcp-publisher login github`。 |
| `schema version X is not the current version (Y)` | 把 `$schema` 换成提示里的 current 版本（发布前跑 `mcp-publisher validate` 可见）。 |
| `description` 超长 | 注册表限制 100 字符，压缩描述。 |
| 发布已存在的版本失败 | 内容有变就发新版本（`version` = 新 tag）；完全相同的重跑用 `--skip-existing`。 |
| `Registry validation failed for package` | 本 manifest 没有 `packages`，不应出现；将来加了 MCPB 的话，检查 URL 含 `mcp` 且 `fileSha256` 正确。 |
| `invalid audience` | `mcp-publisher` 版本过旧，升级后重试。 |

## 8. 可选：GitHub Actions 自动发布（OIDC）

tag 触发、OIDC 认证（无需 secret），关键三步：

```yaml
permissions:
  id-token: write   # OIDC 必需
  contents: read
steps:
  - uses: actions/checkout@v5
  # 下载 mcp-publisher（官方示例固定 MCP_PUBLISHER_VERSION 并用 cosign 校验 sigstore bundle）
  - run: ./mcp-publisher login github-oidc
  - run: ./mcp-publisher publish
```

本仓库目前**没有**这个 workflow；加之前先决定"tag → `server.json` version"的同步方式（官方示例在发布步内用 `jq` 改 `version`）。

## 9. 参考

- server.json schema（current）：<https://static.modelcontextprotocol.io/schemas/2025-12-11/server.schema.json>
- 发布 quickstart：<https://github.com/modelcontextprotocol/registry/blob/main/docs/modelcontextprotocol-io/quickstart.mdx>
- 包类型与所有权校验：<https://github.com/modelcontextprotocol/registry/blob/main/docs/modelcontextprotocol-io/package-types.mdx>
- 认证方式：<https://github.com/modelcontextprotocol/registry/blob/main/docs/modelcontextprotocol-io/authentication.mdx>
- GitHub Actions 发布：<https://github.com/modelcontextprotocol/registry/blob/main/docs/modelcontextprotocol-io/github-actions.mdx>
- 官方注册表附加要求：<https://github.com/modelcontextprotocol/registry/blob/main/docs/reference/server-json/official-registry-requirements.md>
- mcp-publisher 命令参考：<https://github.com/modelcontextprotocol/registry/blob/main/docs/reference/cli/commands.md>
- Claude Code MCP 配置：<https://code.claude.com/docs/en/mcp>

核对时间：2026-12-14，依据 `modelcontextprotocol/registry` 仓库 main 分支的文档与校验器源码。
