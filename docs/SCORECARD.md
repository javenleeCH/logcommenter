# 项目评分（Scorecard）

每次更改结束按约定给出的项目评分在此落盘，便于看趋势（交付约定见 [AGENTS.md](../AGENTS.md)）。

- 维度：价值 / 功能 / 代码质量 / 测试 / 性能 / 文档 / 生态，各 10 分。
- 综合 = 七个维度的简单平均，四舍五入到 0.1。
- 分数是相对自身定位的主观评估，不是行业对标；依据只写当次可核实的事实。

## 当前（2026-12-18 独立复核 · HEAD `c4a27af`）

> 复核口径：本地完整构建 + 全量回归实测；不沿用旧结论。远端自 `v0.5.0` 以来
> 31 个提交，`c4a27af` 相对上次评分基线 `9192e63` 仅新增文档提交，代码状态未变。

复核基线：`main` = `c4a27af`。
- 远端 CI（run 50039180888）：六个作业全绿——`core (ubuntu-latest)`、`core (windows-latest)`、
  `core (macos-26-intel)`、`ast (ubuntu-latest)`、`ast (windows-latest)`、`ast (macos-latest)`。
- 本地复跑（2026-12-18，Windows x64 MSVC，LLVM/Clang 23.1.3 release）：
  - core **102 cases / 2925 checks**、引擎单测 **22 cases / 100 checks** 全绿；
  - `e2e_apply_check`、B 组 A–R、MCP P1–P9 全绿（P8 大文件缓存命中后 write、P9 进度通知均实测通过）；
  - `check_format` 45 文件 OK；`check_eol --index` 88 文件 OK（本机 `core.autocrlf=true` 使工作区
    呈 CRLF，索引内容仍是 LF，非提交问题）；
  - 性能门禁 100MB：170,333 条，build 506.8ms / save 227.9ms / load 421.0ms /
    lookup 均值 0.0475ms / peak RSS 151.6MB，门禁通过。
- 未在本地复测（沿用 2026-12-17 结论）：300MB 性能门禁、core 行覆盖门禁（均只在 CI Linux 跑；
  上次实测行覆盖 91.8%，门禁 85%）。

| 维度 | 分数 | 依据 |
|---|---|---|
| 价值 | 8.1 | 核心观测闭环可靠（表达式观测 / 成员展开 / 容器打印 / friend 注入可 strip 撤销 / 三平台）；仍是细分工具，且含全部新能力的版本未发版（latest 仍是 v0.5.0） |
| 功能 | 8.7 | 三平台可用（含 macOS arm64）、表达式观测、成员级展开、容器打印、friend 命名空间/缺 `<ostream>`/局部类健壮性、MCP 进度通知、compile_commands 自动探测、重 TU 提示；缺：无 `--version`、无独立 undo 命令、P5（db 不可读/解析失败不降级） |
| 代码质量 | 8.6 | 分层清晰（logengine 1913 行纯逻辑 / clang 3307 行拆 5 个 TU，`LOGCOMMENTER_VERSION` 统一版本源，N9 已修即 inject schema 不再暴露未用 marker）；格式/行尾门禁 + AGENTS 踩坑记录；仍缺 `src/clang` 覆盖率、N1 索引内存 |
| 测试 | 8.9 | 本地复跑 core 102/2925 + 引擎 22/100 + B 组 A–R + MCP P1–P9 + 格式/行尾/100MB 性能门禁全绿；CI 六作业（三平台）全绿 + core 行覆盖门禁 85%（实测 91.8%）+ 500 随机种子往返属性测试；扣分：覆盖率只覆盖 `src/logengine`，`src/clang` 只有 22 个单测；B 组仍有个别 fixture 行号硬编码（E7） |
| 性能 | 8.5 | PCH 键稳定（正文编辑后首次重解析 3.3s → 1.4s）、AST 缓存（0.92s → 0.026s）、偏移索引（100MB 实测 lookup 0.0475ms、peak RSS 151.6MB）、300MB 性能门禁；重 TU 冷解析仍 2.9s（1–2s NFR 未达，N8），索引峰值 410MB 与条目数同量级（N1） |
| 文档 | 8.7 | README 中文 203 行 / 英文 195 行、AGENTS 326 行（踩坑、CI macOS 分工、交付约定）、SCORECARD 齐全；`PLAN_GAP_ANALYSIS` 顶部状态注已更新，但 "现状复核（2026-12-14）" 明细表仍停在 `483c265`，P7/P9 等条目与现状不符，N9 已修未记 |
| 生态 | 7.0 | 三平台 CI + 预编译工具链资产 + scoop + release workflow（已含 macOS arm64 行）+ CLI / `--mcp`；但 VSCode 插件与 MCP registry 上架文件已移除（有意聚焦核心），latest release v0.5.0 仅有 linux/windows/vsix 资产，macOS release 行从未被真实 tag 验证，全部新能力尚未进发行版 |

**综合 8.4 / 10（与 2026-12-17 持平）**

### 与上次 8.4 的差异

- 无维度改分：HEAD `c4a27af` 相对评分基线 `9192e63` 仅有文档提交；本次为独立重跑验证，
  不是重新拍脑袋。本地 Windows 构建与全部回归、CI 六作业、100MB 性能门禁均实测通过，
  分数维持不变。
- 本轮新核实的两处事实（均不改变分数）：`kServerVersion` 已改为 `LOGCOMMENTER_VERSION`
  （CMake `project(VERSION 0.5.0)`，版本源收敛）；MCP `inject` schema 已不再暴露未用的
  `marker`（N9 已修，但 `PLAN_GAP_ANALYSIS` 未记录）。
- 短板排序未变：**latest release 仍是 v0.5.0（最大短板）** > `src/clang` 无覆盖率 >
  重 TU 冷解析/索引内存 > 差距分析明细表过时。

## 历史

| 日期 | 综合 | 变更 |
|---|---|---|
| 2026-12-18 | 8.4 | 独立复核不改分：HEAD `c4a27af` 本地完整构建 + core 102/2925 + 引擎 22/100 + apply_check/B 组 A–R/MCP P1–P9 + 格式/行尾/100MB 性能门禁全绿；远端 CI 六作业全绿；核实 N9 已修、版本源已收敛到 `LOGCOMMENTER_VERSION`；latest 仍是 v0.5.0，未发版为最大短板。价值 8.1 / 功能 8.7 / 代码质量 8.6 / 测试 8.9 / 性能 8.5 / 文档 8.7 / 生态 7.0 |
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
