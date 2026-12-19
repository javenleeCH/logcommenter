# 项目评分（Scorecard）

每次更改结束按约定给出的项目评分在此落盘，便于看趋势（交付约定见 [AGENTS.md](../AGENTS.md)）。

- 维度：价值 / 功能 / 代码质量 / 测试 / 性能 / 文档 / 生态，各 10 分。
- 综合 = 七个维度的简单平均，四舍五入到 0.1。
- 分数是相对自身定位的主观评估，不是行业对标；依据只写当次可核实的事实。

## 当前（2026-12-19 v0.6.1 发布后 · HEAD `0b49c45` = tag `v0.6.1`）

> 本轮继续上轮「下一档」清单：N8 缓解（`--prewarm` 预热入口 + 后台 PCH 低优先级）、
> MCP 客户端接入文档与最小可运行示例；发布 v0.6.1。

复核基线：`main` = `0b49c45`（tag `v0.6.1`）。
- **远端 CI**（run 50446129969，commit `0b49c45`）：六个作业全绿——`core (ubuntu-latest)`、
  `core (windows-latest)`、`core (macos-26-intel)`、`ast (ubuntu-latest)`、
  `ast (windows-latest)`、`ast (macos-latest)`。
- **Release**（run 50446753518，success）：`v0.6.1` 已发布，三个资产齐全——
  `logcommenter-windows-x86_64.zip`（16,979,168 B，SHA256 `b70b9582…69c69`）、
  `logcommenter-linux-x86_64.zip`（33,248,463 B，SHA256 `0734e2a3…f204e`）、
  `logcommenter-macos-arm64.zip`（26,443,332 B，SHA256 `2ab63579…5c6a5`）。
  三平台压缩包均含可执行文件与 `lib/clang/23/include/stddef.h`；Windows 发布包解压实测
  `--version` → `logcommenter 0.6.1`、`--help` 含 `--prewarm`、真实 `--inject --var total`
  产出 AST 观测 edit（10:101，无 warning）。Linux / macOS 资产仍仅结构校验（本机 WSL
  glibc 较老、无 macOS 环境）；三平台 ast CI 绿。
- **本地完整构建 + 全量回归**（2026-12-19，Windows x64 MSVC，LLVM/Clang 23.1.3 release）：
  - core **106 cases / 3717 checks**、引擎单测 **25 cases / 123 checks** 全绿；
  - `e2e_apply_check`、B 组 A–R（H 改用公开 `--prewarm`）、MCP P1–P10 全绿；
  - `check_format` 45 文件 OK；`check_eol --index` 92 文件 OK；
  - `examples/mcp_smoke.py` 实测：首次 inject 1597ms → 第二次 32ms（same_output=true），
    stats 从 0 → cacheEntries 1 / cacheHits 1 / parses 1；
  - `bench_parse.py`（合成重 TU 80 头 / 960 模板类）：cold 2178ms / PCH 暖 578ms /
    MCP 首次 parse 563ms / AST 缓存命中 **34ms** / `--prewarm` 1648ms /
    预热后 inject **597ms**；
  - 后台 PCH 低优先级对比（同机 3 次）：并发后台构建 cold ~1.99–2.06s，无后台构建
    cold ~1.62–1.73s（此前未降优先级实测 2.20s）。
- **覆盖率**（CI Linux，本轮无阈值变化）：core `src/logengine` 91.8%（门禁 85%）；
  `src/clang` 行覆盖 85.5%（1366/1598，门禁 80%）、函数 96.9%、分支 48.0%。

