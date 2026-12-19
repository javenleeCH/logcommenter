# logcommenter 规划 vs 现状差距分析

> **2026-12-19 状态更新（v0.6.1）**：N8 缓解——新增公开 **`--prewarm`** 同步预热 PCH
> （合成重 TU：`--prewarm` 1.65s，随后首次 inject 0.60s，命中 PCH 暖路径）；后台自动
> PCH 构建降到低优先级（Windows `BELOW_NORMAL_PRIORITY_CLASS` / POSIX `nice(10)`），
> 并发首次解析 2.2s→~2.0s（无后台基线 ~1.6s）。`bench_parse.py` 增
> `prewarm_ms`/`after_prewarm_inject_ms`。新增 MCP 客户端/编辑器接入文档
> `docs/MCP_CLIENTS.md` 与最小示例 `examples/mcp_smoke.py`。N8 仍开放（真实重工程冷解析
> 约 2.9s，1–2s NFR 未达）；`src/clang` 覆盖率门禁维持 80%（实测 85.5% 行）。

> **2026-12-18 状态更新（v0.6.0）**：本轮关闭 **P5**（`compile_commands.json` 不可读/损坏、
> 临时单条 db 创建/加载失败、clang 解析失败 → 清空残留 edits、降级模板日志 + warning，
> CLI 退出 0 / MCP 非 isError；降级失败仍报错。回归：bgroup I/I2/I3、e2e_mcp P10、
> test_engine degrade 用例）、**N1**（`CompileIndex` 改排序紧凑记录 + 字符串池：
> 100MB 基准峰值 RSS 151.6→54.5MB、300MB 437→156MB，lookup 仍 0.043ms）、**E7**
> （B 组 G 场景残留硬编码行号改用 `e2e_locate.find_text`）。**N8 部分改善**：新增可复现
> 基准 `tools/bench_parse.py`（合成 80 头/960 模板类：cold 1.77s、PCH 暖 0.56s、MCP
> AST 命中 0.034s），真实重工程冷解析仍超 1–2s NFR。另新增 `--version`、MCP `stats`
> 工具、`src/clang` Linux ast 覆盖率统计（阈值见 ci.yml）。**N4 已修**（字符串启发式类型
> 判定已删）、**N5 部分修**（旧注释随本轮改动校正）、**N9 已修**（inject schema 不再
> 暴露 marker）。仍开放：N8（冷解析 NFR）、`src/clang` 覆盖率水位低于 core、clang 无
> 增量 Sema（模型限制）。以下 2026-12-14 快照明细保留作历史，请以上述状态与本轮
> [SCORECARD.md](SCORECARD.md) 为准。

> **2026-12-17 更新**：VSCode 插件与 MCP registry 上架文件（`vscode/`、`publish-npm.yml`、`publish-vsmp.yml`、`server.json`、`docs/MCP_REGISTRY.md`）已移除；与插件相关的条目（E3、E6、N2、N7 等）随插件移除而不再适用。下表为 2026-12-14 快照，此后变化：**P9 已关闭**（friend 注入行带 `// [obs-friend]`，`--strip` 可整行撤销并字节级还原）；**N6 已关闭**（逐位置整行兜底，`Collector::posHits`）；**P7 已落地**（重 TU 提示，仅 stderr 是终端时打印）；**E5 已关闭**（release 矩阵含 macOS arm64）；**E4 已随 README 更新**。仍开放：P5（db 不可读/解析失败不降级）、N1（索引内存峰值）、N8（重 TU 冷解析 2.9s）、E7（部分 fixture 行号耦合）。

> **说明**：本文为 2026-11 历史快照（文末“历史快照”一节为原文，未改动，其中多数条目已修复）；下方“现状复核”为 2026-12-14 的复核结果，“本次复核新发现的差距”为本次复核新增的问题。阅读时请以这两节为准。

## 现状复核（2026-12-14）

复核基线与口径：

- 基线：分支 `polish-d1-d4`，HEAD `483c265`。对照 `src/`、`tests/`、`tools/`、`vscode/`、`.github/workflows/`、`README.md`、`AGENTS.md`、`docs/PRODUCT_TECH_PLAN.md`。
- 口径：只读核对，未执行构建与测试；结论来自代码阅读与仓库内既有单测 / E2E 断言。行号均指上述 HEAD；`docs/PRODUCT_TECH_PLAN.md` 的行号指本次修改前的版本（该文件本次同步修正了事实漂移，行号已偏移）。
- `vscode/src/extension.ts` 在工作区有未提交的重构（抽出 `cliPath.ts` / `discovery.ts` 并新增对应单测）；涉及该文件的结论按 HEAD 行号给出，重构的影响在 E3 单独说明。

### 结论总览

