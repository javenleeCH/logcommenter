# AGENTS.md

面向 coding agent 的仓库工作须知：构建/测试命令、关键机制、历史踩坑。

## 交付约定（用户长期指令）

- 每次更改结束必须：全量回归绿 → commit → **push origin main** → 给出**项目评分**
  （价值/功能/代码质量/测试/性能/文档/生态等维度，随本次改动更新分数与依据）。
- 推送走 SSH（origin 已配 git@github.com:...；https 需代理且 OAuth token 缺
  workflow scope）。gh CLI 需 `$env:HTTPS_PROXY='http://127.0.0.1:7890'`。

## 构建与测试

- 完整构建（消费预编译 LLVM/Clang 23 静态工具链，不再从源码构建 LLVM）：
  Linux/macOS：`./build.sh`（release，默认；`./build.sh debug` 用 Debug 版）；
  Windows（MSVC，需 vcvarsall/msvc-dev-cmd 环境，含 Git bash）：`build.bat` / `build.bat debug`。
  预编译工具链下载到 `.toolchain/`（release）或 `.toolchain-debug/`（debug，带 -g 符号）；
  本机已装 LLVM 时直接 export `LLVM_DIR`/`Clang_DIR` 跳过下载。
- 预编译工具链由 `.github/workflows/toolchain.yml` **手动 dispatch** 构建（`build_type` 选
  `release`/`debug`，仅在 LLVM 版本/构建类型变化时跑一次），产物上传到 `toolchain-llvm-<ver>`
  release asset（release 无后缀，debug 带 `-debug` 后缀），CI/release 经 `tools/fetch_llvm.sh`
  只下载 **release** 版复用。
- Debug 版 LLVM 仅用于本地步进调试 LLVM 内部：`./build.sh debug` 会下载 `.toolchain-debug`
  并以 `unix-default-debug` preset（Debug）编译，可单步进 clang::tooling 等库函数。门禁（CI/release）
  始终是 release 版 + Release 构建，不受影响。
- 纯逻辑单测（改 `src/logengine/` 后必跑，无 Clang 依赖）：
  `cmake --build build/unix-default --target logcommenter_tests && ./build/unix-default/logcommenter_tests`
- 格式与行尾门禁（CI：core job 跑行尾、ast job Linux 跑格式）：
  `python3 tools/check_eol.py`（本地查工作区；**CI 用 `--index` 查提交内容**——Windows
  runner 的 checkout（core.autocrlf）会把工作区整体转成 CRLF，查工作区必红）、
  `python3 tools/check_format.py --clang-format .toolchain/bin/clang-format`（全量
  `.clang-format` 检查，用工具链自带 clang-format 钉版本；`src/sample.cpp` 与
  `tests/e2e/` 不参与——布局被 E2E 行号断言绑定）。提交前两者都要绿；提交后可用
  `check_eol.py --index` 查暂存/提交索引。改 C++ 后先跑 clang-format -i。
- 覆盖率门禁（仅 Linux）：core job 用 gcovr 统计 `src/logengine` 行覆盖（下限 85%，
  实测 91.8%）；ast job Linux 在上面的 Configure 额外加 `--coverage` 编译/链接，跑完
  单测与全部 E2E 后由 gcovr 统计 `src/clang` 行覆盖（`Coverage gate (ast engine, gcov)`，
  下限 80%，首测行 85.5%（1366/1598）、函数 96.9%、分支 48.0%；阈值是棘轮门禁，
  改引擎代码后不要下调）。
- 重 TU 解析耗时基准（N8，本地/可选）：`python3 tools/bench_parse.py <logcommenter>
  [headers=80] [per_header=12]` 生成合成重模板工程，测 cold / PCH 暖解析 / MCP 首次
  parse / AST 缓存命中 / `--prewarm` / 预热后 inject；仅作基准，不进 CI 门禁（runner
  计时抖动）。2026-12-19 实测：cold 2178ms / PCH 暖 578ms / MCP parse 563ms / AST 命中
  34ms / `--prewarm` 1648ms / 预热后 inject 597ms。
- `--prewarm`（公开预热入口）：`--prewarm --file <src> --compile-commands <cc>` 与隐藏
  `--logc-internal-pch` 共用 `buildPchCache` 同步构建 PCH 后退出 0（不产出 edit；缺参数
  退出 2；构建失败退出 1）。后台自动 PCH 构建已降优先级：Windows 用
  `CreateProcessA(CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS)`（原 `_spawnl(_P_DETACH)`），
  POSIX fork 子进程 `nice(10)`——合成重 TU 并发首次解析 2.2s→~2.0s（无后台基线 ~1.6s）。
  改 PCH 预热/后台构建后必跑 bgroup H/H2 与 bench_parse。
- MCP 客户端接入文档：`docs/MCP_CLIENTS.md`；最小可运行示例 `examples/mcp_smoke.py`
  （Python 标准库，握手→stats→inject×2→stats）。改 MCP 协议/schema 时同步更新两者。
