# 项目评分（Scorecard）

每次更改结束按约定给出的项目评分在此落盘，便于看趋势（交付约定见 [AGENTS.md](../AGENTS.md)）。

- 维度：价值 / 功能 / 代码质量 / 测试 / 性能 / 文档 / 生态，各 10 分。
- 综合 = 七个维度的简单平均，四舍五入到 0.1。
- 分数是相对自身定位的主观评估，不是行业对标；依据只写当次可核实的事实。

## 当前（2026-12-18 v0.6.0 发布后 · HEAD `8416e76` = tag `v0.6.0`）

> 本轮按上轮「下一档」清单交付：发布 v0.6.0（三平台资产，含首次验证的 macOS arm64）、
> P5 降级、`--version`、MCP `stats`、`src/clang` 覆盖率门禁、E7、N1 索引内存优化、
> 重 TU 基准工具、文档刷新。

复核基线：`main` = `8416e76`（tag `v0.6.0`）。
- **远端 CI**（run 50335506128，commit `8416e76`）：六个作业全绿——`core (ubuntu-latest)`、
  `core (windows-latest)`、`core (macos-26-intel)`、`ast (ubuntu-latest)`、
  `ast (windows-latest)`、`ast (macos-latest)`；上一提交 `f5ed104` run 50333088740 同样六作业全绿。
- **Release**（run 50338191268，success）：`v0.6.0` 已发布，三个资产齐全——
  `logcommenter-windows-x86_64.zip`（16,978,851 B，SHA256 `3e960e96…c81d3`）、
  `logcommenter-linux-x86_64.zip`（33,249,332 B）、`logcommenter-macos-arm64.zip`（26,444,740 B）。
  解包校验三平台均含可执行文件与 `lib/clang/23/include/stddef.h`；Windows 发布包在正常权限目录
  解压后实测 `--version` → `logcommenter 0.6.0`、真实 `--inject --var total` 产出 AST 观测 edit
  （10:101，无降级 warning）。Linux / macOS 资产仅做结构校验（本机 WSL Ubuntu 的 glibc 低于
  ubuntu-latest 构建基线，无法运行 Linux 发布二进制；macOS 无本机环境）；三平台 ast CI 已绿。
- **本地完整构建 + 全量回归**（2026-12-18，Windows x64 MSVC，LLVM/Clang 23.1.3 release）：
  - core **105 cases / 3713 checks**、引擎单测 **25 cases / 123 checks** 全绿；
  - `e2e_apply_check`、B 组 A–R（含 I2 不可读 db / I3 解析失败降级）、MCP P1–P10（含 P2b stats、
    P10 会话降级）全绿；
  - `check_format` 45 文件 OK；`check_eol --index` 90 文件 OK；
  - 性能门禁 100MB：170,333 条，build 441.7ms / save 197.8ms / load 234.5ms /
    lookup 均值 0.043ms / peak RSS **54.3MB**（优化前 151.6MB）；
  - 性能门禁 300MB：504,274 条，build 1311.9ms / save 577.6ms / load 696.7ms /
    lookup 均值 0.0432ms / peak RSS **156.3MB**（优化前 437MB，-64%）；
  - `tools/bench_parse.py`（合成重模板 TU：80 头 / 960 模板类）：cold 1771ms /
    PCH 暖 564ms / MCP 首次 parse 574ms / AST 缓存命中 **34ms**。
- **覆盖率**（CI Linux）：core `src/logengine` 行覆盖 91.8%（门禁 85%）；本轮新增
  `src/clang` 行覆盖 **85.5%（1366/1598）**、函数 96.9%（94/97）、分支 48.0%，
  棘轮门禁定 80%（首测 85.5% 后上调）。

