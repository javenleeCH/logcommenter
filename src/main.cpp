// logcommenter CLI：参数解析 → 索引取编译参数 → Clang 引擎 → 输出 TextEdit JSON。
#include <cstdio>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "clang/engine_clang.h"
#include "logengine/args.h"
#include "logengine/file_apply.h"
#include "logengine/strip.h"
#include "logengine/text_edit.h"

using namespace logc;

static void usage(const char *prog) {
  std::printf(
      "logcommenter - C++ 日志注入 / 注释工具\n"
      "\n"
      "用法:\n"
      "  %s --inject --file <path> --var <name> [--position line:col]\n"
      "      --compile-commands <compile_commands.json> [--friend]\n"
      "  %s --comment --file <path|dir> --compile-commands <compile_commands.json>\n"
      "      [--marker <str>]\n"
      "  %s --strip --file <path|dir>\n"
      "\n"
      "选项:\n"
      "  --inject / --comment     动作：注入观测日志 / 注释标记日志\n"
      "  --strip                  动作：整行移除观测日志（按 \"[obs] 标记约定，\n"
      "                            纯文本、无需 compile_commands；支持目录）\n"
      "  --file PATH              待处理源文件；--comment/--strip 时可为目录\n"
      "  --marker STR             注释：日志标记字符串（默认 pengtest）\n"
      "  --template STR           注入：观测日志模板，{var}/{expr}/{type} 占位符\n"
      "                            （默认内置 std::cout 形式；应保留 \"[obs] 前缀）\n"
      "  --var NAME               注入：要观测的变量名\n"
      "  --position LINE:COL      注入：光标位置（1-based，可选）\n"
      "  --friend                 注入：对象不可 << 且类型为用户可改类时，注入\n"
      "                            inline friend operator<<（改类所在头文件，\n"
      "                            需用户显式确认），观测输出改为流式\n"
      "  --write                  把产出的 edit 直接改写到目标文件（含跨文件\n"
      "                            friend 头文件）；stdout 仍输出 JSON 便于\n"
      "                            校验，写失败时退出码 1\n"
      "  --compile-commands PATH  compile_commands.json 路径\n"
      "  --help                   帮助\n",
      prog, prog, prog);
}

// ---- --comment 目录批量 ----
// --file 为目录时递归枚举 C/C++ 源/头文件逐个处理：有 compile_commands
// 条目的走 AST（多行流式链完整注释），无条目的走文本降级（templateFallback，
// 头文件通常如此）。输出跨文件数组协议；单文件失败只警告不中断，全部失败
// 才退出 1。跳过隐藏目录与 node_modules。
static bool isCommentableFile(const std::filesystem::path &p) {
  static const char *kExts[] = {".c",   ".cc",  ".cpp", ".cxx", ".C",
                                ".h",   ".hh",  ".hpp", ".hxx", ".inl"};
  const std::string e = p.extension().string();
  for (const char *x : kExts)
    if (e == x) return true;
  return false;
}

// 递归枚举目录内 C/C++ 源/头文件（跳过隐藏目录与 node_modules），排序保证
// 输出确定性。--comment 批量与 --strip 共用。
static std::vector<std::filesystem::path> collectSourceFiles(
    const std::string &dir) {
  namespace fs = std::filesystem;
  std::vector<fs::path> files;
  std::error_code ec;
  fs::recursive_directory_iterator it(dir, ec), end;
  for (; !ec && it != end; it.increment(ec)) {
    const std::string name = it->path().filename().string();
    if (it->is_directory(ec)) {
      if (!name.empty() && (name[0] == '.' || name == "node_modules"))
        it.disable_recursion_pending();
      continue;
    }
    if (isCommentableFile(it->path())) files.push_back(it->path());
  }
  std::sort(files.begin(), files.end());
  return files;
}