- 性能门禁（core-only，CI core job Linux 跑）：`tools/bench_big_cc.py <logcommenter_bench> [mb]`
  生成数百 MB 合成 MSVC 风格 compile_commands，断言冷扫/缓存往返/单条定位耗时与峰值 RSS。
  `tools/gen_big_cc.py` 的文件命名约定与 `tools/bench_index.cpp` 强耦合，改一处必须同步另一处。
- E2E 冒烟（与 CI `ast` job 的四场景一一对应，见 `.github/workflows/ci.yml`）：
  对 `src/sample.cpp` 跑 `--comment` / `--inject --var total` / `--inject --var cfg` /
  `--inject --position`（位置由 `tools/e2e_locate.py <file> <ident> decl|ref` 按 token
  定位，不写死行号），compile-commands 用 `build/unix-default/compile_commands.json`。
- 只改 `logengine`（纯逻辑）时用 `-DLOGCOMMENTER_BUILD_AST=OFF` 可跳过 LLVM。
- VSCode 插件已移除（2026-12-17，`vscode/` 目录与 `publish-npm.yml` / `publish-vsmp.yml`
  两个发布 workflow 均已删除，CI 不再有 `plugin` job）；对外接口只剩 CLI 与 `--mcp`，
  协议不变量仍是 1-based UTF-8 字节列 / 插入在 `(line,col)` 之前 / CRLF、BOM 保持。
  插件将来若要回归，重新建 `vscode/` 并复用 `--mcp` 即可，不依赖仓库内其他代码。

## 产品与技术约束（源自 docs/PRODUCT_TECH_PLAN.md，改动不得违背）

- 分层：调用方（编辑器 / 脚本，经 `applyEdit` 或 `--write` 落地）→ 短生命周期 CLI
  （起→解析→返回→退出）→ LogEngine。不 fork clangd、不与 clangd 抢内存。
  **默认不常驻**；`--mcp` 是调用方显式 opt-in 的服务模式（见下），CLI 形态与进程
  生命周期不变。VSCode 插件薄壳已于 2026-12-17 移除，见"构建与测试"一节。
- `--mcp`（MCP stdio 服务模式，省 parse+match）：JSON-RPC 2.0 按行分帧，stdout 只承载
  协议消息（日志/计时走 stderr）；四个 tool：inject/comment/strip 参数镜像 CLI，返回同一
  TextEdit JSON；stats 无参数返回会话运行统计（cacheEntries/cacheCap/usedBytes/
  budgetBytes/cacheHits/cacheMisses/evictions/parses/fallbacks/indexes，见
  EngineSessionStats）；resources/list、prompts/list 应答空清单（客户端探测不报 method not
  found），initialize 带 instructions。会话常驻 compile_commands 索引 + 探查过 TU 的
  ASTUnit 缓存（LRU，默认 8，`LOGC_AST_CACHE_MAX` 可调，0=禁用）；**内存预算
  `LOGC_AST_CACHE_MB`（默认 2048，0=不限）**：成本=解析前后 RSS 差（启发式），
  超条数/预算从 LRU 尾驱逐，至少保留当前 TU。缓存键 = 文件绝对路径 + 清洗后编译参数
  哈希 + 主文件 mtime/size，任一变化即重建（clang 无增量 Sema，与 clangd 同模型）。
  命中只重跑 matcher（setupMatchers/finalizeEdits 与 CLI 的 EngineAction 共用，输出
  字节级一致）；ASTUnit 构建失败回退 ClangTool 路径。inject 支持多目标 vars[]/
  positions[]（positions 优先）单趟产出；CLI 单 --var/--position 由 parseArgs 同步进
  集合，引擎统一按集合匹配。**索引/条目/PCH 决策/单条 db 只有一份 prepareEngine**
  （CLI 与会话共用，EnginePrep RAII 清理 tmpDb）——改取参/降级/PCH 逻辑只改这一处。
  实现 src/clang/mcp_server.{h,cpp} + ops.{h,cpp}（comment 批量/strip 与 CLI 共用）
  + logengine/json.{h,cpp}（协议 JSON，纯逻辑有单测）。
  **引擎层已拆分**（原 engine_clang.cpp 巨石）：engine_clang.cpp（公共入口
  runClangEngine + prepareEngine + 参数清洗/文本降级）、engine_match.cpp
  （Observer/matcher/finalizeEdits/ClangTool Action 与执行路径/缓存 AST 重匹配）、
  engine_pch.cpp（resource-dir/PCH 缓存/buildPchCache）、engine_session.cpp
  （EngineSession/LRU/内存预算/runSessionEngine）；跨 TU 共享声明在
  engine_internal.h（内部头，非公共 API；跨 TU 函数一律 logc 作用域，
  匿名 namespace 只包文件内私有）。
  回归：tools/e2e_mcp.py（CI ast job 三平台：协议/缓存命中省时/stats/多目标/write+strip
  闭环/降级/错误协议）。改会话路径后必跑 e2e_mcp + e2e_apply_check + e2e_bgroup。