| 编号 | 结论 | 依据（摘要） |
|---|---|---|
| P1 | 已关闭 | 类内 friend 声明 + 主文件非 inline 定义、逐成员打印（`engine_match.cpp:236-278, 386-413, 737-777`） |
| P2 | 已关闭 | AST 类型分类 + 容器内容打印（`type_format.cpp:58-95`） |
| P3 | 已关闭 | 插件整行选区不传 `--var`，CLI 整行兜底（`extension.ts:84-102, 438-443`；`engine_match.cpp:780-809`） |
| P4 | 已关闭 | `--position` 优先于 `--var`（`engine_match.cpp:347-354, 587-599`） |
| P5 | 部分关闭 | 条目缺失已降级；db 不可读 / 解析失败仍报错退出 1 |
| P6 | 已关闭（索引侧） | 分块流式扫描 + 性能门禁（`compile_index.cpp:54-200`；`ci.yml:46-52`）；内存峰值见 N1，解析侧 NFR 见 N8 |
| P7 | 仍开放 | 无文件大小 / 耗时阈值与提示 |
| P8 | 已关闭 | `--comment` / `--strip` 目录递归批量（`ops.cpp:26-153`） |
| P9 | 部分关闭 | `--strip` 闭环已落地；无显式回退命令，friend 注入不可由工具撤销 |
| P10 | 已关闭 | 地址兜底带类型名（`engine_match.cpp:428-435`） |
| P11 | 已关闭 | `--marker` / `--template` + 插件配置项 |
| P12 | 已关闭（本次补正示例） | 参数名与 1-based 已改；示例插入点本次修正 |
| P13 | 已关闭（本次补记） | `--write` 已在规划 §3.3 补记 |
| E1 | 已关闭 | `tools/bench_big_cc.py` + CI core job（Linux） |
| E2 | 已关闭 | B 组 E2E 双平台（`ci.yml:76-93, 177-180`） |
| E3 | 部分关闭 | `protocol` / `mcp` 有单测；`extension.ts` 仍无 |
| E4 | 已关闭 | README 测试统计 101 / 320 与实测一致，范围与演进方向已更新 |
| E5 | 仍开放 | release 矩阵仍只有 Linux / Windows |
| E6 | 仍开放 | `vscode/package.json` 仍为 0.3.0；版本源变多，见 N3 |
| E7 | 仍开放 | CI / E2E 仍绑定 `sample.cpp` 等 fixture 行号 |
| C1 | 本地已关闭 | 本地均为 23.1.3；飞书侧本次无法核实 |
| C2 | 已关闭 | 同 P1 |
| C3 | 已关闭 | 同 P6 |
| C4 | 已关闭 | AGENTS 已改写，`alreadyObserved()` + 回环 E2E |
| C5 | 已关闭（本次补正示例） | 同 P12 |
| C6 | 已关闭 | `--compile-commands`（`c68b582`） |
| C7 | 已关闭 | 同 P10 |
| C8 | 已关闭（本次修正） | 规划 §3.2 / §6.1 的 “mtime / hash” 已改为 mtime + size |

### 产品能力（P1–P13）

**P1 已关闭。**

- 实现：`src/clang/engine_match.cpp:236-242` 类内只注入 `friend std::ostream& operator<<(std::ostream&, const T&);` 声明；`:247-278` 非 inline 定义逐成员打印（可流式成员取值，其余 `名字(类型)@地址`，位域跳过）；`:386-413` 需显式 `--friend`，跳过模板类与类内已有 `operator<<`，并用 `SM.isInSystemHeader` + `C_User` 排除第三方 / 系统头；`:737-777` 声明 edit 落到类所在头文件、定义追加到主文件末尾。
- 提交：`78d2b2d`（按本报告修复）、`a0c7e17`（文档对齐）。回归：`tools/e2e_bgroup.py:134-166`（B：跨文件数组、声明以 `;` 结尾且不含 `{` / `inline`、定义读 `_v.level`）、`:186-196`（D 幂等）。
- 残留：定义只写在当前主文件，其他 TU 只见到声明（`README.md:253`）；`src/logengine/args.h:26-27` 注释仍写 “inline friend”（见 N5）。

**P2 已关闭。** `src/clang/type_format.cpp:111-220` 按 `QualType` 分类；`:58-95` 容器（vector / deque / list / forward_list / array / set 系 / map 系）生成 range-for IIFE 内容打印，嵌套上限 2（`:13`）；`src/clang/engine_match.cpp:378-385` 引擎侧只走 AST 分类 + `operator<<` 实查，`:459, :778-779` 缺 `<sstream>` 时补 include。提交 `1c8b4cc`；回归 `tools/e2e_bgroup.py:315-364`（J）。

**P3 已关闭。** 插件 `vscode/src/extension.ts:84-102` 整行 / 跨行选区返回 `lineOnly` 且 `name` 为空，`:438-443` 仅在拿到标识符时传 `--var`、`--position` 始终传；CLI `src/clang/engine_match.cpp:780-809` 在无任何 edit 且有 position 时在选中行行首插 `[obs] line N`（空行 / 已注入跳过）。提交 `78d2b2d`；回归 `tools/e2e_bgroup.py:241-246`。

**P4 已关闭。** `src/clang/engine_match.cpp:587-599` positions 非空即走位置模式（匹配全部引用 + 声明，回调按位置过滤，`--var` 不参与）；`:347-354` 先位置过滤再 canonical decl 去重。回归 `tools/e2e_bgroup.py:233-239`（`--var imageCount --position 11:14` 只产出 1 条）。

**P5 部分关闭。**