| 维度 | 分数 | 依据 |
|---|---|---|
| 价值 | 8.3 | v0.6.0 把 macOS arm64、表达式/成员级观测、friend 健壮性 + strip 撤销、P5 降级送到发行版；`--version`/`stats` 补齐可运维性；仍是细分工具，无编辑器插件，冷解析体验仍受重 TU 影响 |
| 功能 | 8.9 | 本轮关闭 P5（db 不可读/损坏、临时 db 失败、clang 解析失败 → 模板降级 + warning，CLI/MCP 同语义；降级失败仍报错）、补 `--version`、MCP `stats`（缓存/命中/预算/降级）；既有：三平台、表达式观测、成员展开、容器打印、friend 命名空间/缺 `<ostream>`/局部类、strip 闭环、compile_commands 自动探测；剩余：无独立 undo 命令、全局变量仅 position、friend 定义仅当前 TU（产品边界） |
| 代码质量 | 8.8 | 引擎 4 TU + 内部头分层清晰；`CompileIndex` 改排序定长记录（48B/条）+ 字符串池 + 紧凑归一键表（443,756 项差分 0 mismatch，缓存 v4 逐字节兼容）；降级统一 `degradeToTemplate`；`src/clang` 纳入覆盖率门禁；剩 `engine_match.cpp` ~1248 行较大、分支覆盖 48% |
| 测试 | 9.1 | core 105/3713 + 引擎 25/123 + B 组 A–R（含 I2/I3）+ MCP P1–P10（含 stats、会话降级）+ 格式/行尾 + 100/300MB 性能门禁全绿；CI 六作业全绿 + core 覆盖门禁 85%（91.8%）+ `src/clang` 覆盖门禁 80%（实测 85.5% 行 / 96.9% 函数）；重 TU 基准 `tools/bench_parse.py` 入库；扣分：分支覆盖 48%、clang 侧纯逻辑单测仍有限、AST 匹配主路径以 E2E 为主 |
| 性能 | 8.9 | N1 索引峰值 437→156MB（300MB）/ 151.6→54.3MB（100MB），build/save/load 全面下降，lookup 0.043ms 保持毫秒级；PCH 暖解析 0.56s、AST 缓存命中 0.034s（合成重 TU）；重 TU 首次冷解析仍 1.77s（合成）/ 真实工程约 2.9s，未达规划 1–2s NFR（N8 未关闭） |
| 文档 | 9.0 | 新增 CHANGELOG（v0.6.0 完整变更/不兼容/已知限制）；README 中英同步 `--version`/`stats`/降级/新基准数字/测试计数（105/3713、25/123）；AGENTS 补版本源、P5 语义、覆盖率/bench_parse/CI 说明；PLAN_GAP_ANALYSIS 顶部 2026-12-18 状态更新（保留历史快照）；SCORECARD 落盘 |
| 生态 | 8.3 | **v0.6.0 已发布**：GitHub Release 三平台资产齐全（Windows 实测可运行；Linux/macOS 结构校验 + CI 三平台绿）；scoop manifest 跟进 0.6.0（实测 SHA256）；`--mcp` 服务模式 + `stats` 可观测；仍无 VSCode 插件/MCP registry 上架（有意聚焦核心，CLI/`--mcp` 为唯一入口）；Linux 资产构建于 ubuntu-latest，较老发行版（如 Ubuntu 22.04 / glibc < 2.38）需源码构建或后续换旧基线 |

**综合 8.8 / 10（+0.4，七维平均 61.3/7 = 8.757 → 8.8）**

### 与上次 8.4 的差异

- **价值 8.1 → 8.3**：v0.6.0 发布让 macOS arm64/表达式观测/成员展开/friend 撤销等进入发行版；P5 降级提升真实工程容错。
- **功能 8.7 → 8.9**：关闭 P5；新增 `--version` 与 MCP `stats`；`--inject` 缺目标已明确报错；剩余缺口为产品边界类。
- **代码质量 8.6 → 8.8**：N1 紧凑索引（数据设计 + 差分校验）；`degradeToTemplate` 统一降级；`src/clang` 覆盖率门禁上线并达 85.5%；引擎单测 22→25。
- **测试 8.9 → 9.1**：core 102/2925→105/3713、引擎 22/100→25/123；新增 B 组 I2/I3、MCP P2b/P10；`src/clang` 覆盖门禁 80%；`bench_parse.py` 入库。
- **性能 8.5 → 8.9**：N1 峰值 -64%（437→156MB），索引耗时下降、lookup 0.043ms；PCH 暖解析与 AST 缓存基准量化；N8 冷解析仍未达 NFR。
- **文档 8.7 → 9.0**：CHANGELOG、README 中英、AGENTS、PLAN_GAP_ANALYSIS、SCORECARD 全面同步。
- **生态 7.0 → 8.3**：v0.6.0 三平台资产发布（含首次 macOS arm64）、Windows 包实测可运行、scoop 跟进；插件/MCP 上架仍缺（有意取舍）。

## 历史

