# Changelog

本项目遵循大致语义化版本；版本号唯一来源是 [CMakeLists.txt](CMakeLists.txt) 的
`project(VERSION ...)`（`--version` 与 MCP `serverInfo.version` 同源）。

## v0.6.1（2026-12-19）

### 新增

- **`--prewarm`**：公开的 PCH 预热命令——`logcommenter --prewarm --file <src>
  --compile-commands <cc>` 同步构建 `<compile_commands>.logc-pch/<hash>/` 后退出 0
  （不产出 edit；缺 `--file` / `--compile-commands` 退出 2；构建失败退出 1）。与后台
  自动构建共用同一缓存路径，适合在 CI、编辑器启动或重模板工程首次交互前预热：之后
  首次 `inject` / `comment` 直接命中 PCH（合成重 TU 实测 `--prewarm` 1.65s，随后
  inject 0.60s；未预热冷解析约 1.8–2.2s）。隐藏旗标 `--logc-internal-pch` 保留给后台
  自动构建。
- **MCP 客户端 / 编辑器接入指南**：[docs/MCP_CLIENTS.md](docs/MCP_CLIENTS.md)
  （通用 `mcpServers` 配置、四个工具参数与示例、进度通知、缓存模型、环境变量调优），
  以及仅依赖 Python 标准库的最小可运行客户端
  [examples/mcp_smoke.py](examples/mcp_smoke.py)（握手 → stats → inject ×2 → stats）。

### 性能 / N8

- 后台 PCH 构建降优先级（Windows `BELOW_NORMAL_PRIORITY_CLASS` + `CREATE_NO_WINDOW`，
  替换 `_spawnl(_P_DETACH)`；POSIX `nice(10)`）：不再与前台冷解析抢 CPU。合成重 TU
  （80 头 / 960 模板类）实测首次解析（并发后台 PCH）2.2s → ~2.0s；无后台构建基线 ~1.6s。
- `tools/bench_parse.py` 增加 `prewarm_ms` 与 `after_prewarm_inject_ms` 指标：本次实测
  cold 2178ms / PCH 暖 578ms / MCP 首次 parse 563ms / AST 缓存命中 34ms /
  `--prewarm` 1648ms / 预热后 inject 597ms。真实重工程冷解析仍超 1–2s NFR，继续跟踪。

### 测试

- `test_args` 增加 `--prewarm` 解析用例；B 组 H 场景改用公开 `--prewarm` 构建 PCH；
  core 单测 105→106 cases / 3713→3717 checks。

## v0.6.0（2026-12-18）

自 v0.5.0 以来的核心演进：**三平台可用（新增 macOS arm64）、观测能力从"变量"扩展到
"表达式/成员"，`--friend` 在真实代码形态下可靠且可撤销，MCP 服务模式可观测、可降级**。

### 新增

- **macOS arm64 支持**：预编译工具链资产（`llvm-clang-macos-arm64-23.1.3.zip`）、CI
  `ast` 作业与 release 矩阵加入 macOS；引擎在 macOS 上显式传 `-target` 与
  `-isysroot`（`xcrun --show-sdk-path`），`CMakeLists` 启用 C 语言以通过 LLVM 的
  LibEdit 配置探测。
- **表达式级观测**：`--position` 落在 `obj.field` / `p->field` / `arr[i]` / `*p`
  上时观测该表达式（只接受可安全重复求值的纯左值；位置落变量 token 仍走变量路径；
  同一位置取最内层；插入点在所在最内层简单语句之后）。
- **成员级展开**：不可流式的 class/struct 默认生成 IIFE 逐个打印 public 非静态数据
  成员（容器成员内容打印、数组打首元素地址、位域直接读），不改头文件；无 public
  成员 / 成员超过 16 个才回退地址打印。私有成员仍用显式 `--friend`。