- 已关闭：`src/clang/engine_clang.cpp:389-398` 条目缺失不再报错，写 `warn`；`:203-325` `templateFallback` 产出模板日志（inject 地址形式 / 整行标记，comment 逐行加 `// `，`--friend` 忽略并提示）；`:329-361` 多目标降级；`src/main.cpp:118-119` 提示走 stderr、退出码 0。提交 `78d2b2d`；回归 `tools/e2e_bgroup.py:296-313`（I）。
- 仍开放：`compile_commands.json` 不存在 / 不可读时 `src/logengine/compile_index.cpp:56-60` → `src/clang/engine_clang.cpp:379-384` → `src/main.cpp:114-117` 报错退出 1；条目存在但解析失败（参数过期、缺头文件）时 `src/clang/engine_clang.cpp:463-480` 同样退出 1（会话路径 `src/clang/engine_session.cpp:269-287` 只回退 ClangTool，不走文本降级）。规划 §6.1 该风险项写的是“编译参数缺失 / 变更 → 解析失败或参数过期”。

**P6 已关闭（索引侧）。** `src/logengine/compile_index.cpp:54-200` 256KB 分块流式状态机，`:292-317` `build()` 不再整载；查询 `:328-378` seek+read 单条。单测 `tests/test_compile_index.cpp:291-316`（跨块边界）。门禁：`.github/workflows/ci.yml:46-52`（core job Linux）+ `tools/bench_big_cc.py:37-47`（冷扫 ≤60s、save / load ≤15s、单条定位 ≤5ms、峰值 RSS ≤512MB）。提交 `78d2b2d`、`1c8b4cc`。内存峰值残留见 N1；“右键 ≤1–2 秒”在解析侧的情况见 N8。

**P7 仍开放。** `src/` 全仓没有文件大小 / 耗时阈值判断或提示（`file_size` 只出现在 AST 缓存键 `src/clang/engine_session.cpp:148` 与 PCH 调试输出 `src/clang/engine_pch.cpp:286`）；只有 PCH（`src/clang/engine_pch.cpp`）与 MCP AST 缓存（`src/clang/engine_session.cpp`）两条加速路径。插件侧只有超时：CLI 20s（`vscode/src/extension.ts:28`）、MCP 请求 60s（`vscode/src/mcp.ts:236`）。

**P8 已关闭。** `src/main.cpp:94, :101`；`src/clang/ops.cpp:26-42` 递归枚举（跳过隐藏目录与 `node_modules`、排序）、`:46-109` `--comment` 目录批量（有条目走 AST、无条目走文本降级；单文件失败只警告，全失败才退出 1；跨文件数组）、`:111-153` `--strip` 目录批量。回归 `tools/e2e_bgroup.py:388-421`（L）、`:423-495`（M）。

**P9 部分关闭。**

- 已关闭：`src/logengine/strip.cpp:47-109` 按 `"[obs]` / `// [obs-auto]` 约定整行删除（同行尾随代码连接删除），与 `--inject` 构成闭环；插件命令 `logcommenter.strip`（`vscode/package.json:39-42, 62-65, 67-73`；`vscode/src/extension.ts:504-541`，目录递归带模态确认）。回归 `tools/e2e_bgroup.py:423-495`（M）、`tools/e2e_mcp.py:202-240`（P6）。
- 仍开放：没有显式“撤销 / 回退”命令；friend 注入的声明与定义 `--strip` 不动（`src/logengine/strip.cpp:73-75` 只认两个标记；`vscode/src/extension.ts:521-522` 提示“friend 注入不受影响”），误注入只能靠编辑器 undo。
- **2026-12-17 更新**：friend 注入行已带 `// [obs-friend]` 标记，`--strip` 可整行移除并字节级还原（命名空间包裹行、头文件自动补的 `<ostream>` include 一并撤销）；仍无独立 undo 命令。

**P10 已关闭。** `src/clang/engine_match.cpp:428-435` 地址兜底文本含 `" type=" + 类型名`；friend 定义的成员兜底同样带类型名（`:270-272`）。提交 `78d2b2d`。

**P11 已关闭。** CLI `src/logengine/args.cpp:77-86`（`--marker` / `--template`）；插件 `vscode/package.json:88-97`（`logcommenter.marker` / `logcommenter.template`），`vscode/src/extension.ts:445-447, 472-473`；MCP `src/clang/mcp_server.cpp:73-74, 83`；模板渲染 `src/logengine/format_table.cpp:125-152`。回归 `tools/e2e_bgroup.py:366-386`（K）、`:497-534`（N）。提交 `1c8b4cc`、`16d0433`。规划 §6.2 仍把它们列为未决事项，本次已在 `docs/PRODUCT_TECH_PLAN.md` 标注落地情况。

**P12 已关闭（本次补正示例）。** 参数名与列基准已由 `c68b582` 改为 `--compile-commands` 与 1-based（`docs/PRODUCT_TECH_PLAN.md:73, 80-81`）。但示例的插入点（行首 col 1、文本以 `\n` 结尾）与实现不符：变量命中时插在声明语句之后的行尾，col = 行长 + 1、文本以 `\n` 开头（`src/clang/engine_match.cpp:436-458, 491-492`）；col 1 + 尾换行只出现在整行兜底且文本是 `[obs] line N`（`:800-806`）。本次已把示例改成实现真实形态。

**P13 已关闭（本次补记）。** `src/main.cpp:120-128`（`--write` 落盘、stdout 仍出 JSON、写失败退出 1）、`src/logengine/file_apply.cpp:73-193`（按 file 分组、BOM / CRLF 保持、纯插入与区间替换）。提交 `b253390`。原差距是“方案文档未记录该扩展”，本次已在 `docs/PRODUCT_TECH_PLAN.md` §3.3 补记。

### 工程质量 / 发布（E1–E7）