- **版本源**：`CMakeLists.txt` 的 `project(VERSION x.y.z)` 是唯一版本源；`logcommenter
  --version` 打印 `logcommenter <version>`（main.cpp 的 LOGCOMMENTER_VERSION，由
  logcommenter 可执行 target 的编译定义传入），MCP `serverInfo.version` 同源
  （`mcp_server.cpp` 的 kServerVersion = LOGCOMMENTER_VERSION）。发版先 bump
  project(VERSION)，再打 tag；`--version` 单独使用退出 0，优先于其他动作。
- **P5 编译环境失败降级**（规划 §6.1，CLI 与会话同一语义）：`compile_commands.json`
  不可读/损坏（`prepareEngine` 的 idx.build 失败）、临时单条 db 创建/加载失败、
  clang 解析失败（`runToolOnDb` rc != 0，含参数过期/缺头文件/语法错误）都不再中断——
  `degradeToTemplate(args, edits, err, warn, reason)` 清空残留 edits、走
  `fallbackMulti` 模板日志（inject 地址形式 / comment 文本 `// `），成功时清 err、
  把 `reason + "；已降级为模板日志（未做 AST 解析）"` 写 warn（CLI stderr / MCP
  warning content 项），返回 true（CLI 退出 0）；降级自身失败（目标不存在/源码不可读）
  返回 false 并保留 `reason` 与失败原因。改降级语义后必跑 bgroup I/I2/I3 与
  e2e_mcp P10 + test_engine 的 degrade 用例。
- CLI 默认只输出 1-based JSON TextEdit、不回写文件；落地与否由调用方 applyEdit 决定。
  显式传 --write 时 CLI 才直接改写目标文件（含跨文件 friend 头文件），语义与
  applyEdit 完全一致（1-based UTF-8 字节列、插入在 (line,col) 字符之前、start<end
  为区间替换、CRLF/BOM 保持、多行文本按目标行尾风格真实换行），实现见
  src/logengine/file_apply.{h,cpp}。
- `--strip`（加观测→撤观测闭环）：纯文本按行含 `"[obs]`、`// [obs-auto]` 或
  `// [obs-friend]` 约定整行删除（含被注释的观测行、引擎自动补的 include、`--friend`
  注入的声明/定义行），无需 compile_commands，支持目录批量；实现
  `src/logengine/strip.{h,cpp}`（纯逻辑，BOM 由调用方剥离）。末行无换行时从上一行
  行尾删起不留空尾行。
  **同行尾随代码**：观测语句后还有真实代码（注入点落在同行代码之前，代码被
  带到观测行）时改为**连接删除**——删"上一行行尾→观测语句结束"（obsStmtEnd
  跟踪字面量/括号深度/注释找深度 0 的 ';'，容器 IIFE 内层 ';' 不误判），
  尾随代码拼回上一行，字节级还原仍成立；被注释掉的观测行/自动 include 行
  找不到语句结束，保持整行删除。
  自定义模板必须保留 `"[obs]` 前缀否则 strip 不识别。**strip 是文本约定：
  注释/文档行里字面提到这两个标记也会被删**——写 fixture 注释避开字面标记。
  回归：e2e_bgroup M 组（inject→strip 字节级还原 + 幂等，fixture 含行尾注释
  与同行声明）+ test_strip 连接删除/IIFE/CRLF 用例。
- 自动补头文件（skia 真实工程 P0）：观测行用 std::cout/cerr/clog/ostream 而
  主文件缺 `<iostream>` 时，EndSourceFileAction 扫描主文件 edit 文本触发
  `addHeaderInclude`（与容器 `<sstream>` 同一机制），补
  `#include <iostream> // [obs-auto]`；[obs-auto] 标记供 strip 一并移除，
  保证闭环字节级还原。自定义模板用其他库（spdlog 等）的头由用户负责。
  **插入点只取文件头 include 块**（第一条真实代码行之前的最后一条 include；
  注释/预处理行不算代码，stripLineComments 带块注释/字面量状态跟踪）——
  skia SkFontMgr_win_dw.cpp 在 EOF 还有一条 include（供内联定义），取全文件
  最后一条会把 <iostream> 排到所有代码之后，apply 后编译不过且幂等检查失败。
  回归：e2e_bgroup O 组（tests/e2e/noiostream_sample.cpp，文末带 trailing include）。
- `--template`（自定义观测日志模板）：`{var}/{expr}/{type}` 单趟替换不递归
  （`logengine/format_table::renderObsTemplate`）；不可流式时 {expr} 为地址形式；
  幂等标记 = 首个 {expr} 前的渲染前缀（换模板即换约定，旧行不再匹配属预期）；
  降级路径同样套模板（{type} 为空）。回归：N 组。