- **`--friend` 健壮性**：命名空间类（定义包回原命名空间 + 限定类型名）、头文件缺
  `<ostream>` 自动补 include、局部类跳过并回退成员展开；注入行带 `// [obs-friend]`
  标记，`--strip` 可整行撤销并字节级还原。
- **`--strip` 闭环增强**：观测语句带走的同行尾随代码用连接删除拼回原行；行尾注释 /
  空白留在原声明行。
- **MCP 服务模式增强**：
  - `notifications/progress`（`params._meta.progressToken`）：执行期间立即一条、
    之后每秒一条；重 TU 冷解析时客户端可显示进度。
  - 会话保活 ASTUnit 使用 `UserFilesAreVolatile=true`：修复 Windows 上对已缓存
    大文件（≥16KB，clang 会 mmap）执行 `--write` 失败（`ERROR_USER_MAPPED_FILE`）。
  - 新增 `stats` 工具：返回 AST 缓存条数 / 上限 / 估算成本 / 内存预算 / 命中 /
    未命中 / 驱逐 / 成功 parse / 降级次数 / 常驻索引数，便于重模板工程调优。
- **`--version`**：打印 `logcommenter <version>` 后退出 0（与 MCP `serverInfo.version`
  同源，均来自 CMake `project(VERSION)`）。
- **P5 编译环境失败降级**（规划 §6.1）：`compile_commands.json` 不可读 / 损坏、
  临时单条 db 创建或加载失败、clang 解析失败（参数过期 / 缺头文件 / 语法错误）不再
  直接退出 1，而是清空残留 edits、降级为模板日志（`[obs] var (ptr)=` 地址形式 /
  整行标记 / comment 的 `// `）并在 stderr / MCP warning 中说明原因与"已降级"。
  降级本身失败（目标不存在 / 源码不可读）仍返回错误。
- **`compile_commands.json` 自动探测**：省略 `--compile-commands` / MCP
  `compile_commands` 时自目标文件目录逐级向上探测（就近优先；找不到仍报错退出 2）。
- **PCH 键稳定性**：preamble 末尾纯代码占位行截掉——正文编辑注入不再让 preamble
  哈希漂移、PCH 换键重建（重 TU 编辑后首次重解析实测 3.3s → 1.4s）。
- **PCH / 索引缓存路径绝对化**：相对 `--compile-commands` 不再因 cc1 的
  `fdebug-compilation-dir` 二次拼接导致 PCH 永远 miss。
- **引擎层可测性**：拆分 `engine_clang.cpp` 为 `engine_clang / engine_match /
  engine_pch / engine_session` 四个 TU + `engine_internal.h`；新增
  `logcommenter_engine_tests`（编译参数清洗 / PCH 路径键 / resource-dir / 单条 db /
  文本降级 / 降级 / strip ops）。
- **质量门禁**：`check_eol.py`（LF，按提交索引查）、`check_format.py`（钉版本
  clang-format）、core 行覆盖率门禁（gcovr，`src/logengine` ≥ 85%，实测 91.8%）、
  `src/clang` 行覆盖率门禁（Linux ast job，实测行 85.5%（1366/1598）、函数 96.9%，
  门禁 ≥ 80）、500 随机种子 inject→strip 字节级还原属性测试、E2E 位置按 token 定位
  （`tools/e2e_locate.py`，B 组剩余硬编码行号已解耦）。
- **索引内存优化（N1）**：`CompileIndex` 内部改为「排序定长记录数组（48B/条）+ 连续字符串池 + 紧凑归一键表」，不再为每条目分配红黑树节点与多份堆字符串；`scanEntries` 直接流式写入紧凑存储。实测（Windows MSVC release）：100MB/17 万条峰值 RSS **151.6MB → 54.5MB**；300MB/50 万条 **437MB → 156MB**（-64%，远低于门禁 512MB）；单条定位 0.043ms、build/save/load 也均下降。`.logc-idx` v4 缓存格式、相对路径绝对键、归一查询与 last-wins/first-wins 语义保持不变（443,756 项差分校验 0 mismatch）。
- **文档**：新增英文 [README.en.md](README.en.md)、[CONTRIBUTING.md](CONTRIBUTING.md)、
  [LICENSE](LICENSE)、本 CHANGELOG；[docs/SCORECARD.md](docs/SCORECARD.md) 与
  [docs/PLAN_GAP_ANALYSIS.md](docs/PLAN_GAP_ANALYSIS.md) 随状态更新。