**E1 已关闭。** `.github/workflows/ci.yml:46-52`；`tools/bench_big_cc.py:37-47`；`tools/bench_index.cpp`；`CMakeLists.txt:50-55`（`logcommenter_bench`）。提交 `1c8b4cc`。门禁只在 Linux core job 跑。

**E2 已关闭。** `.github/workflows/ci.yml:76-93`（ast job 矩阵 ubuntu + windows）、`:177-180`（B 组双平台）；`tools/e2e_bgroup.py:39-61`（clang++ 解析顺序）。提交 `2bb96d5`；`d072679`、`d3e4d72`、`483c265` 修 Windows 绿门禁。

**E3 部分关闭。** CI 跑 `node --test dist/test/*.test.js`（`.github/workflows/ci.yml:69-71`），覆盖 `vscode/test/protocol.test.ts`（7 个用例：字节列↔UTF-16、跨文件数组、`editPositions`）与 `vscode/test/mcp.test.ts`（21 个 `test()`：20 个纯逻辑——行分帧、id 路由、CLI args→tool 换算、结果解析——加 1 个默认 skip 的集成冒烟）。`vscode/src/extension.ts` 本身仍无单测：CLI 路径解析（`:115-130`）、compile_commands 探测（`:226-249`）、`applyEdits`（`:390-412`）、自动下载（`:192-220`）都在该文件里且直接依赖 vscode。工作区未提交的重构把前两项抽到 `vscode/src/cliPath.ts` / `vscode/src/discovery.ts` 并新增 `cliPath.test.ts`（11 个用例）/ `discovery.test.ts`（9 个用例），行为声明“与旧实现完全一致”（未找到时仍抛错）；落地后剩余范围只有 `applyEdits` 与命令编排。

**E4 已关闭。** `README.md:208`（“101 cases / 320 checks” 与 `tests/` 实测一致：101 个 `TEST_CASE`、320 处 `EXPECT_*`）、`:73`（支持范围已含形参 / 全局变量 / `--friend`）、`:250-254`（演进方向已把插件列为已实现）。提交 `c68b582`、`a0c7e17`。

**E5 仍开放。** `.github/workflows/release.yml:20-33` 矩阵仍只有 ubuntu / windows；`README.md:241`（macOS 暂不支持）；插件自动下载仅 win32 / linux（`vscode/src/extension.ts:195-197`；工作区 `vscode/src/cliPath.ts:81-90`）。core job 含 macOS（`.github/workflows/ci.yml:22-24`）但没有 macOS release。

**E6 仍开放（版本源变多，见 N3）。** `vscode/package.json:5` 仍为 `0.3.0`；发布时由 workflow 按 tag 同步（`.github/workflows/publish-npm.yml:55-65`、`.github/workflows/publish-vsmp.yml:58-68`）；`AGENTS.md:175-176` 已记录该坑。`src/clang/mcp_server.cpp:19` 的 `kServerVersion` 需手工同步（`91d31f8`）。

**E7 仍开放。** `.github/workflows/ci.yml:157-171`（`--position 10:8`、`14:12` 绑定 `src/sample.cpp:10, 14`）；`tools/e2e_mcp.py:185-189`（`10:8`、`11:10`）；`tools/e2e_bgroup.py:225-246`（`tests/e2e/noise_sample.cpp:11`、`--position 11:1` 绑定 `tests/e2e/friend_sample.cpp:11`）。`AGENTS.md:166-167` 只记录了 sample.cpp 部分。

### 文档与代码冲突（C1–C8）

**C1 本地已关闭，飞书侧无法核实。** 本地均为 23.1.3：`docs/PRODUCT_TECH_PLAN.md:37`、`tools/fetch_llvm.sh:12`、`.github/workflows/toolchain.yml:25`、`README.md:158`（提交 `ec44142`）。飞书文档是外部链接，本次未访问；`AGENTS.md:140` 称两份已同步。

**C2 已关闭。** 同 P1；`README.md:45-48, 253`、`AGENTS.md:138-139` 与实现一致。

**C3 已关闭。** 同 P6。

**C4 已关闭。** `AGENTS.md:133-137` 已改为“跨调用由 `alreadyObserved()` 实现”；`src/clang/engine_match.cpp:453-455, 514-522`；`tools/e2e_apply_check.py:60-63`；`tools/e2e_bgroup.py:186-196`。提交 `ec44142`、`c68b582`。

**C5 已关闭（本次补正示例）。** 同 P12。

**C6 已关闭。** `docs/PRODUCT_TECH_PLAN.md:73`；提交 `c68b582`。

**C7 已关闭。** 同 P10。

**C8 已关闭（本次修正）。** 规划 §3.2 / §6.1 原写 “mtime / hash”；实现是 mtime + size 双检（`src/logengine/compile_index.cpp:498-505`，记录于 `:297-302`；回归 `tests/test_compile_index.cpp:127-153`）。本次已改 `docs/PRODUCT_TECH_PLAN.md`。

### 复核后仍开放的条目

- P5（部分）：db 不可读 / 解析失败不降级。
- P7：超大文件无降级提示。
- P9（部分）：无显式回退命令，friend 注入不可由工具撤销。
- E3（部分）：`extension.ts` 无单测。
- E5：macOS 无 release。
- E6：版本源漂移。
- E7：E2E 与 fixture 行号耦合。

## 本次复核新发现的差距

只列本次核实过的问题；证据行号同复核基线。

**N1. 索引构建的内存峰值仍与条目数同量级（中）**