- compile_commands 用偏移索引（`.logc-idx`）seek+read 单条取参，绝不整载 1GB；
  **未显式给 `--compile-commands`（MCP 的 `compile_commands`）时，自 `--file` 所在目录
  逐级向上探测 `compile_commands.json`**（`logengine/discover.h`，纯逻辑有单测；就近
  优先，探测不到仍按缺参报错退出 2）。
  索引按 mtime+size 双检失效。readEntry 的归一化匹配走预建 norm_ 表（O(log n)）：
  逐条 normalizeCompare 线性扫描在数十万条目下每次查询上百毫秒，"秒级定位"不成立。
  **v4：相对 file 条目（gn/CMake 真实 db 常见，skia 3347 条全是）在建索引时
  预计算绝对归一键（directory 拼接 + absolutePath + normalizeCompare，"a" 字段
  随缓存持久化）**——没有它绝对路径查询落逐条 seek+read directory 的线性兜底，
  skia 实测 ~100ms/查；有它 0.2ms。
- 日志标记可自定义：CLI `--marker`（默认 pengtest）；
  comment 的 AST 匹配与文本降级共用同一标记。
- `--comment --file <目录>` 递归批量：有条目走 AST、无条目走文本降级；输出跨文件
  数组协议（每个 edit 必须带 file 分组）；跳过隐藏目录与 node_modules；单文件失败
  只警告，全部失败才退出 1。
- 类型感知观测走 AST 分类（`src/clang/type_format.*`，QualType 语义）：容器生成
  range-for IIFE 内容打印（嵌套两层上限），用到 std::ostringstream 时引擎在主文件
  补 `#include <sstream>` edit（已有则跳过，file 留空保持单文件协议）。
  `logengine/format_table` 只剩 `simplifyType`（operator<< 实查的类型规整）与
  `renderObsTemplate`（--template）；字符串启发式的类型判定已删除（无生产调用方，
  char16_t*、函数指针等会误判），勿再加回——类型判定只在 AST 侧。
- 幂等（产品要求）：`--comment` 天然跳过已注释语句；`--inject` 不得重复注入——
  单次调用内已按 canonical decl 去重；**跨调用**由 `alreadyObserved()`
  （`src/clang/engine_match.cpp`，插入点后至多两行内匹配该变量的 `[obs]` 标记）
  跳过已注入语句；回环幂等由 `tools/e2e_apply_check.py` 与 `tools/e2e_bgroup.py`
  的 E2E 覆盖（应用 edit 后重新注入不产生新 edit）。
- 对象观测优先级：有 `operator<<` 直接流式；显式 `--friend` 时用户可改类走 friend 注入
  （需用户确认，改头文件有副作用）；否则**成员级展开**——不可流式的 class/struct
  （`type_format::memberExpansionForQualType`）生成 IIFE 逐个打印 public 非静态数据成员，
  不改头文件；无 public 成员 / 超过 16 个成员 / 非 record 才回退地址打印。
  成员逐个走 `formatForQualType`（容器成员展开）；数组成员打首元素地址（char[N] 可能
  未终止，不按 C 串读）、位域直接读、取不了地址的位域与 volatile 成员跳过。回归：
  e2e_bgroup Q 组（E/F 场景随之改为"不注入 friend + 展开 public 成员"）。
- `--friend` 注入的三个健壮性约定（2026-12-17，回归 e2e_bgroup R 组）：
  1. 类在命名空间里时，friend 声明声明的是类所在命名空间的 `operator<<`，定义必须
     **包回同一命名空间**并用 `getQualifiedNameAsString()` 限定参数类型（否则 ADL
     找不到 / 参数类型不可见，编译不过）；嵌套命名空间逐层包，匿名命名空间用
     `namespace {`。
  2. friend 声明用到 `std::ostream`：类所在**头文件缺 `<ostream>` 时自动补**
     `#include <ostream> // [obs-auto]`（`addHeaderIncludeForFile`，插在头文件
     文件头 include 块；主文件已有 `<iostream>` 不够——头文件可能先于它被 include）。
  3. **局部类**（`getParentFunctionOrMethod() != nullptr`）跳过 friend：C++ 要求
     局部类的 friend 函数在类内定义，声明/定义拆开会编译不过；回退成员级展开。
  注入行（声明 + 定义 + 命名空间包裹行）一律带 `// [obs-friend]` 标记，`--strip`
  整行移除后字节级还原；friend 定义插在主文件**最后一个内容行的行尾**（col=行长+1，
  splitlines 视图没有 N+1 行），不插空行。fixture 注释里不要字面写 `// [obs-auto]`
  或 `// [obs-friend]`（strip 是文本约定，会删掉注释行）。
