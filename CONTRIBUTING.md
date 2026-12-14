# 贡献指南

感谢参与 logcommenter。本项目以 MIT 协议开源（见 [LICENSE](LICENSE)），
你提交的改动即按该协议授权。

## 环境与构建

依赖预编译的 LLVM/Clang 23.1.3 静态工具链（`tools/fetch_llvm.sh` 下载到 `.toolchain/`），
不需要从源码编译 LLVM。

```bash
# Linux / macOS
./build.sh                 # Release；./build.sh debug 为 Debug
# Windows（需 vcvarsall / msvc-dev-cmd 环境，含 Git bash）
build.bat
```

只改纯逻辑层 `src/logengine/` 时可以跳过 LLVM：
`cmake --preset unix-default -DLOGCOMMENTER_BUILD_AST=OFF`。

## 提交前必跑

| 检查 | 命令 |
|---|---|
| 纯逻辑单测 | `cmake --build <build_dir> --target logcommenter_tests && <build_dir>/logcommenter_tests` |
| 行尾门禁 | `python3 tools/check_eol.py` |
| 格式门禁 | `python3 tools/check_format.py --clang-format .toolchain/bin/clang-format`（改过 C/C++ 时） |
| 落盘校验 | `python3 tools/e2e_apply_check.py <exe> src/sample.cpp <build_dir>/compile_commands.json` |
| B 组系统测试 | `python3 tools/e2e_bgroup.py <exe>` |
| MCP 模式 | `python3 tools/e2e_mcp.py <exe> src/sample.cpp <build_dir>/compile_commands.json` |
| 插件单测 | `cd vscode && npm install && npm test` |

改了插入逻辑、strip、file_apply 任何一处，`e2e_apply_check` 与 B 组必须绿——
"应用 edit 后源码仍可解析 + 字节级还原 + 幂等"是产品的核心承诺。

## 代码约定

- 源文件一律 LF 行尾（`.editorconfig`）；C/C++ 格式以 `.clang-format` 为准，
  用工具链自带的 clang-format（版本钉死，避免不同版本结果漂移）。
  `src/sample.cpp` 与 `tests/e2e/` 是手写样例，不参与格式门禁（布局被 E2E 断言绑定）。
- 分层：`src/logengine/` 零 Clang 依赖、可独立单测；`src/clang/` 是 AST 适配层。
  索引/条目/PCH 决策/单条 db 只有一份 `prepareEngine`（CLI 与 MCP 会话共用），
  改取参、降级、PCH 逻辑只改那一处。
- 协议不变量不要动：1-based UTF-8 字节列、插入在 `(line,col)` 之前、CRLF/BOM 保持、
  非 friend edit 必须在主文件内。
- E2E 不要写死样例行号：用 `tools/e2e_locate.py <file> <ident> decl|ref` 按 token 定位。

## 提交信息

用 Conventional Commits 风格：`fix(engine): …` / `feat(mcp): …` / `test(e2e): …` / `docs: …`，
首行说清"改了什么、为什么"，正文写清动机与回归方式。

## 哪里找上下文

- [README.md](README.md)：产品定位、协议、架构、实测数字。
- [AGENTS.md](AGENTS.md)：构建/测试命令、关键机制与历史踩坑（改之前先读"产品与技术约束"）。
- [docs/PRODUCT_TECH_PLAN.md](docs/PRODUCT_TECH_PLAN.md)：产品技术规划。
- [docs/PLAN_GAP_ANALYSIS.md](docs/PLAN_GAP_ANALYSIS.md)：规划与现状的差距复核（含仍开放项）。
