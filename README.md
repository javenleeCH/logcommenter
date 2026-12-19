# logcommenter
中文 | [English](README.en.md)

基于 **Clang / LibTooling** 的 C++ 源码日志工具：既能**一键注释**带标记（`pengtest`）的日志语句，也能对**选中变量注入类型感知的观测日志**。CLI 输出 **1-based JSON TextEdit**，可被编辑器 / 脚本直接应用（`applyEdit`），也可 `--write` 落盘。

![CI](https://github.com/javenleeCH/logcommenter/workflows/CI/badge.svg)
[![Release](https://img.shields.io/github/v/release/javenleeCH/logcommenter)](https://github.com/javenleeCH/logcommenter/releases)

## 它解决什么问题

开发时经常临时加日志，上线前要批量清掉；排查时又想在某个变量/某一行就地加观测日志、看完再撤。logcommenter 把这两件事做成可逆的、语义感知的源码改写：

1. **`--comment`**：把源码中带标记（默认 `pengtest`，`--marker` 自定义）的日志语句（函数调用 + `cout/cerr/clog` 流）自动注释掉——是注释不是删除，可逆。`--file` 传目录时递归批量处理。
2. **`--inject`**：对选中变量注入一行观测日志，自动生成类型感知的打印表达式；`--template` 可自定义日志形式（spdlog/printf/cerr 等，`{var}/{expr}/{type}` 占位符）。
3. **`--strip`**：按 `"[obs]` 标记约定**整行移除**注入的观测日志（含被注释掉的观测行；`--friend` 注入的声明/定义行带 `// [obs-friend]` 标记，同样整行移除），纯文本、无需 compile_commands，支持目录批量——与 `--inject` 构成"加观测 → 撤观测"闭环，strip 后字节级还原。观测行带走的同行代码（注入点落在同行后续语句之前）会被**连接删除**拼回原行，行尾注释/空白留在原声明行——闭环对真实代码形态（行尾注释、同行多语句）同样成立。

关键设计：**CLI 默认只做纯分析、输出 JSON TextEdit，不回写文件**。要不要落地由调用方（编辑器 / 脚本）用 `applyEdit` 决定——分析工具与编辑器解耦。显式传 `--write` 时 CLI 才直接改写目标文件（含跨文件 friend 头文件），语义与 applyEdit 一致。

## 最新 CLI

```
用法:
  logcommenter --inject --file <path> --var <name> [--position line:col]
      [--compile-commands <compile_commands.json>] [--friend]
  logcommenter --inject --file <path> --position <line:col>
      [--compile-commands <compile_commands.json>] [--friend]
  logcommenter --comment --file <path|dir> [--compile-commands <compile_commands.json>]
      [--marker <str>]
  logcommenter --strip --file <path|dir>
  logcommenter --mcp
  logcommenter --prewarm --file <path> --compile-commands <compile_commands.json>
  logcommenter --version

选项:
  --inject / --comment        动作：注入观测日志 / 注释标记日志
  --strip                     动作：整行移除观测日志（按 "[obs] 标记约定，
                              纯文本、无需 compile_commands；支持目录）
  --mcp                       stdio JSON-RPC 服务模式（MCP）：inject/comment/
                              strip/stats 四个 tool，索引常驻 + 探查过的 TU AST
                              缓存（LRU），多目标单趟解析；CLI 用法不变
  --file PATH                 待处理源文件；--comment/--strip 时可为目录（递归批量，
                              无 compile_commands 条目的文件走文本降级）
  --marker STR                注释：日志标记字符串（默认 pengtest）
  --template STR              注入：观测日志模板，{var}/{expr}/{type} 占位符
                              （默认内置 std::cout 形式；应保留 "[obs] 前缀）
  --var NAME                  注入：要观测的变量名
  --position LINE:COL         注入：光标位置（1-based，可选，命中声明处或引用处）
  --friend                    注入：对象不可 << 且类型为用户可改的非模板类时，
                              在类内注入 friend operator<< 声明，并把非 inline
                              定义追加到当前主文件末尾（逐个打印私有成员；
                              需用户显式确认，会改类所在头文件）。命名空间里的类
                              会把定义包回同一命名空间；头文件缺 <ostream> 时自动
                              补 include；局部类跳过；注入行带 // [obs-friend]
                              标记，--strip 可整行撤销
  --write                     把产出的 edit 直接改写到目标文件（含跨文件
                              friend 头文件）；stdout 仍输出 JSON 便于
                              校验，写失败时退出码 1
  --compile-commands PATH     compile_commands.json 路径（省略则自 --file 目录向上探测）
  --prewarm                   同步预热 PCH 前置头缓存（<compile_commands>.logc-pch）
                              后退出 0；之后首次 --inject/--comment 即命中 PCH（不产出
                              edit；缺 --file/--compile-commands 退出 2）。适合 CI /
                              编辑器启动 / 重模板工程首次交互前调用
  --version                   打印版本后退出（版本来自 CMake project(VERSION)，
                              MCP serverInfo 同源）
  --help                      帮助
```

`--compile-commands` 可省略：自 `--file` 所在目录逐级向上探测 `compile_commands.json`（就近优先；探测不到则报错退出）。

**容错降级（规划 §6.1）**：`compile_commands.json` 不可读/损坏、clang 解析失败（参数过期、缺头文件、语法错误等）**不再中断操作**——降级为模板日志（`--inject` 输出地址形式 `[obs] var (ptr)=...`；`--comment` 按文本给标记行加 `// `），stderr（MCP 为 warning 内容项）给出原因与"已降级"提示，退出码 0。降级自身失败（目标不存在、源码不可读）仍报错。兼容期变化：此前这些情况退出 1。

`--inject` 用 **`--var`（按名字）** 或 **`--position`（按光标位置）** 二选一定位。输出示例：

```json
{ "file": "src/sample.cpp",
  "edits": [ { "range": { "start": {"line":10,"col":101}, "end": {"line":10,"col":101} },
               "text": "\n  std::cout << \"[obs] total=\" << total << std::endl;" } ] }
```

TextEdit 语义：`start == end` 为纯插入，文本插到 `(line,col)` 字符**之前**（1-based，`col=行长+1` 即行尾）；`start < end` 为区间替换（`--strip` 的整行删除即 `text` 为空的区间替换）。注入点为声明语句（含 `;`）之后并做**行尾收敛**——行尾注释/空白留在原声明行（上例 col 101 即该行行尾），观测行不带走它们，`--strip` 后字节级还原；应用后即是合法 C++。

### 观测能力

- **基本类型**（`int/float/double/bool/char*/std::string/指针` 等）：直接 `<<` 打印值。类型判定走 AST（`QualType`），不是字符串猜测：函数指针打印目标地址而非 bool、`char16_t` 按码元打印、scoped enum 按底层类型 cast。
- **STL 容器**（`vector/deque/list/set/map/unordered_*` 等）：生成内容打印表达式（range-for 拼接 `[a, b, c]`，map 打印 `key: value`），嵌套容器展开两层；首次注入自动补 `#include <sstream>`。
- **对象 / 复杂类型**（不可直接 `<<`）：优先做**成员级展开**——生成 IIFE 逐个打印 public 数据成员（`{a: 1, b: [2, 3]}`；容器成员展开为内容打印，数组打首元素地址，位域直接读），不改头文件、不注入 friend；无 public 成员或成员超过 16 个时兜底打印地址 `(const void*)&var` + 类型名，保证有观测输出。显式传 `--friend` 时仍在类内注入 friend 声明并打印全部成员（含私有）；命名空间里的类会把定义包回同一命名空间、头文件缺 `<ostream>` 时自动补 include、局部类跳过 friend 回退成员展开，注入行带 `// [obs-friend]` 标记可由 `--strip` 撤销。
- **`--position` 命中声明处或引用处**：光标落在变量名 token 上即可，不必输入名字——编辑器右键"加观测日志"的核心场景。
- **表达式级观测**（`--position` 落在 `obj.field` / `p->field` / `arr[i]` / `*p` 上）：在表达式所在的最内层简单语句之后插入观测行，打印表达式源码文本（类型感知与上面一致，容器成员同样生成内容打印）。只观测可安全重复求值的纯左值（无调用、赋值、自增自减、重载运算符）；位置落在变量 token 上仍走变量路径（解析到声明处）；同一位置多个候选取最内层；不做 friend 注入，不可流式时地址兜底。
- **插入位置与幂等**：观测语句插在声明语句（含 `;`）之后并做行尾收敛——行尾注释/空白留在原声明行（`--strip` 字节级还原）；`for/if/switch` 头部声明的观测插到循环/分支体开头；同一变量重复注入自动跳过，不叠加。
- **范围**：支持函数局部变量（声明后插入）与函数形参（函数体开头插入）；全局变量/类静态成员仅在 `--position` 命中引用处时支持（插到引用所在函数体开头），纯 `--var` 无法定位全局观测点；对象不可 `<<` 且为用户可改的非模板类时，`--friend` 在类内注入 friend 声明、非 inline 定义追加到当前主文件末尾，逐个打印私有成员（可流式成员直接取值，其余打印 `类型@地址`，不可流式位域跳过）。

## 架构

```
src/
├── logengine/              # 纯逻辑层，零 Clang 依赖，本机可编译单测
│   ├── format_table.*      # QualType → 观测表达式（流式 / 地址兜底）
│   ├── text_edit.*         # 1-based TextEdit 结构 + JSON 序列化
│   ├── json.*              # 最小 JSON 解析/序列化（MCP 协议承载，零依赖）
│   ├── compile_index.*     # 偏移索引 + 持久化缓存（.logc-idx）
│   └── args.*              # CLI 参数解析（--var / --position / --mcp）
├── clang/
│   ├── engine_clang.*      # 公共入口：runClangEngine 分派 + prepareEngine 共用准备 + 参数清洗/降级
│   ├── engine_match.cpp    # AST 匹配与 edit 产出：Observer/matcher/finalizeEdits/ClangTool 路径
│   ├── engine_pch.cpp      # PCH 前置头缓存 + resource-dir 探测 + buildPchCache
│   ├── engine_session.cpp  # MCP 会话：索引常驻 + ASTUnit LRU 缓存（内存预算）
│   ├── engine_internal.h   # 引擎层内部共享声明（非公共 API）
│   ├── ops.*               # 文件/目录级操作（comment 批量 / strip），CLI 与 MCP 共用
│   ├── mcp_server.*        # MCP stdio 服务（JSON-RPC 2.0，inject/comment/strip/stats 四个 tool）
│   └── type_format.*       # AST 类型分类 → 观测表达式（容器内容打印）
├── main.cpp                # CLI 入口（--mcp 转服务模式）
└── sample.cpp              # E2E 样例（含 pengtest 日志 + 对象/基本类型变量）
```

### 1GB compile_commands 秒级定位

大型 monorepo 的 `compile_commands.json` 可达 1GB。logcommenter **不整载**它：

- 构建时**单次流式扫描**（分块读取，内存与文件大小解耦），生成 `file → (offset, length)` 索引，持久化为 `.logc-idx`；
- 查询时按索引 `seek + read` **单条**编译参数，归一化路径匹配走预建查找表（O(log n)，不逐条线性归一）；
- `.logc-idx` 带 mtime+size 双检失效：`compile_commands.json` 未变则跳过重扫。

**性能门禁**（CI core job，`tools/bench_big_cc.py`）：合成 300MB / 50 万条 MSVC 风格条目，断言冷扫、缓存往返、单条定位耗时与峰值 RSS 上限。实测（Windows 本机，v0.6.0 紧凑索引）：100MB/17 万条 build 0.44s、save 0.20s、load 0.23s、单条定位 0.043ms、峰值 RSS **54MB**；300MB/50 万条 build 1.31s、save 0.58s、load 0.70s、单条定位 0.043ms、峰值 RSS **156MB**（优化前 437MB，-64%）。

### 重模板头 PCH 加速

vulkan/glm/STL 这类重模板头让单文件解析动辄 8s+。logcommenter 用 **PCH 前置头缓存**
把重复解析降到 3s 内：

- 首次运行：正常解析，同时**后台静默构建** PCH（不打断当前操作）；
- 之后运行：命中 `<compile_commands.json>.logc-pch/<hash>/` 缓存（哈希覆盖 clang
  版本、编译参数、指令层 preamble——任一变化自动重建）；
- PCH 失配（依赖头被改等）自动弃缓存裸解析，结果不受影响；删 `.logc-pch` 强制重建。

实测（Vulkan 教程工程，vulkan.hpp + glm + glfw 共 5.5 万行模板头）：冷 8.3s → 暖 2.7s。

**`--prewarm` 预热**：重模板 TU 的首次冷解析仍以秒计且会与后台 PCH 构建争用 CPU。
`logcommenter --prewarm --file <src> --compile-commands <cc>` 同步构建 PCH 后退出 0（无 edit
输出），之后首次 `--inject`/`--comment` 直接走暖路径；后台自动 PCH 构建也降到低优先级
（Windows `BELOW_NORMAL_PRIORITY_CLASS` / POSIX `nice(10)`），减少与前景冷解析的争用
（合成重 TU 并发首次解析 2.2s → ~2.0s，无后台基线 ~1.6s；`--prewarm` 1.65s 后 inject 0.60s）。
`--mcp` 会话首次调用同样受益于预热；会话内后续调用直接命中 AST 缓存（0.034s）。

### MCP 服务模式（`--mcp`）：AST 常驻，省掉重复 parse+match

分阶段计时（`LOGC_TIMING=1`）显示 **88–92% 耗时在 clang 解析主文件 + AST 匹配**，
索引/查找/setup 合计 <60ms。PCH 只能加速"解析"，而同一文件反复观测（agent 循环、
交互式排查）每次仍要重 parse。`--mcp` 把工具做成 **stdio JSON-RPC（MCP）服务**：
进程常驻、探查过的 TU 的 AST 保活在内存里，后续调用**只重跑 matcher**，parse 直接跳过。

- **协议**：MCP stdio 传输（JSON-RPC 2.0，按行分帧），`initialize` / `tools/list` /
  `tools/call` / `ping`；stdout 只承载协议消息，日志/计时走 stderr。四个 tool：
  `inject` / `comment` / `strip` / `stats`，前三个参数镜像 CLI（`file`、`compile_commands`、`marker`、
  `template`、`friend`、`write`…；`compile_commands` 可省略，同 CLI 自动探测），
  返回同一种 1-based TextEdit JSON。`tools/call` 带 `params._meta.progressToken` 时，
  执行期间立即发一条、之后每秒发一条 `notifications/progress`（重 TU 冷解析可达
  数秒）；未给 token 则一条都不发。`stats` 无参数，返回会话运行统计：AST 缓存条数 /
  上限 / 估算成本 / 内存预算、命中 / 未命中、驱逐、成功 parse、降级次数、常驻索引数
  （用于重模板工程调优 `LOGC_AST_CACHE_MB` / 排查缓存未命中）。
- **降级**：会话中 `compile_commands` 不可读 / 损坏、解析失败时同样降级为模板日志
  （`warning: ...已降级...` + TextEdit JSON），不返回 `isError`。
- **多目标单趟**：`inject` 支持 `vars: ["a","b",…]` 与 `positions: ["10:8",…]`
  （positions 优先），一次引擎执行产出全部 edit——CLI 形态每个变量要起一次进程。
- **AST 缓存（LRU）**：键 = 文件绝对路径 + 清洗后编译参数哈希 + 主文件 mtime/size，
  任一变化即重建（clang 无增量 Sema，文件改后必须重 parse，与 clangd 同模型）；
  容量默认 8 个 TU，`LOGC_AST_CACHE_MAX` 可调（0 = 禁用）；**内存预算
  `LOGC_AST_CACHE_MB`（默认 2048，0 = 不限）**——成本按解析前后 RSS 差估算，
  超预算从 LRU 尾驱逐，重模板大工程不会内存失控。索引同样常驻
  （mtime+size 双检失效）。只持有探查过的文件，不做后台任务。
- **实测**（sample.cpp，Windows 本机）：冷调用 0.92s → 缓存命中 **0.026s**（~35×）；
  重模板 TU 上收益随 parse 耗时线性放大（8s 级 TU 命中后只剩 matcher 的毫秒级）。
  可复现的重 TU 基准 `tools/bench_parse.py`（80 个合成模板头 / 960 个模板类）：冷解析
  1.77–2.18s（随机器负载）→ PCH 暖解析 0.56–0.58s → MCP AST 缓存命中 **0.034s**；
  `--prewarm` 1.65s 后首次 inject 0.60s。
- **CLI 形态不变**：不传 `--mcp` 仍是短生命周期进程（起→解析→返回→退出），
  服务模式是调用方显式 opt-in；ASTUnit 构建失败自动回退与 CLI 完全一致的
  ClangTool 路径。回归：`tools/e2e_mcp.py`（CI ast job 三平台）。

接入示例（MCP 客户端配置）：

```json
{ "mcpServers": { "logcommenter": {
    "command": "logcommenter", "args": ["--mcp"] } } }
```

更完整的客户端/编辑器接入说明见 [docs/MCP_CLIENTS.md](docs/MCP_CLIENTS.md)（配置、工具参数、
进度通知、`stats` 调优、`--prewarm` 工作流），最小可运行客户端示例见
[examples/mcp_smoke.py](examples/mcp_smoke.py)。

## 构建

依赖 **LLVM/Clang 23.1.3**。预编译的静态 LLVM/Clang 工具链作为 release asset 提供（见 `toolchain.yml`），`tools/fetch_llvm.sh` 下载后用现代 CMake `find_package` 消费，**不再每次从源码编译 LLVM**。最简单的方式是直接跑构建脚本；也可手动按 preset 配置。

```bash
# Linux/macOS：一键脚本（自动 fetch 预编译 LLVM + build + test）
./build.sh            # Release（默认）
./build.sh debug      # Debug：下载带 -g 的 Debug LLVM，可单步进入 LLVM/Clang 库内部

# Windows：build.bat（windows-msvc，需在 vcvarsall/msvc-dev-cmd 环境，含 Git bash）
build.bat             # Release
build.bat debug       # Debug

# 手动步骤（以 Linux、release 为例）：
bash tools/fetch_llvm.sh                 # 下载并解压到 .toolchain
cmake --preset unix-default \
  -DLLVM_DIR="$PWD/.toolchain/lib/cmake/llvm" \
  -DClang_DIR="$PWD/.toolchain/lib/cmake/clang"
cmake --build build/unix-default --target logcommenter -j$(nproc)

# 手动下载 Debug 版 LLVM（到 .toolchain-debug，含 -g 符号 + LLVM 源码树）
bash tools/fetch_llvm.sh "" "" debug
# 或 LOGC_LLVM_BUILD_TYPE=debug bash tools/fetch_llvm.sh
# debug asset 内含 LLVM 源码树（.toolchain-debug/llvm-src），供调试器源码映射：
#   gdb :  set substitute-path <编译机源码根> /path/to/.toolchain-debug/llvm-src
#   lldb: settings set target.source-map <编译机源码根> /path/to/.toolchain-debug/llvm-src

# 本机已安装 LLVM 时，直接 export LLVM_DIR/Clang_DIR 即可，无需下载
# 纯逻辑 core（无 Clang 依赖，快，必绿）：跳过 LLVM，只构建单测
cmake --preset unix-default -DLOGCOMMENTER_BUILD_AST=OFF
cmake --build build/unix-default --target logcommenter_tests -j$(nproc)
./build/unix-default/logcommenter_tests

# 代理 / 自签证书环境下拉不动 release asset 时，让 fetch 脚本跳过 TLS 校验：
LOGC_DISABLE_SSL=1 bash tools/fetch_llvm.sh
```

构建选项：

| 选项 | 说明 |
|---|---|
| `LOGCOMMENTER_BUILD_AST` | ON=构建 AST 引擎+CLI（需 LLVM/Clang）；OFF=仅纯逻辑 core |
| `LLVM_DIR` / `Clang_DIR` | 指向预编译/本机 LLVM 的 CMake config（`lib/cmake/llvm`、`lib/cmake/clang`） |
| `LOGC_DISABLE_SSL`（环境变量） | =1 时 fetch 脚本下载 asset 跳过 TLS 校验（代理/自签证书环境） |
| `LOGC_LLVM_BUILD_TYPE`（环境变量） | `debug` 时 fetch 脚本下载 Debug 版 LLVM 到 `.toolchain-debug`（带 -g 符号 + 源码树） |

> 预编译工具链由 `toolchain.yml` 手动构建（`build_type` 选 `release`/`debug`，各构建一次），
> 上传到 `toolchain-llvm-<ver>` release asset，CI / release 只消费 **release** 版（门禁稳定）；
> **debug** 版仅供本地步进调试 LLVM 内部，不会被门禁使用。

## 测试 / CI

- **单测**（`logcommenter_tests`）：106 cases / 3717 checks，覆盖类型规整与 --template 渲染、TextEdit、偏移索引、CLI 参数（--marker/--strip/--template/--mcp/--version）、compile_commands 自动探测、edit 落盘（file_apply，含区间删除与重叠拒绝）、strip（含同行尾随代码连接删除/IIFE 深度跟踪/CRLF）、inject→strip 往返（500 个随机样本的字节级还原属性测试）、PCH 指令层 preamble 与 MCP 协议 JSON（解析/序列化/\u 代理对/畸形拒绝）。另有引擎层单测（`logcommenter_engine_tests`，25 cases / 123 checks：编译参数清洗 / PCH 路径键 / resource-dir 探测 / 单条 db / 文本降级 / 降级语义 / strip ops）。
- **GitHub Actions**（`.github/workflows/ci.yml`）：
  - `core` job：纯逻辑，零 Clang 依赖，三平台（Ubuntu/Windows/macOS）快、必绿；Linux 额外跑**性能门禁**（`tools/bench_big_cc.py`：300MB 合成 compile_commands 的流式扫描/缓存/定位耗时与峰值 RSS 断言）与**覆盖率门禁**（gcovr，`src/logengine` 行覆盖 ≥ 85，实测 91.8%）；
  - `ast` job：下载预编译 LLVM 静态工具链（release）+ `find_package` 构建 + E2E smoke——覆盖 `--version`、comment / inject(var) / inject(position) / 注释/注入各自的多行与幂等语义，并包含"应用 TextEdit 后源码仍可解析 + 重复注入幂等"的落盘校验（`tools/e2e_apply_check.py`）；三平台跑 B 组系统测试（`tools/e2e_bgroup.py`：operator<< 实查 / friend / 容器内容打印 / 成员级展开 / 表达式级观测 / 自定义标记 / 目录批量 / strip 字节级还原闭环 / 自定义模板 / 无 iostream 自动补 include / PCH 等价性 / 降级（条目缺失、db 不可读、解析失败））；三平台跑 MCP 模式 E2E（`tools/e2e_mcp.py`：协议握手 / AST 缓存命中省时 / stats 统计 / 多目标单趟 / write+strip 闭环 / 大文件缓存 AST 落盘 / 进度通知 / 会话降级 / 错误协议）；Linux 额外跑 **`src/clang` 覆盖率门禁**（gcovr，同一构建以 `--coverage` 插桩，跑完全部单测与 E2E 后统计行覆盖：**行 85.5%（1366/1598）、函数 96.9%**，门禁 ≥ 80）。
- **工具链构建**（`.github/workflows/toolchain.yml`，手动触发，`build_type` 可选 release/debug）：把静态 LLVM/Clang 构建安装并打包，上传到 `toolchain-llvm-<ver>` release asset。

## 真实工程验证（skia-python / Skia）

在 skia-python 自带的 Skia（**3347 条 clang-cl compile_commands，10.3MB**）与 pybind11 绑定层（45 条 MSVC cl.exe 条目）上跑 inject → 幂等 → strip 全闭环（Windows 本机实测）：

| 指标 | 实测 |
|---|---|
| 冷启动（建索引 + 裸解析 GPU 重头文件 TU `GrPipeline.cpp`） | 1.9s（首次磁盘冷读 3.6s） |
| 热索引 + PCH 命中 | 0.76s |
| 索引文件 `.logc-idx` | 304KB（源 db 的 2.9%） |
| 单条定位（相对路径 db，绝对路径查询） | 0.2ms |
| 单文件 inject（Skia core/gpu TU，无 PCH 命中） | 1.3–1.8s |
| 绑定层 pybind11 TU 冷解析（cl.exe 驱动） | 7.7s |
| 目录级 strip（4 文件批量） | 31ms |

分阶段耗时（`LOGC_TIMING=1`，GrPipeline.cpp）：**88–92% 在 clang 解析主文件 + AST 匹配**（裸解析 1715ms / PCH 命中 675ms）；索引构建 46ms、缓存加载 11ms、单条定位 0.2ms、其余 setup/teardown 合计 <100ms。优化杠杆只在 PCH 与解析本身。

- 目标覆盖 `int` / `SkPixmap` 对象（地址兜底）/ `vector<const char*>` / `vector<int>`（容器内容打印 IIFE + 自动补 `<sstream>`）；全部 strip 后**字节级还原**、重复注入 **0 新 edit**。
- 扩大样本（20 个 TU 均匀抽样，覆盖 ports/gpu/core/effects/sksl/场景图/sample apps）：**18 个可注入目标全部通过 inject → 幂等 → strip 字节级还原**；单文件 inject 0.6–2.3s（中位 1.15s，无 PCH 命中）。其余 2 个的候选变量是类成员而非函数局部变量，引擎正确返回 0 edit。
- 真实工程暴露并已修复三个 P0：
  1. 观测行用 `std::cout` 但 Skia TU 不 include `<iostream>` → apply 后编译不过。现引擎自动补 `#include <iostream> // [obs-auto]`（与 `<sstream>` 同机制），strip 连自动 include 一并移除。回归：E2E O 组。
  2. gn 生成的 db 全相对路径，绝对路径查询落逐条 seek+read 的线性兜底（~100ms/查）。现建索引时预计算绝对归一键（索引 v4，`"a"` 字段持久化），定位 0.2ms。回归：`index_read_relative_file_via_directory` 单测。
  3. 自动补的 include 原取"全文件最后一条 `#include` 之后"，而 `SkFontMgr_win_dw.cpp` 在 EOF 还有一条 include（供内联定义）→ `<iostream>` 被排到所有代码之后，apply 后编译不过、幂等检查随之失败。现只取**文件头 include 块**（第一条真实代码行之前）的最后一条 include。回归：O 组 fixture 文末带 trailing include。

## Release

发布流程见 `.github/workflows/release.yml`：**Linux x64 / Windows x64 / macOS arm64** 下载预编译 LLVM（release）静态工具链、构建 logcommenter，产出带平台前缀的 zip 并附加到 release tag。`--inject --position` 等最新能力以 release 二进制为准。

> macOS（arm64）由 `toolchain.yml` 的 `platform=macos` 预编译工具链 asset 支撑（`llvm-clang-macos-arm64-<ver>.zip`），`ast` job 与 release 均已覆盖；Intel Mac 需另建 x86_64 工具链。

### 分发渠道

- **GitHub Releases**：Linux x64 / Windows x64 / macOS arm64 的 zip 资产（含 CLI 与 clang 资源头），解压后直接运行 `logcommenter`。
- **scoop**（Windows）：manifest 见 `contrib/scoop/logcommenter.json`（含 autoupdate，随 release 自动跟进）。安装：`scoop install https://raw.githubusercontent.com/javenleeCH/logcommenter/main/contrib/scoop/logcommenter.json`。

> VSCode 插件与 MCP registry 上架文件已于 2026-12-17 移除，当前只维护 CLI 与 `--mcp` 服务模式。

## 演进方向

- **私有成员观测**：`--friend` 已实现：类内注入 `friend operator<<` 声明，非 inline 定义追加到当前主文件末尾，逐个打印私有成员（可流式成员直接取值，其余打印 `类型@地址`）。命名空间里的类会把定义包回同一命名空间并用限定类型名；头文件缺 `<ostream>` 时自动补 include；局部类（C++ 不允许把局部类的 friend 定义拆到类外）跳过 friend、回退成员级展开。注入的声明/定义行带 `// [obs-friend]` 标记，`--strip` 可整行撤销并字节级还原。局限：定义只写在当前主文件，其他 TU 只见到类内声明；跨 TU 使用该 `operator<<` 需把当前 TU 一起链接，否则缺定义。
- **容器/成员级语义观测**：已实现 STL 容器内容打印与自定义类型的成员级展开（AST 类型分类，`src/clang/type_format.*`；展开只取 public 成员，私有成员需 `--friend`）；friend 注入的成员打印同样走 AST 分类。剩余方向：容器元素的 `operator<<` 实查（当前元素只做 AST 分类）、成员展开的递归（嵌套自定义类型当前打地址）。