- 表达式级观测（position 模式）：`--position` 落在 `obj.field` / `p->field` / `arr[i]` /
  `*p` 上时观测该表达式（`engine_match.cpp` 的 `handleExpr`/`emitExpr`）。只接受可安全
  重复求值的纯左值（成员访问 / 内建下标 / 解引用，无调用、赋值、自增自减、重载运算符）；
  位置落在变量 token 上让位给变量路径；同一位置取最内层；插入点 = 所在最内层简单语句
  （表达式语句 / DeclStmt / ReturnStmt，父为 CompoundStmt）结尾 `;` 之后——节点 end 口径
  不一（Expr / ReturnStmt 不含 `;`），用 `Lexer::getRawToken`（**返回 true 表示失败**）+
  `findNextToken` 统一。声明的位置命中只看变量名 token（不含初始化器）。
  `Collector::posHits`（逐位置）：命中过目标的位置不再走整行兜底（否则已注入的
  文件重复调用会多出 `[obs] line N`，破坏幂等）；多位置时未命中任何目标的位置
  仍各自走整行兜底、同行去重（N6）。回归：e2e_bgroup P 组、e2e_mcp P4b。
- 两份规划文档（本地 md 与飞书）均已同步为 LLVM/Clang 23.1.3（预编译静态工具链，find_package 消费）。

## clang resource-dir（核心坑，曾造成连续十余次 CI 失败）

- `project()` 必须 `LANGUAGES C CXX`：macOS 的预编译工具链启用了 LibEdit，
  `LLVMConfig.cmake` 的 `FindLibEdit.cmake` 会 `check_include_file("histedit.h")`，
  而它只对已启用的语言可用——只启用 CXX 时在 macOS 上 configure 直接报错
  （`try_compile() works only for enabled languages`，Linux/Windows 不触发）。
  工程本身没有 C 源文件，启用 C 仅为通过 LLVM 的 CMake 探测。

- macOS 上引擎必须显式传 `-target`（`sanitizeCompileArgs` 的 `__APPLE__` 分支）：LLVM 23 的
  `getDefaultTargetTriple()` 会用 `std::getenv(LLVM_TARGET_TRIPLE_ENV)` 覆盖默认值，而这个
  宏未设置时是空串——macOS libc 对 `getenv("")` 的行为与 glibc 不同，默认三元组变成
  `unknown`，ClangTool 生成的 cc1 调用是 `-triple unknown`，解析直接失败（Linux/Windows
  不触发）。用 `llvm::sys::getProcessTriple()`（不走该环境变量）或按 `-arch` 推导。
  macOS 工具链还需 `LLVM_TARGETS_TO_BUILD` 含 AArch64（arm64 三元组要目标已注册）。
- macOS 上还要补 `-isysroot <xcrun --show-sdk-path>`（同在 `__APPLE__` 分支，进程内只查
  一次；原命令已有 `-isysroot`/`--sysroot` 则不补）：驱动模拟不会像 Apple clang 那样自己
  查 SDK，缺了它 libc++ 头（`<SDK>/usr/include/c++/v1`）找不到，任何 `#include <iostream>`
  都报 "file not found"。
- `-resource-dir` 必须指向**直接包含 `include/` 的版本目录**（标准布局 `lib/clang/<ver>`），
  不能只给 exe 所在目录；clang 只从 `<resource-dir>/include` 找 builtin 头（stddef.h 等），
  `-isystem` 对它们无效。
- 版本目录命名有两套：打包/预编译工具链用完整版本（`23.1.3`）；LLVM 构建树用仅 major（`23`，
  由 `get_clang_resource_dir` 决定）。`findResourceDir`（`src/clang/engine_pch.cpp`）按
  `<exeDir>/lib/clang/<ver>` → 编译期 bake 的 `LOGC_LLVM_BIN_DIR`（默认 "."）→ 逐级向上
  （最多 3 层）探测 `<p>/.toolchain` 与 `<p>`（开发布局：exe 在 `build/<preset>/` 下）→ `<exeDir>` 兜底，
  优先精确匹配 `CLANG_VERSION_STRING`，否则接受任何含 `include/stddef.h` 的版本目录。
- 预编译工具链的内置头已随 `cmake --install` 安装到 `.toolchain/lib/clang/<ver>/include`；
  CI/打包时从该目录复制版本目录到 exe 旁即可（不再依赖 `clang-resource-headers` 构建 target）。
- Windows 本机（MSVC 工具链）自带 `stddef.h`，会掩盖 resource-dir 缺失；Linux CI 才是真实检验。
  本地验证打包布局时，把头按 `package/lib/clang/<ver>/include` 放到 exe 旁再跑。

## CI / release 缓存策略（勿破坏）

- LLVM 不再在 CI 现场编译：`toolchain.yml` 预编译成 release asset（release + debug 两版），
  ci/release 经 `fetch_llvm.sh` 下载 **release** 版复用。没有 LLVM 源码构建，也就**不需要
  ccache / LLVM 源码缓存**（项目自身源码很小，编译很快）。
