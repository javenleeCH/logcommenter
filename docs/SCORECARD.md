# 项目评分（Scorecard）

每次更改结束按约定给出的项目评分在此落盘，便于看趋势（交付约定见 [AGENTS.md](../AGENTS.md)）。

- 维度：价值 / 功能 / 代码质量 / 测试 / 性能 / 文档 / 生态，各 10 分。
- 综合 = 七个维度的简单平均，四舍五入到 0.1。
- 分数是相对自身定位的主观评估，不是行业对标；依据只写当次可核实的事实。

## 当前（2026-12-17 复核重评 · 移除插件/MCP 上架文件并完成核心打磨后）

> **2026-12-17 变更**：VSCode 插件与 MCP registry 上架文件已移除（`vscode/`、
> `publish-npm.yml`、`publish-vsmp.yml`、`server.json`、`docs/MCP_REGISTRY.md`），
> 对外只保留 CLI 与 `--mcp`；随后完成三处核心打磨（`--friend` 健壮性 + strip 撤销、
> N6 多位置兜底、`--inject` 缺目标校验），CI 的 `core` macOS 作业改用 Intel runner。

复核基线：`main` = `9192e63`（CI 六个作业全绿：core Ubuntu/Windows/macOS Intel +
ast Ubuntu/Windows/macOS arm64，run 50024544704）。
本地复跑（2026-12-17）：core 102 cases / 2925 checks、引擎 22 cases / 100 checks、
e2e_apply_check、B 组 A–R、MCP P1–P9、性能门禁（100MB）、行尾与格式门禁全绿；
core 行覆盖门禁（85%）在 CI 通过（上次实测 91.8%，本轮未重测）。

| 维度 | 分数 | 依据 |
|---|---|---|
| 价值 | 8.1 | 核心观测闭环更可靠：`--friend` 在命名空间类 / 缺 `<ostream>` 头 / 局部类等真实形态下不再产出编译不过的代码，且可被 `--strip` 撤销；但仍是细分工具，含这些能力的版本尚未发版（latest 仍是 v0.5.0） |
| 功能 | 8.7 | 三平台可用（含 macOS arm64）、表达式观测/成员展开/容器打印、MCP 进度通知、重 TU 提示；本轮关闭 P9（friend 注入可由 strip 撤销）、N6（多位置未命中位置不再静默丢失）、`--inject` 缺目标明确报错；缺：无独立 undo 命令、P5（db 不可读/解析失败不降级）、无 `--version` |
| 代码质量 | 8.6 | 分层清晰（logengine 1913 行纯逻辑 / clang 3307 行拆 5 个 TU）、格式与行尾门禁、AGENTS 记录踩坑；本轮新增 `addHeaderIncludeForFile`、friend 定义的命名空间包裹、`posHits` 逐位置跟踪并删除死代码 `anyPositionInRange`；仍缺 `src/clang` 覆盖率、N1 索引内存 |
| 测试 | 8.9 | core 102/2925 + 引擎 22/100 + B 组 A–R（新增 R 组 4 个 fixture：命名空间类 / 缺 ostream / 局部类，apply 后编译 + 幂等 + strip 字节级还原）+ MCP P1–P9（新增 P4b 混合位置、P7 缺目标）+ 500 随机种子往返属性测试 + 性能门禁 + core 行覆盖 91.8%（门禁 85）；扣分：覆盖率只覆盖 `src/logengine`，`src/clang` 只有 22 个单测；B 组仍有个别 fixture 行号硬编码（E7） |
| 性能 | 8.5 | PCH 键稳定（正文编辑后首次重解析 3.3s → 1.4s）、AST 缓存、偏移索引、300MB 性能门禁；本轮无性能改动：重 TU 冷解析仍 2.9s（1–2s 目标未达），索引内存峰值 410MB 与条目数同量级（N1） |
| 文档 | 8.7 | README 中英（friend 健壮性、strip 标记、`--friend` 用法、演进方向）、AGENTS（friend 三条健壮性约定、strip 标记、posHits、CI macOS 分工）、PRODUCT_TECH_PLAN §4.1、PLAN_GAP_ANALYSIS（P9/N6 更新）、SCORECARD 均已同步；扣分：`PLAN_GAP_ANALYSIS` 的“现状复核（2026-12-14，HEAD 483c265）”表仍过时（E5/E7/P7 等行已与现状不符） |
| 生态 | 7.0 | 三平台 CI + 预编译工具链资产（Linux/Windows/macOS arm64）+ scoop + release workflow + `--mcp` 服务模式；但插件与 MCP registry 上架文件已移除（有意聚焦核心），latest release v0.5.0 早于本轮全部改进，macOS release 行从未被真实 tag 验证 |

**综合 8.4 / 10**

### 与上次 8.3 的差异