static int runCommentBatch(const CliArgs &a, const char *exePath) {
  const std::vector<std::filesystem::path> files = collectSourceFiles(a.file);
  std::vector<TextEdit> all;
  int failed = 0;
  for (const std::filesystem::path &f : files) {
    CliArgs per = a;
    per.file = f.string();
    std::vector<TextEdit> edits;
    std::string err, warn;
    if (!runClangEngine(per, a.compileJson, exePath, &edits, &err, &warn)) {
      std::fprintf(stderr, "warning: skip %s: %s\n", per.file.c_str(),
                   err.c_str());
      ++failed;
      continue;
    }
    if (!warn.empty()) std::fprintf(stderr, "warning: %s\n", warn.c_str());
    for (TextEdit &e : edits) {
      if (e.file.empty()) e.file = per.file;  // 批量输出必须带文件分组
      all.push_back(e);
    }
  }
  if (!files.empty() && failed == static_cast<int>(files.size())) {
    std::fprintf(stderr, "error: all %d files failed\n", failed);
    return 1;
  }
  if (a.write) {
    WriteResult wr = applyEditsToFiles(a.file, all);
    if (!wr.ok) {
      std::fprintf(stderr, "error: --write: %s\n", wr.error.c_str());
      return 1;
    }
  }
  if (all.empty()) {
    std::fputs("[]\n", stdout);
    return 0;
  }
  std::fputs(editsToJson(a.file, all).c_str(), stdout);
  return 0;
}

// ---- --strip：整行移除观测日志（纯文本，无需 compile_commands/AST）----
// 按 "[obs] 标记约定识别观测行（logengine/strip），支持文件/目录；
// 单文件保持单对象协议，目录输出跨文件数组。friend 声明/定义不受影响。
static int runStrip(const CliArgs &a) {
  namespace fs = std::filesystem;
  std::error_code ec;
  const bool batch = fs::is_directory(a.file, ec);
  const std::vector<fs::path> files =
      batch ? collectSourceFiles(a.file) : std::vector<fs::path>{a.file};
  std::vector<TextEdit> all;
  int failed = 0;
  for (const fs::path &f : files) {
    std::ifstream in(f, std::ios::binary);
    if (!in) {
      std::fprintf(stderr, "warning: skip %s: cannot read\n",
                   f.string().c_str());
      ++failed;
      continue;
    }
    std::string data((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
    // BOM 与 templateFallback/file_apply 一致：坐标从 BOM 之后起算
    if (data.size() >= 3 && (unsigned char)data[0] == 0xEF &&
        (unsigned char)data[1] == 0xBB && (unsigned char)data[2] == 0xBF)
      data = data.substr(3);
    for (TextEdit &e : stripObsEdits(data)) {
      if (batch) e.file = f.string();
      all.push_back(e);
    }
  }
  if (!files.empty() && failed == static_cast<int>(files.size())) {
    std::fprintf(stderr, "error: all %d files failed\n", failed);
    return 1;
  }
  if (a.write) {
    WriteResult wr = applyEditsToFiles(a.file, all);
    if (!wr.ok) {
      std::fprintf(stderr, "error: --write: %s\n", wr.error.c_str());
      return 1;
    }
  }
  if (batch && all.empty()) {
    std::fputs("[]\n", stdout);
    return 0;
  }
  std::fputs(editsToJson(a.file, all).c_str(), stdout);
  return 0;
}

int main(int argc, const char **argv) {
  CliArgs a = parseArgs(argc, argv);
  // 内部路径：PCH 缓存构建（由引擎后台 detach 自调用）
  if (a.internalPch) {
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
  // --strip：纯文本移除观测行，无需 compile_commands；文件/目录均可
  if (a.action == Action::kStrip) return runStrip(a);
  if (a.compileJson.empty()) {
    std::fprintf(stderr, "error: need --compile-commands <path>\n");
    usage(argv[0]);
    return 2;
  }
  // --comment + 目录 → 批量；--inject 不支持目录（观测点必须单文件定位）
  {
    std::error_code fec;
    if (std::filesystem::is_directory(a.file, fec)) {
      if (a.action == Action::kComment) return runCommentBatch(a, argv[0]);
      std::fprintf(stderr, "error: --inject requires a file, got directory: %s\n",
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