- `fetch_llvm.sh` 按平台+架构+构建类型选 asset（`llvm-clang-<plat>-<arch>-<ver>[-debug].zip`；
  macOS arm64 runner 用 `arm64`，其余 `x86_64`，`LOGC_LLVM_ARCH` 可覆盖），已存在则跳过；
  代理/自签证书环境用 `LOGC_DISABLE_SSL=1`（curl -k）。
  `toolchain.yml` 的 dispatch 带 `platform` 输入（all/linux/windows/macos），补单个平台时
  不必把其余平台全量重建；macOS 上没有 `nproc`，用 `sysctl -n hw.ncpu`。
- Debug 版 asset 体积较大（带 -g 符号 + 源码树，可能 >1GB/平台），只在本地需要步进调试时下载；
  CI/release 一律用 release 版，勿引入 debug 到门禁。
- **CI 的 macOS 分工**：`core` 用 `macos-26-intel`（纯逻辑、无工具链），`ast` 用
  `macos-latest`（arm64，macOS 工具链资产是 arm64）。原因：macOS arm64 runner 容量受限，
  排队超过约 15 分钟会被 GitHub 取消（`core (macos-latest)` 多次被 cancel，ast 也常排
  10 分钟）；core 换 Intel 后不跟 ast 争 arm64 池，两作业都能立即拿到 runner。
- ci.yml E2E 冒烟的位置不再写死行号：`tools/e2e_locate.py <file> <ident> decl|ref`
  按 token 定位 `line:col`（e2e_mcp P4 同用）；B 组 G 场景也已改用
  `e2e_locate.find_text` 定位（noise_sample 的 `uint32_t imageCount = 42` 声明 token、
  friend_sample 的 `Gadget g;` 行），改 fixture 布局不再使 E2E 误红（N6/E7 关闭）。
- release 打包从预编译工具链 `.toolchain/lib/clang/*/include` 复制资源头（含 tablegen 产物，完整）。

## 分发（scoop / release）

- release asset 命名：`logcommenter-{windows,linux}-x86_64.zip` 与 `logcommenter-macos-arm64.zip`
  （release.yml）；CLI 以 release 二进制为准，发新版需打 tag。
- scoop manifest：`contrib/scoop/logcommenter.json`（Windows-only，含 checkver/
  autoupdate 随 release 跟进；hash 为对应 tag 资产 SHA256，发新版后由 autoupdate 刷新）。
- MCP registry 上架文件（`server.json` / `docs/MCP_REGISTRY.md`）与 VSCode 插件发布
  workflow 已于 2026-12-17 移除，不在当前范围内。

## 调试

- `LOGCOMMENTER_DEBUG=1`：打印 resource-dir 解析结果与内置头命中，并让 clang 打印 include
  搜索路径（`-v`）。
- `LOGC_TIMING=1`：分阶段耗时打 stderr（index/lookup/pch-decide/db-setup/
  frontend+PCH/parse+match/teardown/TOTAL），诊断用不进 JSON 协议。
  skia 实测结论：耗时 88–92% 在 parse+match（clang 解析主文件 + AST 匹配），
  索引/查找/Setup 合计 <60ms；优化杠杆只在 PCH 与解析本身。
- **PCH 前置头缓存**（解析加速，8s 级重模板头 → 3s 级）：首次运行后台 detach
  自调（`--logc-internal-pch` 隐藏旗标）构建，之后命中 `<db>.logc-pch/<hash>/`
  的 `preamble.hpp.pch`；哈希 = clang 版本 + resource-dir + 编译参数原文 +
  指令层 preamble（`src/logengine/preamble.{h,cpp}`：保留全部指令/注释行、
  代码行置空保行号——指令层决定预处理状态，与全量解析等价）。**末尾的纯代码占位行
  截掉**（最后一条指令/注释之后）：否则正文里每注入一行观测，preamble 就多一个空行、
  哈希变、PCH 换键重建，编辑后的第一次重解析退回冷解析（实测 3.3s vs 命中 1.4s）。
  装载走
  `-Xclang -include-pch`（cl/gcc 驱动模式通用）。四个坑：
  1. 进程内 ToolInvocation **不走**驱动的 job 派生：/Fp、-o、-x c++-header
     全被忽略（ProgramAction 停在编译语义、输出名被派生成 obj 名）——
     PCH 输出必须用自定义 action 在 BeginSourceFileAction 里钉死
     FrontendOpts.OutputFile/ProgramAction（见 PchBuildAction）。
  2. prune 陈旧哈希目录的比较必须走 fs::path（directory_iterator 产生反斜杠，
     我们拼接的是正斜杠，字符串永不相等会把当前目录也删掉）。
  3. 后台构建诊断必须 IgnoringDiagConsumer 静默（Unix fork 子进程共享父进程
     的流）；失败经 error marker 文件沉淀防反复 spawn。PCH 装载失败自动弃
     缓存裸解析重试（头文件被改等）。删除 `.logc-pch` 即强制重建；
     `LOGC_DISABLE_PCH=1` 可整体跳过（测试隔离用，e2e 脚本的 run 均已带）。
  4. **PCH/索引缓存路径必须在 engine 入口绝对化**：`--compile-commands` 传相对
     路径时，相对 `-include-pch` 会被 cc1 按 `fdebug-compilation-dir` 二次拼接
     （db 目录 + 相对路径），PCH 永远 miss——装载失败还会静默回退裸解析，功能
     不坏、加速失效，极难发现（E2E 全带 `LOGC_DISABLE_PCH=1` 曾完全掩盖此缺陷；
     bgroup H2 场景钉住回归）。`prepareEngine`（CLI 与会话共用）/`buildPchCache`
     入口的 `fs::absolute` 统一转绝对就是为此，勿删。
