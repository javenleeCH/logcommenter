// logcommenter CLI：参数解析 → 索引取编译参数 → Clang 引擎 → 输出 TextEdit JSON。
// --mcp：stdio JSON-RPC 服务模式（索引常驻 + AST 缓存），CLI 形态保留不变。
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "clang/engine_clang.h"
#include "clang/mcp_server.h"
#include "clang/ops.h"
#include "logengine/args.h"
#include "logengine/discover.h"
#include "logengine/file_apply.h"
#include "logengine/text_edit.h"

using namespace logc;

static void usage(const char *prog) {
  std::printf(
      "logcommenter - C++ 日志注入 / 注释工具\n"
      "\n"
      "用法:\n"
      "  %s --inject --file <path> --var <name> [--position line:col]\n"
      "      [--compile-commands <compile_commands.json>] [--friend]\n"
      "  %s --comment --file <path|dir> [--compile-commands <compile_commands.json>]\n"
      "      [--marker <str>]\n"
      "  %s --strip --file <path|dir>\n"
      "  %s --mcp\n"
      "\n"
      "选项:\n"
      "  --inject / --comment     动作：注入观测日志 / 注释标记日志\n"
      "  --strip                  动作：整行移除观测日志（按 \"[obs] 标记约定，\n"
      "                            纯文本、无需 compile_commands；支持目录）\n"
      "  --mcp                    stdio JSON-RPC 服务模式（MCP）：inject/comment/\n"
      "                            strip 三个 tool，索引常驻 + 探查过的 TU AST\n"
      "                            缓存（LRU），多目标单趟解析；CLI 用法不变\n"
      "  --file PATH              待处理源文件；--comment/--strip 时可为目录\n"
      "  --marker STR             注释：日志标记字符串（默认 pengtest）\n"
      "  --template STR           注入：观测日志模板，{var}/{expr}/{type} 占位符\n"
      "                            （默认内置 std::cout 形式；应保留 \"[obs] 前缀）\n"
      "  --var NAME               注入：要观测的变量名\n"
      "  --position LINE:COL      注入：光标位置（1-based，可选）\n"
      "  --friend                 注入：对象不可 << 且类型为用户可改的非模板类时，在\n"
      "                            类内注入 friend operator<< 声明（改类所在头文件，\n"
      "                            需用户显式确认），非 inline 定义追加到当前主文件\n"
      "                            末尾，逐个打印私有成员\n"
      "  --write                  把产出的 edit 直接改写到目标文件（含跨文件\n"
      "                            friend 头文件）；stdout 仍输出 JSON 便于\n"
      "                            校验，写失败时退出码 1\n"
      "  --compile-commands PATH  compile_commands.json 路径（省略则自 --file\n"
      "                            所在目录逐级向上探测）\n"
      "  --prewarm                同步预热 PCH 前置头缓存（<compile_commands>.logc-pch）\n"
      "                            后退出；之后首次 --inject/--comment 即命中 PCH\n"
      "  --version                打印版本后退出\n"
      "  --help                   帮助\n",
      prog, prog, prog, prog);
}

// OpsResult → 进程流：stderrMsg 到 stderr，json 到 stdout，code 为退出码。
static int emitOps(const OpsResult &r) {
  if (!r.stderrMsg.empty()) std::fputs(r.stderrMsg.c_str(), stderr);
  if (!r.json.empty()) std::fputs(r.json.c_str(), stdout);
  return r.code;
}

int main(int argc, const char **argv) {
  CliArgs a = parseArgs(argc, argv);
  // 与 MCP serverInfo 同源（CMake project(VERSION) → LOGCOMMENTER_VERSION）。
  // 放在最前：--version 单独使用即打印版本退出 0，不要求同时给动作/文件。
  if (a.version) {
    std::printf("logcommenter %s\n", LOGCOMMENTER_VERSION);
    return 0;
  }
  // MCP 服务模式：stdio JSON-RPC 循环（索引常驻 + AST 缓存）。
  if (a.mcp) return runMcpServer(argv[0]);
  // PCH 预热：公开 --prewarm 与隐藏的 --logc-internal-pch（后台 detach 自调）
  // 共用同一同步构建路径；成功后退出 0，不产出 edit；之后 --inject/--comment
  // 命中 PCH（重 TU 首次实际解析即可走暖路径）。构建失败退出 1。
  if (a.internalPch || a.prewarm) {
    if (a.file.empty() || a.compileJson.empty()) {
      std::fprintf(stderr,
                   "error: --prewarm needs --file and --compile-commands\n");
      return 2;
    }
    std::string perr;
    if (!buildPchCache(a, a.compileJson, argv[0], &perr)) {
      std::fprintf(stderr, "error: pch build: %s\n", perr.c_str());
      return 1;
    }
    return 0;
  }
  if (a.help) {
    usage(argv[0]);
    return 0;
  }
  if (!a.error.empty()) {
    std::fprintf(stderr, "error: %s\n", a.error.c_str());
    usage(argv[0]);
    return 2;
  }
  if (a.action == Action::kNone) {
    std::fprintf(stderr, "error: need --inject / --comment / --strip\n");
    usage(argv[0]);
    return 2;
  }
  if (a.file.empty()) {
    std::fprintf(stderr, "error: need --file\n");
    usage(argv[0]);
    return 2;
  }
  // --inject 必须有目标：--var 或 --position（否则引擎匹配不到任何东西，
  // 静默输出空 edits 会让调用方误以为已注入）。
  if (a.action == Action::kInject && a.vars.empty() && a.positions.empty()) {
    std::fprintf(stderr, "error: --inject needs --var or --position\n");
    usage(argv[0]);
    return 2;
  }
  // --strip：纯文本移除观测行，无需 compile_commands；文件/目录均可
  if (a.action == Action::kStrip) return emitOps(runStripOps(a));
  // 未显式给 --compile-commands：自 --file 所在目录逐级向上探测
  if (a.compileJson.empty()) a.compileJson = discoverCompileCommands(a.file);
  if (a.compileJson.empty()) {
    std::fprintf(stderr,
                 "error: need --compile-commands <path> (none found from %s "
                 "upward)\n",
                 a.file.c_str());
    usage(argv[0]);
    return 2;
  }
  // --comment：文件/目录统一走 ops（目录批量、单文件 AST/降级）。
  if (a.action == Action::kComment)
    return emitOps(runCommentOps(a, argv[0], nullptr));
  // --inject 不支持目录（观测点必须单文件定位）
  {
    std::error_code fec;
    if (std::filesystem::is_directory(a.file, fec)) {
      std::fprintf(stderr,
                   "error: --inject requires a file, got directory: %s\n",
                   a.file.c_str());
      return 2;
    }
  }

  std::vector<TextEdit> edits;
  std::string err, warn;
  if (!runClangEngine(a, a.compileJson, argv[0], &edits, &err, &warn)) {
    std::fprintf(stderr, "error: %s\n", err.c_str());
    return 1;
  }
  // 降级提示（规划 §6.1：编译参数缺失时仍产出模板日志，但不静默）
  if (!warn.empty()) std::fprintf(stderr, "warning: %s\n", warn.c_str());
  // --write：直接把 edits 改写到目标文件（含跨文件 friend 头文件）。
  // stdout 仍输出 JSON（协议不变量：调用方可校验/回放）；写失败退出码 1。
  if (a.write) {
    WriteResult wr = applyEditsToFiles(a.file, edits);
    if (!wr.ok) {
      std::fprintf(stderr, "error: --write: %s\n", wr.error.c_str());
      return 1;
    }
  }
  std::fputs(editsToJson(a.file, edits).c_str(), stdout);
  return 0;
}