| 维度 | 分数 | 依据 |
|---|---|---|
| 价值 | 8.4 | `--prewarm` 把重模板 TU 从「首次秒级冷解析」变为「一次预热 + 首次实际观测 0.60s」，适合 CI/编辑器启动/后台预热；MCP 接入指南 + 可运行示例降低上手门槛；仍是细分工具、无编辑器插件，真实重工程冷解析仍约 2.9s |
| 功能 | 9.0 | 新增公开 `--prewarm`（同步构建 PCH 后退出 0；缺参退出 2；与后台构建共用缓存）；既有：三平台、表达式观测、成员展开、容器打印、friend 健壮性 + strip 撤销、P5 降级、`--version`、MCP stats/进度/大文件写；剩余为产品边界（独立 undo、friend 跨 TU、全局变量仅 position） |
| 代码质量 | 8.8 | 后台 PCH 子进程降优先级（Windows `CreateProcessA(CREATE_NO_WINDOW \| BELOW_NORMAL_PRIORITY_CLASS)` / POSIX `nice(10)`）；PCH 预热与后台共用 `buildPchCache` 一份实现；维持核心分层/覆盖率门禁；剩 `engine_match.cpp` ~1248 行、分支覆盖 48% |
| 测试 | 9.1 | core 106/3717、engine 25/123、B 组 A–R（H 覆盖公开 `--prewarm`）、MCP P1–P10（含 stats/降级）、格式/行尾、100/300MB 性能门禁全绿；CI 六作业 + core 覆盖门禁 85%（91.8%）+ `src/clang` 覆盖门禁 80%（实测 85.5% 行 / 96.9% 函数）；重 TU 基准 `bench_parse.py` 增 prewarm 指标；扣分：分支覆盖 48%、clang 纯逻辑单测仍有限、后台降优先级无自动化性能门禁（仅本地基准） |
| 性能 | 9.0 | `--prewarm` 1.65s 后首次 inject 0.60s（未预热冷解析 1.8–2.2s，PCH 暖 0.58s，AST 命中 0.034s）；后台 PCH 低优先级使并发首次解析 2.2s→~2.0s（无后台基线 ~1.6s）；索引峰值 437→156MB（300MB）、lookup 0.043ms 保持；真实重工程首次冷解析 ~2.9s 仍超 1–2s NFR（N8 未关闭） |
| 文档 | 9.2 | 新增 `docs/MCP_CLIENTS.md`（客户端配置、工具参数、进度通知、缓存模型、环境变量、预热工作流）+ `examples/mcp_smoke.py`（标准库最小客户端）；README 中英新增 `--prewarm`/预热性能/接入链接并更新 106/3717；CHANGELOG v0.6.1；AGENTS 记录 N8/预热/后台优先级/文档同步约定；PLAN_GAP_ANALYSIS 顶部 2026-12-19 更新 |
| 生态 | 8.5 | v0.6.1 三平台资产发布、scoop 跟进 0.6.1（实测 SHA256）、Release notes 同步、MCP 客户端接入文档 + 可运行示例；仍无 VSCode 插件/MCP registry 上架（有意聚焦核心）；Linux 资产需 GLIBC ≥ 2.38（老发行版需换构建基线） |

**综合 8.9 / 10（+0.1，七维平均 62.0/7 = 8.857 → 8.9）**

### 与上次 8.8 的差异

- **价值 8.3 → 8.4**：`--prewarm` 让重模板场景可确定性预热（首次实际观测 0.60s）；MCP 接入指南与示例降低使用门槛。
- **功能 8.9 → 9.0**：新增公开 `--prewarm` 命令；其余能力边界未变。
- **性能 8.9 → 9.0**：后台 PCH 降优先级（并发首次解析 2.2s→~2.0s，无后台基线 ~1.6s）+ `--prewarm`（1.65s 预热后 inject 0.60s）；N8 真实冷解析 2.9s 仍开放。
- **文档 9.0 → 9.2**：MCP 客户端接入指南、最小示例、CHANGELOG v0.6.1、中英 README 与 AGENTS/PLAN 同步。
- **生态 8.3 → 8.5**：v0.6.1 三平台资产发布 + scoop 0.6.1 + 接入文档/示例。
- 代码质量 8.8、测试 9.1 持平：增量以 PCH 调度与文档/示例为主，分支覆盖与引擎单测水位未变。

## 历史