- CLI stderr 协议只承载自身 error：`EngineAction::BeginSourceFileAction` 里
  `CI.getDiagnostics().setIgnoreAllWarnings(true)`（LLVM 23 的 -w 等价物，仅
  Warning 级；Error/Fatal 保留——解析失败必须能诊断），clang 对被分析源码的
  -Wdeprecated/-Wunused 等噪声不进 stderr。LLVM 23 无 setSuppressAllWarnings。
- **MCP 会话路径的 DiagnosticsEngine 两个坑**（ASTUnit 保活解析，buildUnit）：
  1. 必须挂 DiagnosticConsumer——驱动管线 createInvocation 就会发诊断，无 client
     直接断言崩溃（`getClient() && "DiagnosticClient not set!"`，0xC0000409）。
  2. consumer 必须**堆分配且交给引擎持有**（构造第 4 参 ShouldOwnClient 默认
     true）：ASTUnit 的 ConfigureDiags 会 `setClient(new FilterAndStore...)` 并
     delete 旧 owned client——传静态/栈对象会被 delete，堆损坏（0xC0000374）。
     错误判定不受影响：CaptureDiagsKind::All 把诊断存进 ASTUnit，
     hasErrorOccurred 照常工作。
  3. engine_session.cpp 引 windows.h（RSS 估算用 psapi）必须先定义 NOMINMAX——
     min/max 宏会破坏 LLVM 头（numeric_limits::max() 编译错误 C2589）。
  4. **会话的 ASTUnit 必须 `UserFilesAreVolatile=true`**：保活的 ASTUnit 会把主文件
     mmap 住，Windows 上对该文件 `write`（截断重写）直接失败（ERROR_USER_MAPPED_FILE，
     "cannot open for write"）——clang 只对 ≥16KB 的文件走 mmap，小样例测不出来。
     回归：e2e_mcp P8（垫到 >16KB 的副本，缓存命中后 write + strip 还原）。
  5. MCP 进度通知：`tools/call` 的 `params._meta.progressToken` 存在时，执行期间由
     ticker 线程发 `notifications/progress`（立即一条，之后每秒一条）；服务端单线程，
     ticker 只在 dispatchTool 期间写 stdout，join 之后才发结果。回归：e2e_mcp P9。
  6. CLI 重 TU 提示（直接 include ≥ 50 或源文件 ≥ 1 MiB 且未命中 PCH）**只在 stderr
     是终端时打印**：调用方（脚本 / 编辑器）可能把成功路径上的 stderr 当降级警告，
     故非终端不打印。
- 想单步进入 LLVM/Clang 库内部：`./build.sh debug`（或手动下载 `.toolchain-debug` 并以
  `unix-default-debug` / `windows-msvc-debug` preset 以 Debug 编译）。普通断点只在自己代码里时，release 版即可。
- debug asset 内附带完整 LLVM 源码树 `.toolchain-debug/llvm-src`（调试符号记录的是编译机
  绝对路径）。要定位到源码行，做源码映射：
  - gdb：`set substitute-path <编译机源码根> <本地 llvm-src 路径>`
  - lldb：`settings set target.source-map <编译机源码根> <本地 llvm-src 路径>`
  编译机源码根即 llvm-project 解压根：Linux 为 `/home/runner/work/<repo>/<repo>/llvm-project`，
  Windows 为 `D:\a\<repo>\<repo>\llvm-project`；本地路径为 `.toolchain-debug/llvm-src`。