| 日期 | 综合 | 变更 |
|---|---|---|
| 2026-12-18 | 8.8 | v0.6.0 发布 + P5 降级 + `--version` + MCP stats + `src/clang` 覆盖率门禁（80%，实测 85.5%）+ E7 解耦 + N1 索引内存优化（300MB 峰值 437→156MB）+ `bench_parse.py` + 文档全面更新；CI 六作业绿、release 三平台资产（含 macOS arm64）发布、Windows 包实测可运行、scoop 跟进。价值 8.3 / 功能 8.9 / 代码质量 8.8 / 测试 9.1 / 性能 8.9 / 文档 9.0 / 生态 8.3 |
| 2026-12-18 | 8.4 | 独立复核不改分：HEAD `c4a27af` 本地完整构建 + core 102/2925 + 引擎 22/100 + apply_check/B 组 A–R/MCP P1–P9 + 格式/行尾/100MB 性能门禁全绿；远端 CI 六作业全绿；核实 N9 已修、版本源已收敛到 `LOGCOMMENTER_VERSION`；latest 仍是 v0.5.0，未发版为最大短板。价值 8.1 / 功能 8.7 / 代码质量 8.6 / 测试 8.9 / 性能 8.5 / 文档 8.7 / 生态 7.0 |
| 2026-12-17 | 8.4 | 移除插件/MCP 上架文件 + 核心打磨（friend 健壮性与 strip 撤销、N6、`--inject` 校验、CI macOS 分工）。价值 8.1 / 功能 8.7 / 代码质量 8.6 / 测试 8.9 / 性能 8.5 / 文档 8.7 / 生态 7.0 |
| 2026-12-17 | 8.3 | 复核重评：按 HEAD `5a90843` 的可核实状态下调测试/文档/生态/性能，修正 README 引擎单测数字。价值 8.0 / 功能 8.5 / 代码质量 8.5 / 测试 8.8 / 性能 8.5 / 文档 8.5 / 生态 7.5 |
| 2026-12-14 | 8.6 | 第三批 + macOS 落地：成员级展开、MCP 大文件 write 修复、PCH 键稳定、进度通知、macOS 工具链/CI/release 矩阵。价值 8.3 / 功能 8.7 / 代码质量 8.7 / 测试 9.1 / 性能 8.8 / 文档 8.8 / 生态 8.0 |
| 2026-12-14 | 8.4 | 第二批：表达式级观测、位置模式幂等修复、strip/file_apply 三个缺陷修复、引擎层单测与 core 覆盖率门禁。价值 8.0 / 功能 8.5 / 代码质量 8.6 / 测试 9.0 / 性能 8.5 / 文档 8.7 / 生态 7.5 |
| 2026-12-14 | 8.3 | 第一批：LICENSE + CONTRIBUTING、格式与行尾门禁、文档去漂移与英文 README、E2E 与行号解耦、compile_commands 自动探测、action 升级、评分落盘。价值 7.7 / 功能 8.2 / 代码质量 8.4 / 测试 8.7 / 性能 8.5 / 文档 8.8 / 生态 7.5 |
| 2026-12-14 | 8.0 | 基线：本地 D1–D4 提交重放到 v0.5.0 之上，修复 Windows B 组与 MCP 竞态导致的 CI 门禁失败。价值 7.5 / 功能 8.0 / 代码质量 8.0 / 测试 8.5 / 性能 8.5 / 文档 8.5 / 生态 7.0 |

## 下一档（9.0+）需要什么

1. **N8：重 TU 首次冷解析**（合成重 TU cold 1.77s / 真实工程约 2.9s，规划 NFR 1–2s）——PCH 预热/复用、解析侧优化；`tools/bench_parse.py` 已提供可复现基准，可进一步纳入夜间/手动性能对比。
2. **生态恢复与兼容**：在聚焦核心的前提下提供轻量 MCP 客户端/编辑器接入示例或重新上架 registry；Linux 发布资产当前构建于 ubuntu-latest（需 GLIBC ≥ 2.38 / GLIBCXX_3.4.32），可用 ubuntu-22.04 构建基线或静态链接覆盖老发行版；发布说明挂 CHANGELOG。
3. **测试深度**：`src/clang` 行覆盖已达 85.5%，但分支覆盖 48%；把 friend 生成、表达式可观测性、成员展开等纯逻辑继续下沉/补单测，降低对 E2E 的依赖；可考虑夜间重 TU/真实工程基准。
4. **产品收尾**：无独立 undo 命令（当前靠 `--strip` 撤观测/friend 注入）；全局变量仅 position 模式；`--friend` 定义只写当前主文件（跨 TU 需一起链接）——均为产品边界，按需决定是否突破。
5. **差距分析清理**：`PLAN_GAP_ANALYSIS` 顶部状态已更新，但 2026-12-14 明细快照仍保留作历史；可在下一次大版本前归档旧快照，只保留当前结论。