`build()` 先把全部条目的 `file` / `directory` 字符串攒进 `std::vector<FileEntry>`（`src/logengine/compile_index.cpp:294-313`），再落 `idx_` 与 `norm_` 两张 `std::map`（`src/logengine/compile_index.h:64-65`，`norm_` 每条 1–2 个键）。`README.md:106` 的实测是 300MB / 50 万条 db 峰值 RSS 410MB，门禁上限 512MB（`tools/bench_big_cc.py:42`）——上限高于 db 本身。规划 §3.2 的“内存可忽略”仍不成立，只是从“与文件大小同量级”变成“与条目数同量级”（本次已把规划措辞改准）。

**N2. 插件层找不到 compile_commands.json 时直接报错，CLI 降级在插件侧不可达（中）**

`vscode/src/extension.ts:226-249` 向上探测到根仍无 `compile_commands.json` 时抛错，`inject` / `comment` 的 catch 只弹错误（`:461-464`、`:495-498`），不会调用 CLI——而 CLI 对“db 文件不存在”本身也不降级（见 P5）。用户必须先配置 `logcommenter.compileCommands` 且指向一个可读的 db，才能用上“条目缺失 → 模板日志”的降级。工作区重构后的 `vscode/src/discovery.ts:64-66` 行为一致（仍抛 `CompileCommandsNotFoundError`）。

**N3. 版本号三处硬编码且互不一致（低中）**

`vscode/package.json:5` = `0.3.0`、`src/clang/mcp_server.cpp:19` `kServerVersion = "0.5.0"`、`vscode/src/mcp.ts:344` clientInfo `version: '0.4.0'`；`contrib/scoop/logcommenter.json:2` 已跟到 `0.5.0`；`CMakeLists.txt:3` 的 `project()` 未设 `VERSION`。发布链路只同步 package.json（`.github/workflows/publish-npm.yml:55-65`、`.github/workflows/publish-vsmp.yml:58-68`），`mcp_server.cpp` 靠手工改（`91d31f8`）。

**N4. `format_table` 的字符串启发式已无生产调用方（低）**

`src/logengine/format_table.cpp:59-123` 的 `isPrimitiveStreamable` / `formatForType` 全仓引用只有自身定义与 `tests/test_format_table.cpp`（24 处 `formatForType` 调用）；引擎走 `formatForQualType`（`src/clang/engine_match.cpp:378`），文本降级直接用地址形式（`src/clang/engine_clang.cpp:290-295`）。`AGENTS.md:131-132` 称它“保留给无 AST 路径与 operator<< 拼写近似”——实际无 AST 路径也不用，只有 `simplifyType` 仍被 `operator<<` 实查用到（`src/clang/engine_match.cpp:204`）。

**N5. 代码 / 测试注释与实现漂移（低）**

- `src/logengine/args.h:26-27`：`friend_` 注释仍写“注入 inline friend operator<<”，实现已是类内声明 + 主文件非 inline 定义。
- `src/clang/engine_clang.cpp:77-85`：`findResourceDir` 的探测顺序注释只剩 3 步且挂在 `sanitizeCompileArgs` 头上；实现已搬到 `src/clang/engine_pch.cpp:75-103`（4 步，含逐级向上探测 `.toolchain`）。
- `tests/test_compile_index.cpp:318-319`：注释仍说 `#logc-idx-v2` / “v2 缓存”，缓存格式已是 v4（`src/logengine/compile_index.cpp:386, 416`）。
- `tests/e2e/friend_sample.cpp:6`：称“布局行号与 tools/e2e_bgroup.py 无强耦合”，但 `tools/e2e_bgroup.py:242-243` 用了 `--position 11:1`。

**N6. 多位置整行兜底会被“任一位置命中”整体放弃（低）**

`src/clang/engine_match.cpp:786-787` 的整行兜底只在 `edits->empty()` 时触发；MCP `positions[]` 中未落在变量 token 上的位置，在同批其他位置命中时静默无产出。CLI / 插件的单位置调用不受影响。

**2026-12-17 更新**：已改为逐位置判断（`Collector::posHits` 记录命中位置；未命中的位置各自走整行兜底、同行去重），回归 `tools/e2e_mcp.py` P4b。

**N7. E2E 整行场景不再模拟插件的真实调用形态（低）**

`tools/e2e_bgroup.py:241-243` 以 `--var "  Gadget g;" --position 11:1` 模拟“插件会把整行文本当 `--var` 传”；插件自 `78d2b2d` 起整行选区不再传 `--var`（`vscode/src/extension.ts:438-439`）。场景仍覆盖“位置未命中 → 整行兜底”，但注释与调用形态已过期。

**N8. “右键响应 ≤ 1–2 秒”在重模板 TU 上未达成（中；依据 README 自述实测，本次未复测）**

`README.md:224-225`：单文件 inject 1.3–1.8s（GrPipeline.cpp，无 PCH 命中）、pybind11 TU 冷解析 7.7s；`README.md:231`：20 个 TU 抽样 0.6–2.3s（中位 1.15s，无 PCH 命中）；`README.md:118`：Vulkan 工程冷 8.3s → 暖 2.7s。缓解手段（PCH、MCP AST 缓存）已落地，但首次 / 未命中仍超出 `docs/PRODUCT_TECH_PLAN.md:35` 的 NFR。

**N9. MCP `inject` 的 schema 暴露了未使用的 `marker` 参数（低）**