- compile_commands 索引缓存 `<db>.logc-idx`（v4）按 mtime+size 双检失效：mtime 只有秒级
  精度，同秒重写 db 靠 size 变化兜住；键在 saveCache 时必须 JSON 转义——v2 未转义时
  Windows 反斜杠路径经缓存往返被 loadCache 的转义解析吞掉 `\`，第二次查找必失败
  （B-group E2E 在 Windows 从未绿过即此因）。改了 compile_commands 后行为异常仍可先删它。
- B-group E2E（`tools/e2e_bgroup.py`）三平台跑（CI ast job 不再 Linux-only）：
  clang++ 解析顺序 `LOGC_CLANGXX` > 仓库 `.toolchain/bin`（Windows 优先于 PATH）> PATH。
  **Windows 必须优先用仓库工具链**：runner PATH 预装的 LLVM 版本随镜像变（曾为 20），
  低于已装 MSVC STL 的最低要求时 `yvals_core.h` 直接 `STL1000: expected Clang 22 or newer`
  编译失败（B 组 C 场景编译校验即红）；用与引擎同版本的 `.toolchain/bin/clang++.exe` 才稳。
- B-group 字节级还原比对（O 场景 strip 还原）依赖行尾：runner 的 Windows checkout
  （core.autocrlf）把跟踪的 fixture 检出成 CRLF，`apply_edits` 必须 `newline=""`
  读写并按目标行行尾插入，写回结果的 `open(..., "w")` 同样要 `newline=""`。
  默认文本模式会把 CRLF 归一成 LF，strip 还原出 LF 与 CRLF 原件不等 →
  `strip did not restore bytes`（本机 LF 检出永远绿，只有 CI 复现）。
- e2e_mcp.py 的 stderr 由后台线程收集，服务端写 timing 标记与写响应几乎同时：
  读到响应后立刻断言 `stderr_lines` 会漏掉末尾标记（CI 偶发 `no ast-cache-hit` /
  P3 趟数多算）。断言前先 `c.wait_totals(n)`（每次引擎执行恰好一行 `[timing] TOTAL`）。
- compile_commands 路径匹配：比较必须走 `normalizeCompare`（统一斜杠 + Windows 盘符/路径段
  小写折叠，Linux 保持大小写敏感）。编辑器 / 脚本传入的路径常是小写盘符 `d:\...`，
  而条目常存大写 `D:/...`；`_fullpath`/GetFullPathName 保留盘符原始大小写、不折叠，只统一
  斜杠字符串比较仍不等 → 报 "file not found in compile_commands"。命令行传相对路径能
  命中只是走了绝对化兜底，不代表匹配层没问题。
- `--inject --position` 模式同时挂 `varDecl` 与 `declRefExpr` 两个 matcher：命中哪个就按
  哪个自身的源码范围过滤位置，再按 canonical decl 去重。顺序不可反——先去重会让
  "位置在引用处"的命中被声明命中提前占用 seen_ 而整体落空。
- **主文件收敛（P0）**：`--var`/`--position`/`--comment` 命中头文件同名声明（行号与主
  文件撞号）或宏展开合成位置（filename 空、范围跨数百行）时，(line,col) 不属于主
  文件却被当主文件行号输出——真实 monorepo 大头文件（vulkan/glm/STL）必炸。
  `handleInject`/`handleComment` 先过 `SM.getFileID(SM.getFileLoc(...)) ==
  SM.getMainFileID()` 过滤，`EndSourceFileAction` 的 inserts 循环再兜底滤一道
  （协议不变量：非 friend edit 必须在主文件内）。
- **函数指针 typedef 原型形参崩溃**：C 头文件大量 `typedef Ret (*PFN_x)(T arg)` 的
  形参不属于任何 FunctionDecl，`getParentFunctionOrMethod()` 返回 null，
  `dyn_cast<FunctionDecl>(null DeclContext*)` 直接解引用崩溃（0xC0000005）。
  必须 `dyn_cast_or_null`。回归：`tests/e2e/noise_sample.cpp`（e2e_bgroup G 组）。
- 注入插入点 = 声明语句（DeclStmt，含 `;`）之后 + **行尾收敛**
  （`skipTrailingCommentAndSpace`：跳过行尾空白/注释，插到换行符之前）——
  行尾注释/空白留在原声明行，观测行不带走它们，strip 才能字节级还原
  （行尾注释曾被带到观测行上随 strip 丢失，已修；块注释可跨行跳到 `*/` 后；
  后面是真实代码（同行另一条语句）时保持旧插入点，被带走的同行代码由
  strip 连接删除拼回，闭环仍字节级还原）。for/if/switch/while 头部声明插到复合语句体开头，
  体无大括号则放弃。TextEdit 语义：纯插入在 (line,col) 字符之前
  （1-based，col=行长+1 为行尾）。**改插入逻辑后必须跑 `tools/e2e_apply_check.py`**
  （应用 edit 后源码仍可解析 + 幂等）——CI 只 grep JSON 文本时，插入点落在 token
  中间的缺陷曾漏网（"42" 被劈成两半）。行尾注释回归：bgroup M 组 fixture
  （total 行带 `// keep-me`）与 e2e_mcp P6（sample.cpp 副本）。
- 多行 `--comment`：流式日志逐层上溯取整条 operator<< 链，语句覆盖的每一行行首
  都插 `// `；局限：跨行字符串字面量内部也会被插注释（罕见，接受）。
