#pragma once
// 引擎层内部共享声明（非公共 API；公共 API 见 engine_clang.h）。
// 拆分后的四个 TU（engine_clang / engine_match / engine_pch / engine_session）
// 都经此头互操作；跨 TU 函数一律 logc 作用域（匿名 namespace 只包文件内私有）。
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "../logengine/args.h"
#include "../logengine/compile_index.h"
#include "../logengine/text_edit.h"
#include "clang/Tooling/CompilationDatabase.h"
#include "clang/Tooling/Tooling.h"
#include "llvm/ADT/StringRef.h"

namespace clang {
class ASTContext;
class SourceManager;
}  // namespace clang

namespace logc {

// LOGC_TIMING=1：分阶段耗时打到 stderr（诊断用，不进 JSON 协议）。
// mark 输出"上一标记到此刻"的耗时；total 输出全程。
struct PhaseTimer {
  bool on = std::getenv("LOGC_TIMING") != nullptr;
  std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
  std::chrono::steady_clock::time_point last = t0;
  void mark(const char *name) {
    if (!on) return;
    auto now = std::chrono::steady_clock::now();
    std::fprintf(stderr, "[timing] %-16s %8.1f ms\n", name,
                 std::chrono::duration<double, std::milli>(now - last).count());
    last = now;
  }
  void total() {
    if (!on) return;
    auto now = std::chrono::steady_clock::now();
    std::fprintf(stderr, "[timing] %-16s %8.1f ms\n", "TOTAL",
                 std::chrono::duration<double, std::milli>(now - t0).count());
  }
};
extern PhaseTimer *g_timer;

struct PchPaths {
  std::string dir;          // <compileJson>.logc-pch/<hash>
  std::string header;       // dir/preamble.hpp
  std::string pch;          // dir/preamble.hpp.pch
  std::string errorMarker;  // dir/error
};

std::string readAllBytes(const std::string &path);
std::string writeSingleEntryDb(const std::string &entryJson);
// 探测 base 下的 resource-dir：<base>/lib/clang/<ver>（含 include/stddef.h；
// 精确匹配 CLANG_VERSION_STRING 优先，否则任意版本目录）。未命中返回空串。
std::string probeResourceDirUnder(const std::filesystem::path &base);
std::string findResourceDir(const std::string &exePath, std::string *err);
clang::tooling::CommandLineArguments sanitizeCompileArgs(
    const clang::tooling::CommandLineArguments &args, llvm::StringRef filename,
    const std::string &rd, const std::string &replaceSourceWith);
PchPaths pchPathsFor(const std::string &compileJson, const std::string &entry,
                     const std::string &rd, const std::string &preamble);
bool pchBuildInFlight(const PchPaths &p);
void spawnDetachedPchBuild(const std::string &exePath, const CliArgs &args,
                           const std::string &compileJson);

// ClangTool 执行路径（engine_match.cpp）：CLI 主路径；会话在 ASTUnit 失败时兜底。
int runToolOnDb(clang::tooling::CompilationDatabase &db,
                const std::vector<std::string> &sources, const CliArgs &args,
                const std::string &rd, const PchPaths &pcp, bool withPch,
                std::vector<TextEdit> *edits, std::string *err);
// 在（缓存的或新建的）AST 上跑 matcher 产出 TextEdit（engine_match.cpp）。
void matchAndFinalize(clang::ASTContext &Ctx, clang::SourceManager &SM,
                      const CliArgs &args, std::vector<TextEdit> *edits,
                      std::string *err);

// 多目标文本降级（engine_clang.cpp）。
bool fallbackMulti(const CliArgs &args, std::vector<TextEdit> *edits,
                   std::string *err);

// 编译环境失败 → 文本模板降级（engine_clang.cpp；规划 §6.1 不中断操作）：
// 清空 edits，走 fallbackMulti；成功则清 err、把 reason + 降级提示写入 warn
// 并返回 true；降级自身失败返回 false（err = 原因）。db 不可读/损坏、
// 解析失败都经这里，CLI 与会话共用同一降级语义。
bool degradeToTemplate(const CliArgs &args, std::vector<TextEdit> *edits,
                       std::string *err, std::string *warn,
                       const std::string &reason);

// ---- CLI / 会话共用准备：索引 → 条目 → PCH 决策 → 单条 db ----
// idx 由调用方持有（CLI 局部 / 会话常驻），失效与重建逻辑只此一份。
// 失败返回 false（err 承载）；prep->found=false 表示条目缺失，调用方走
// fallbackMulti（warn 已置）。tmpDb 由 EnginePrep 析构清理（RAII）。
struct EnginePrep {
  bool found = false;
  std::string rd;  // resource-dir
  PchPaths pcp;
  bool usePch = false;
  std::string tmpDb;
  // "重 TU" 启发式（仅 CLI 终端提示用）：直接 include 数 / 源文件字节数。
  int directIncludes = 0;
  std::size_t fileBytes = 0;
  bool heavy = false;
  std::unique_ptr<clang::tooling::CompilationDatabase> db;
  ~EnginePrep() {
    if (!tmpDb.empty()) std::remove(tmpDb.c_str());
  }
};

bool prepareEngine(CompileIndex &idx, const CliArgs &args,
                   const std::string &compileJson, const std::string &exePath,
                   EnginePrep *prep, std::string *err, std::string *warn);

// MCP 会话（engine_session.cpp）：EngineSession 定义在该 TU 内。
struct EngineSession;
bool runSessionEngine(EngineSession &S, const CliArgs &args,
                      const std::string &compileJson,
                      const std::string &exePath, std::vector<TextEdit> *edits,
                      std::string *err, std::string *warn);

}  // namespace logc