`src/clang/mcp_server.cpp:73` 把 `marker` 列入 `inject` 的入参，`dispatchTool` 对所有 tool 都写入 `a.marker`（`:141-143`），但 inject 路径不读它（只有 comment 用：`src/clang/engine_match.cpp:176`、`src/clang/engine_clang.cpp:234`）。

## 历史快照（2026-11 原文）

> 分析对象：飞书文档「logcommenter 产品技术规划文档」（https://my.feishu.cn/docx/BQNIdO5uToEvLJxrPj6cu9rFnNg，revision 4）与仓库内 `docs/PRODUCT_TECH_PLAN.md`，对照 `src/logengine`、`src/clang`、`src/main.cpp`、`tests`、`vscode/`、`.github/workflows`、`tools/`、`AGENTS.md`、`README.md`。
> 性质：只读核对，未修改代码、未执行构建。以下结论均基于已读取的文件内容与 git 历史。

## 结论摘要

两份文档主体同版，但飞书版在 LLVM 版本号上过时（仍写 21.1.4），本地 md 已在提交 `ec44142` 改为 23.1.3；飞书版另有 3 个 html5 可视化块，本地 md 以 mermaid/表格呈现，无对应内容。

实现层面：CLI/插件骨架、偏移索引、TextEdit 协议、声明点插入、`--comment`、同次调用去重、跨文件 friend TextEdit 等主干能力已落地并有测试。主要差距集中在：friend 注入的落地形态与已拍板方案不一致且未真正观测成员；容器等复杂类型仍走地址兜底；插件层“整行注入”不可达、选区不精确（同名变量会被全文件注入）；编译参数缺失时无降级；索引构建把整份 compile_commands 读入内存，与“流式扫描、内存可忽略”的规划冲突，且 1–2s 性能目标未达成/未验证。

文档层面存在多处需修正的事实漂移：飞书 LLVM 版本、AGENTS 的“跨调用幂等未实现”（实际已实现）、README 的测试统计/支持范围/演进方向、规划 JSON 示例的 0-based 列基准与 CLI 参数名。

---

## 一、两份文档关系判断

**结论：主体是同一版规划，但不是严格同一 revision，双方各有“新”处。**

- 正文结构、章节、表格内容、里程碑、风险项与 `docs/PRODUCT_TECH_PLAN.md` 完全一致；飞书端 revision 4。
- **飞书版版本号过时**：非功能需求写 “LLVM 21.1.4 / Clang”，本地 md 已在最近一次提交（`ec44142`）改为 “LLVM 23.1.3 / Clang”，飞书未同步这次修订。
- **飞书版多出 3 个 html5 可视化块**（整体架构、编译参数对比、决策取舍+路线图），本地 md 对应内容是 mermaid 流程图和静态表格，无这些可视化。
- 飞书版无 md 之外的新增文字内容；其余表述与 md 一致。

因此：本地 md 在版本事实上更新，飞书在可视化呈现上更丰富，不能视为同一 revision。

---

## 二、产品能力差距（按重要性排序）

### P1. friend 注入与已拍板方案不一致，且并未真正观测 private 成员（高）

- **规划原意**：§4.1 “在类的真实定义（头文件）处注入 friend **声明**，函数定义放 .cpp 且**非 inline**”；目的是观测 private 成员。
- **当前状态**：不一致 + 部分实现。实现是在类内注入 **inline friend 定义**，函数体只打印 `"Type@地址"`，没有读取任何成员值。
- **证据**：`src/clang/engine_clang.cpp:189-196`（friend 文本生成）、`src/clang/engine_clang.cpp:297-311`（注入判定与落地）。
- **影响**：①与方案文档的 ABI 论证前提（声明进头文件、定义非 inline）不符，README/AGENTS 仍在重复旧拍板说法；②friend 分支观测效果等同地址兜底，未兑现“观测 private 成员”的核心价值；③代码未区分“用户可改类”与“第三方/系统头”，仅排除模板类和已有 `operator<<`，理论上可向第三方头注入。

### P2. 容器/复杂类型未达“类型感知”承诺（高）

- **规划原意**：§3.4 “int 直接打印，string 打印内容，指针 / **容器**按格式表扩展”。
- **当前状态**：部分实现。格式表只覆盖基础类型、`std::string`、`char*`、普通指针；`std::vector` 等容器无 `operator<<`，直接落到 `(ptr)` 地址兜底。
- **证据**：`src/logengine/format_table.cpp:59-123`（可选流式类型）；`src/clang/engine_clang.cpp:286-323`（`operator<<` 实查与地址兜底）。
- **影响**：F1 的“类型感知”退化为“基础类型 + 地址”，容器内容不可观测，与产品定位有差距。

### P3. “选中整行注入”在插件层不可达（高）

- **规划原意**：F1 “选中变量或整行”；§3.4 “选中整行插入该行前”。
- **当前状态**：CLI 有兜底、插件未接通。整行兜底仅在 `--var` 为空且无其他 edit 时触发；但插件始终传 `--var`。选中整行时 `name` 是整行文本，`varDecl(hasName(...))` 匹配为空，兜底不触发，最终报 “no matching target found”。
- **证据**：`src/clang/engine_clang.cpp:534-555`（行标记兜底）；`vscode/src/extension.ts:199-210`（插件始终传 `--var`）。
- **影响**：F1 的整行场景在 VSCode 中不可用，用户只能在标识符上右键。