- **重 TU 基准工具**：`tools/bench_parse.py` 生成合成重模板工程（默认 80 头 / 960
  模板类），测 cold / PCH 暖 / MCP parse / AST 命中；本机实测 cold 1.77s → PCH 暖
  0.56s → AST 缓存命中 0.034s（仅作本地基准，不进 CI 门禁）。

### 变更 / 修复

- **`--inject` 缺目标明确报错**：既无 `--var` 也无 `--position` 时退出码 2（不再静默
  输出空 edits）；MCP `inject` 对应返回 `-32602`。
- **多位置未命中不再静默丢失**（N6）：`positions[]` 中未落在任何目标上的位置各自走
  整行兜底（同行去重），不再因同批其他位置命中而被整体放弃。
- 修复 `strip` / `file_apply` 若干边界：同行尾随代码、CRLF、末行无换行、重叠 edit。
- 修复 E2E 在 Windows 上的行尾与 MCP stderr 竞态问题；B 组三平台运行并优先使用仓库
  同版本工具链 `clang++`。
- 重 TU 提示（直接 include ≥ 50 或源文件 ≥ 1 MiB 且未命中 PCH）仅在 stderr 是终端时
  打印，避免被脚本/编辑器当作降级警告。
- 移除死代码：`format_table` 的字符串启发式类型判定（无生产调用方）与
  `anyPositionInRange`。
- MCP `inject` schema 不再暴露未使用的 `marker`（N9）；`kServerVersion` 改为
  `LOGCOMMENTER_VERSION`，版本源收敛到 CMake。

### 移除 / 不兼容变更

- **VSCode 插件已移除**（`vscode/`、`publish-npm.yml`、`publish-vsmp.yml`）；对外只保留
  CLI 与 `--mcp` 服务模式。`v0.5.0` 的插件用户可继续用旧版，或通过 `--mcp` 接入。
- **MCP registry 上架文件已移除**（`server.json`、`docs/MCP_REGISTRY.md`）。
- 行为变化：`--inject` 缺目标现在退出 2；不可读 db / 解析失败现在降级并退出 0
  （stderr 有 warning），而非退出 1。

### 已知限制

- 重模板 TU 的**首次冷解析**仍约 2.9s（规划 NFR 1–2s 未达；PCH 暖解析 1.4s、MCP AST
  缓存命中 0.026s 已可覆盖重复场景）。
- `src/clang` 覆盖率目前作为 Linux ast job 的统计/门禁项接入，绝对水位低于
  `src/logengine`；引擎层单测主要覆盖纯逻辑，AST 匹配路径仍以 E2E 为主。
- clang 无增量 Sema：文件改动后必须重 parse（与 clangd 同模型，非缺陷）。
- `--friend` 定义只写在当前主文件，其他 TU 只见到类内声明。

## v0.5.0（2026-12-05）

- 新增 `--mcp` 服务模式：stdio JSON-RPC，inject/comment/strip 三个 tool；常驻
  compile_commands 索引 + ASTUnit LRU 缓存（默认 8 TU，`LOGC_AST_CACHE_MAX` /
  `LOGC_AST_CACHE_MB` 可调）；重复观测实测 0.92s → 0.026s。
- 注入点行尾收敛（行尾注释/空白留在原声明行）；`--strip` 支持 `[obs-auto]`。
- 多目标单趟解析（MCP `vars[]` / `positions[]`）。
- VSCode 插件接入 MCP（0.5.0 版；后续在 main 移除）。

更早版本见 git 历史与 GitHub Releases（v0.1.4 … v0.4.0）。