| 日期 | 综合 | 变更 |
|---|---|---|
| 2026-12-19 | 8.9 | v0.6.1 发布：`--prewarm` 预热入口 + 后台 PCH 低优先级（并发首次解析 2.2s→~2.0s，预热后 inject 0.60s）+ MCP 客户端接入文档/最小示例 + scoop 0.6.1；CI 六作业绿、release 三平台资产、Windows 包实测可运行；核心/引擎单测 106/3717、25/123。价值 8.4 / 功能 9.0 / 代码质量 8.8 / 测试 9.1 / 性能 9.0 / 文档 9.2 / 生态 8.5 |
| 2026-12-18 | 8.8 | v0.6.0 发布 + P5 降级 + `--version` + MCP stats + `src/clang` 覆盖率门禁（80%，实测 85.5%）+ E7 解耦 + N1 索引内存优化（300MB 峰值 437→156MB）+ `bench_parse.py` + 文档全面更新；CI 六作业绿、release 三平台资产（含 macOS arm64）发布、Windows 包实测可运行、scoop 跟进。价值 8.3 / 功能 8.9 / 代码质量 8.8 / 测试 9.1 / 性能 8.9 / 文档 9.0 / 生态 8.3 |
| 2026-12-18 | 8.4 | 独立复核不改分：HEAD `c4a27af` 本地完整构建 + core 102/2925 + 引擎 22/100 + apply_check/B 组 A–R/MCP P1–P9 + 格式/行尾/100MB 性能门禁全绿；远端 CI 六作业全绿；核实 N9 已修、版本源已收敛到 `LOGCOMMENTER_VERSION`；latest 仍是 v0.5.0，未发版为最大短板。价值 8.1 / 功能 8.7 / 代码质量 8.6 / 测试 8.9 / 性能 8.5 / 文档 8.7 / 生态 7.0 |
| 2026-12-17 | 8.4 | 移除插件/MCP 上架文件 + 核心打磨（friend 健壮性与 strip 撤销、N6、`--inject` 校验、CI macOS 分工）。价值 8.1 / 功能 8.7 / 代码质量 8.6 / 测试 8.9 / 性能 8.5 / 文档 8.7 / 生态 7.0 |
| 2026-12-17 | 8.3 | 复核重评：按 HEAD `5a90843` 的可核实状态下调测试/文档/生态/性能，修正 README 引擎单测数字。价值 8.0 / 功能 8.5 / 代码质量 8.5 / 测试 8.8 / 性能 8.5 / 文档 8.5 / 生态 7.5 |
| 2026-12-14 | 8.6 | 第三批 + macOS 落地：成员级展开、MCP 大文件 write 修复、PCH 键稳定、进度通知、macOS 工具链/CI/release 矩阵。价值 8.3 / 功能 8.7 / 代码质量 8.7 / 测试 9.1 / 性能 8.8 / 文档 8.8 / 生态 8.0 |
| 2026-12-14 | 8.4 | 第二批：表达式级观测、位置模式幂等修复、strip/file_apply 三个缺陷修复、引擎层单测与 core 覆盖率门禁。价值 8.0 / 功能 8.5 / 代码质量 8.6 / 测试 9.0 / 性能 8.5 / 文档 8.7 / 生态 7.5 |
| 2026-12-14 | 8.3 | 第一批：LICENSE + CONTRIBUTING、格式与行尾门禁、文档去漂移与英文 README、E2E 与行号解耦、compile_commands 自动探测、action 升级、评分落盘。价值 7.7 / 功能 8.2 / 代码质量 8.4 / 测试 8.7 / 性能 8.5 / 文档 8.8 / 生态 7.5 |
| 2026-12-14 | 8.0 | 基线：本地 D1–D4 提交重放到 v0.5.0 之上，修复 Windows B 组与 MCP 竞态导致的 CI 门禁失败。价值 7.5 / 功能 8.0 / 代码质量 8.0 / 测试 8.5 / 性能 8.5 / 文档 8.5 / 生态 7.0 |

## 下一档（9.1+）需要什么

1. **N8：重 TU 首次冷解析**（合成重 TU：并发 ~2.0s / 无后台 ~1.6s；真实工程 ~2.9s，规划 NFR 1–2s）——`--prewarm` 已提供预热缓解；进一步方向：解析侧优化、把预热纳入 CI/夜间基准、评估 PCH 并发构建策略。
2. **生态兼容与入口**：Linux 发布资产当前构建于 ubuntu-latest（需 GLIBC ≥ 2.38 / GLIBCXX_3.4.32），可用 ubuntu-22.04 基线或静态链接覆盖老发行版；在聚焦核心前提下评估恢复 MCP registry 上架或补充编辑器/Agent 接入示例。
3. **测试深度**：`src/clang` 行覆盖 85.5% 但分支覆盖 48%；把 friend 生成、表达式可观测性、成员展开等纯逻辑继续下沉/补单测；可把 `bench_parse.py` 纳入夜间基准。
4. **产品收尾**：无独立 undo 命令（当前靠 `--strip` 撤观测/friend 注入）；全局变量仅 position 模式；`--friend` 定义只写当前主文件（跨 TU 需一起链接）——按需决定是否突破产品边界。
5. **差距分析清理**：`PLAN_GAP_ANALYSIS` 顶部状态已更新，但 2026-12-14 明细快照仍保留作历史；可在下次大版本前归档旧快照，只保留当前结论。