### P4. 选区定位不精确，可能全文件同名变量误注入（高）

- **规划原意**：§3.4 “选区映射到 AST 节点”。
- **当前状态**：不一致。CLI 在 `--var` 非空时只挂 `hasName` matcher，`--position` 仅在 `else if` 分支生效；插件却同时传 `--var` 与 `--position`。若同一文件多个函数各有同名变量（如多个 `i`），会全部注入。
- **证据**：`src/clang/engine_clang.cpp:458-466`（matcher 分支）；`vscode/src/extension.ts:202-208`（同时传参与位置）。
- **影响**：右键一次可能产生多处 edit，“选区”语义退化为“按名字全文件匹配”。

### P5. 编译参数缺失/过期时无降级（中高）

- **规划原意**：§6.1 “降级为仅插入模板日志并提示，不中断操作”。
- **当前状态**：未实现。查不到 compile_commands 条目直接报错并退出 1。
- **证据**：`src/clang/engine_clang.cpp:906-910`（条目缺失报错）；`src/main.cpp:74-79`（错误返回）。
- **影响**：新文件、未进 compile_commands 的临时文件无法使用，与“不中断操作”的容错目标相反。

### P6. 1GB 索引构建“整载”文件，与规划的流式扫描冲突；性能目标未达成（高）

- **规划原意**：§3.2 “一次性**流式扫描** 1GB（只记录偏移，内存可忽略）”；§2.2 右键 ≤1–2 秒、不扫描 1GB、不常驻额外内存。
- **当前状态**：与规划不一致。`build()` 先把整份 `compile_commands.json` 读进 `std::string` 再扫描；查询本身确实是 seek+read（这一点符合规划）。首次建索引会有文件级内存峰值。
- **证据**：`src/logengine/compile_index.cpp:270-288`（构建流程）；`src/logengine/compile_index.cpp:172-188`（整文件读入）；`README.md:88`（实测重模板项目暖跑 2.7s、冷 8.3s）。
- **影响**：首次运行内存峰值与文件大小同量级，可能与 clangd 抢内存；规划自称“内存可忽略”不成立；1–2s NFR 未覆盖，仓库无性能/大文件基准门禁。

### P7. 超大文件解析无降级提示（中）

- **规划原意**：§6.1 “对超大文件降级提示”。
- **当前状态**：未实现。只有 PCH 加速路径，无文件大小/耗时阈值判断与提示。
- **证据**：`src/clang/engine_clang.cpp:911-931`（PCH 构建/装载路径）。
- **影响**：冷启动或 PCH 未命中时用户无预期，短进程可能长时间无响应直至插件超时（20s）。

### P8. `--comment` 是单文件处理，不是项目级批量（中）

- **规划原意**：F2 “按标记**批量**注释（沿用现有能力）”。
- **当前状态**：部分实现。CLI 强制 `--file`，一次只处理一个文件，无目录遍历。
- **证据**：`src/main.cpp:63-67`（文件必填）。
- **影响**：“上线前全仓清理”需逐文件或外部脚本驱动，与“批量”预期有落差。

### P9. 无显式回退机制（中）

- **规划原意**：M2 “applyEdit 增量合并；**回退机制**”。
- **当前状态**：未实现。插件只有错误提示/状态栏消息，没有撤销或回退命令，依赖 VSCode 原生 undo。
- **证据**：`vscode/src/extension.ts:185-247`（注入/注释命令与提示）。
- **影响**：friend 注入会改头文件，误操作后没有工具级的一键还原入口，风险偏高。

### P10. 地址兜底不带类型名（低）

- **规划原意**：§4.1 “回退为**地址 + 类型名**”。
- **当前状态**：不一致。回退文本只有 `(const void*)&var`，无类型名。
- **证据**：`src/clang/engine_clang.cpp:318-323`（兜底日志文本）。
- **影响**：多对象场景日志难以辨认类型；与文档描述不符。

### P11. 未决事项仍未决：标记字符串与观测模板不可配置（低中）

- **规划原意**：§6.2 “标记字符串策略（默认 pengtest）是否需要配置化”“观测日志的插入格式规范与可配置模板”。
- **当前状态**：未实现。`pengtest` 硬编码，观测语句模板硬编码，插件配置项中无对应开关。
- **证据**：`src/clang/engine_clang.cpp:126-128`（标记硬编码）；`src/clang/engine_clang.cpp:312-323`（日志模板硬编码）；`vscode/package.json:59-73`（配置项清单）。
- **影响**：换标记或改日志格式必须改代码/重编译。

### P12. CLI 协议示例与实现不一致（低）

- **规划原意**：§3.3 示例使用 `--compile-dir out/build/VS`，JSON 示例用 `col: 0`（0-based）。
- **当前状态**：实现是 `--compile-commands <path>`；列基准为 1-based（`col ≥ 1`，`col = 行长 + 1` 为行尾）。
- **证据**：`src/main.cpp:17-33`（用法说明）；`src/logengine/text_edit.h:8-17`（列基准语义）。
- **影响**：按文档示例接入会参数名不匹配、列基准错位。

### P13. `--write` 属规划外扩展（低）

- **规划原意**：§3.3 关键约束是“输出增量 TextEdit 而非整文件写盘”。
- **当前状态**：默认遵守；新增显式 `--write` 时直接改写文件（含跨文件 friend 头文件）。
- **证据**：`src/main.cpp:80-88`（写盘分支）。
- **影响**：默认路径安全；但方案文档未记录该扩展，读者会误以为不存在写盘能力。