- **功能 8.5 → 8.7**：friend 注入在命名空间类 / 缺 `<ostream>` 头 / 局部类下不再产出编译不过的代码，`--strip` 可撤销 friend 注入（P9 关闭），多位置未命中位置不再静默丢失（N6 关闭），`--inject` 缺目标明确报错。
- **代码质量 8.5 → 8.6**：新增 `addHeaderIncludeForFile`、`friendDefText` 命名空间包裹、`posHits` 逐位置跟踪，删除死代码 `anyPositionInRange`；`src/clang` 仍无覆盖率。
- **测试 8.8 → 8.9**：B 组新增 R 组（命名空间类 / 缺 ostream / 局部类 fixture：apply 后编译 + 幂等 + strip 字节级还原），`test_strip` 新增 friend 标记行用例，MCP 新增 P4b（混合位置）与 P7 缺目标断言，CI 冒烟加 `--inject` 缺目标退出码断言。
- **文档 8.5 → 8.7**：README 中英、AGENTS、PRODUCT_TECH_PLAN、PLAN_GAP_ANALYSIS（P9/N6）、SCORECARD 同步；差距分析的 2026-12-14 现状复核表仍停在 `483c265`。
- **生态 7.5 → 7.0**：插件与 MCP 上架文件移除（有意聚焦核心），对外只剩 CLI / `--mcp` / scoop / release；latest release 仍是 v0.5.0。
- **价值 8.0 → 8.1**：核心可用性与可撤销性提升；仍是细分工具且未发版。
- **性能 8.5 持平**：本轮无性能改动；重 TU 冷解析 2.9s、索引峰值 410MB 未变。

## 历史

| 日期 | 综合 | 变更 |
|---|---|---|
| 2026-12-17 | 8.4 | 移除插件/MCP 上架文件 + 核心打磨（friend 健壮性与 strip 撤销、N6、`--inject` 校验、CI macOS 分工）。价值 8.1 / 功能 8.7 / 代码质量 8.6 / 测试 8.9 / 性能 8.5 / 文档 8.7 / 生态 7.0 |
| 2026-12-17 | 8.3 | 复核重评：按 HEAD `5a90843` 的可核实状态下调测试/文档/生态/性能，修正 README 引擎单测数字。价值 8.0 / 功能 8.5 / 代码质量 8.5 / 测试 8.8 / 性能 8.5 / 文档 8.5 / 生态 7.5 |
| 2026-12-14 | 8.6 | 第三批 + macOS 落地：成员级展开、MCP 大文件 write 修复、PCH 键稳定、进度通知、macOS 工具链/CI/release 矩阵。价值 8.3 / 功能 8.7 / 代码质量 8.7 / 测试 9.1 / 性能 8.8 / 文档 8.8 / 生态 8.0 |
| 2026-12-14 | 8.4 | 第二批：表达式级观测、位置模式幂等修复、strip/file_apply 三个缺陷修复、引擎层单测与 core 覆盖率门禁。价值 8.0 / 功能 8.5 / 代码质量 8.6 / 测试 9.0 / 性能 8.5 / 文档 8.7 / 生态 7.5 |
| 2026-12-14 | 8.3 | 第一批：LICENSE + CONTRIBUTING、格式与行尾门禁、文档去漂移与英文 README、E2E 与行号解耦、compile_commands 自动探测、action 升级、评分落盘。价值 7.7 / 功能 8.2 / 代码质量 8.4 / 测试 8.7 / 性能 8.5 / 文档 8.8 / 生态 7.5 |
| 2026-12-14 | 8.0 | 基线：本地 D1–D4 提交重放到 v0.5.0 之上，修复 Windows B 组与 MCP 竞态导致的 CI 门禁失败。价值 7.5 / 功能 8.0 / 代码质量 8.0 / 测试 8.5 / 性能 8.5 / 文档 8.5 / 生态 7.0 |

## 下一档（8.5+）需要什么

1. **发 v0.6.0**：验证 macOS arm64 release 资产与分发链路（release 矩阵、scoop hash/autoupdate、发布说明覆盖本轮核心能力）。这是当前最大短板。
2. **给 `src/clang` 加覆盖率度量**（Linux ast job gcov/gcovr 或独立 job），并把引擎层单测补到有意义水位（当前 22 个；friend / 表达式观测 / 成员展开目前只有 E2E 覆盖）。
3. **性能**：重 TU 冷解析 2.9s → 1–2s NFR（PCH 预热/复用、解析侧优化）；索引内存峰值 410MB（N1：norm_ 表与条目内存优化）。
4. **刷新 `PLAN_GAP_ANALYSIS` 现状复核到当前 HEAD**，关闭或明确放弃 P5（db 不可读/解析失败降级）；顺手补 `--version`。
5. **E7**：e2e_bgroup 剩余硬编码 fixture 行号改用 `e2e_locate`，避免改样例布局误红。