> **已对齐项（供参考）**：偏移索引 seek+read 单条、mtime/size 失效、短生命周期 CLI、单文件 AST 解析、JSON TextEdit + 插件 applyEdit、声明后/for-if 体首插入、`--comment` 可逆、同次调用 canonical decl 去重、跨文件 friend TextEdit 协议，均有实现与测试。

---

## 三、工程质量 / 发布差距

### E1. 索引与大文件性能无测试门禁

单测只覆盖小样本索引与缓存往返，没有 1GB 级或耗时基准；CI 也无性能断言。P6 的“整载”问题因此长期不可见。
证据：`tests/test_compile_index.cpp:51-300`。

### E2. B 组 E2E 仅 Linux 跑，Windows 覆盖偏弱

friend 注入、模板类跳过、头文件噪声、PCH 等价性等 B 组只在 Ubuntu 执行；Windows 只跑 A 组（comment/inject var/position/对象兜底）。跨平台行为差异（尤其 MSVC 驱动参数清洗、resource-dir）缺少系统级验证。
证据：`.github/workflows/ci.yml:169-173`。

### E3. 插件仅协议层有单测

CI 只跑 `protocol.test.js`；`extension.ts` 的 CLI 路径解析、compile_commands 探测、applyEdits 字节列换算无单测。
证据：`.github/workflows/ci.yml:61-63`。

### E4. README 多处与现状脱节

- 测试统计仍写 “23 cases / 74 checks”，实际约有 74 个 `TEST_CASE`，checks 数也已变化：`README.md:142`。
- “范围：当前仅支持函数局部变量；全局/类成员观测（friend 注入）与形参观测见演进方向”与实现不符：代码已支持形参、position 模式下全局变量、`--friend`：`README.md:53`。
- “演进方向”仍把 VSCode 插件列为未来项，实际 `vscode/` 已实现并发布：`README.md:156-157`。

### E5. macOS 只覆盖纯逻辑，无 release

`core` job 含 macOS，但 release 矩阵只有 Linux/Windows。这与规划“Windows + Linux”不冲突，属已知限制，但用户侧容易误解为全平台可用。
证据：`.github/workflows/release.yml:21-33`；`README.md:152`。

### E6. 版本源漂移

插件包版本以 tag 为唯一来源，而 `vscode/package.json` 的 `0.3.0` 可能滞后于最新 release；AGENTS 已记录该坑，仍属发布期易误读点。
证据：`vscode/package.json:5`。

### E7. E2E 与 sample.cpp 行号强耦合

CI 的 `--position 10:8` / `14:12` 与 `src/sample.cpp` 布局绑定；改样例行会连带红 CI，脆弱但可接受。
证据：`src/sample.cpp:10-14`。

---

## 四、文档与代码 / AGENTS 的明确冲突

| 编号 | 冲突点 | 文档说法 | 代码现状 | 证据 |
|---|---|---|---|---|
| C1 | LLVM 版本 | 飞书 “21.1.4” | 本地 md/CMake/toolchain “23.1.3” | `docs/PRODUCT_TECH_PLAN.md`；提交 `ec44142` |
| C2 | friend 方案 | 规划 §4.1、README、AGENTS 称“声明进头文件、定义放 .cpp 非 inline” | 类内 inline friend 定义 | `src/clang/engine_clang.cpp:189-196` |
| C3 | 索引构建方式 | 规划 §3.2 “流式扫描、内存可忽略” | 整载文件后扫描 | `src/logengine/compile_index.cpp:270-288` |
| C4 | 幂等状态 | AGENTS 写“跨调用检测已有 `[obs]` 行尚未实现，属产品待办” | 已实现 `alreadyObserved()`，并有回环幂等 E2E | `src/clang/engine_clang.cpp:341-343`、`394-403`；`tools/e2e_apply_check.py:59-62`；`tools/e2e_bgroup.py:122-132` |
| C5 | JSON 列基准 | 规划示例 `col: 0` | 1-based（`col ≥ 1`） | `src/logengine/text_edit.h:8-17` |
| C6 | CLI 参数名 | 规划 `--compile-dir` | 实现 `--compile-commands` | `src/main.cpp:17-33` |
| C7 | 地址兜底 | 规划“地址 + 类型名” | 仅地址 | `src/clang/engine_clang.cpp:318-323` |
| C8 | 索引失效方式 | 规划“mtime / hash” | “mtime + size 双检” | `src/logengine/compile_index.cpp:459-466` |

补充：README 的测试统计/支持范围/演进方向过期（见 E4），亦属文档与代码冲突。

---

## 五、优先处理顺序

1. **修正文档事实**：飞书 LLVM 版本、AGENTS 幂等条目、README 测试统计/范围/演进方向。
2. **对齐 friend 方案与实现**：决定是改实现还是改文档，否则这是“已拍板方案未被遵守”的信任问题。
3. **评估索引构建整载 1GB 的内存风险（P6）**：与产品核心卖点“不扫描 1GB / 不与 clangd 抢内存”直接冲突的最大工程风险。
4. **明确“整行注入”和“选区精确性”的插件层行为（P3/P4）**：否则 F1 的验收标准在真实使用中不成立。
5. **补齐容错与降级（P5/P7）**，并为索引/性能补基准门禁（E1/E2）。
