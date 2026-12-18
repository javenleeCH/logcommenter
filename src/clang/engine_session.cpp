// MCP 服务会话：索引常驻 + 探查过 TU 的 ASTUnit 缓存（LRU + 内存预算）。
// 缓存键 = 文件绝对路径 + 清洗后编译参数哈希 + 主文件 mtime/size；命中只重跑
// matcher（matchAndFinalize），ASTUnit 构建失败回退 ClangTool 路径。
#include "engine_internal.h"

#include "engine_clang.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "../logengine/args.h"
#include "../logengine/compile_index.h"
#include "../logengine/text_edit.h"

#include <list>
#include <map>
#include <memory>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX  // windows.h 的 min/max 宏会破坏 LLVM 头（numeric_limits::max()）
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>  // GetProcessMemoryInfo（AST 缓存成本估算）
#else
#include <unistd.h>  // sysconf
#endif

#include "clang/AST/ASTContext.h"
#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/DiagnosticIDs.h"
#include "clang/Basic/DiagnosticOptions.h"
#include "clang/Basic/FileManager.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Driver/CreateInvocationFromArgs.h"
#include "clang/Frontend/ASTUnit.h"
#include "clang/Frontend/CompilerInvocation.h"
#include "clang/Serialization/PCHContainerOperations.h"
#include "clang/Tooling/JSONCompilationDatabase.h"
#include "llvm/Support/VirtualFileSystem.h"

using namespace clang;
using namespace clang::tooling;

namespace logc {
namespace {

// 当前进程 RSS（字节）：AST 缓存成本估算用（启发式——含分配器噪声，
// 释放后 RSS 未必回落，预算按各 TU 解析成本之和累计）。失败返回 0
// （macOS 无 /proc：预算退化为不生效，条数上限仍有效）。
size_t processRssBytes() {
#ifdef _WIN32
  PROCESS_MEMORY_COUNTERS pmc{};
  if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc))
    return static_cast<size_t>(pmc.WorkingSetSize);
  return 0;
#else
  std::ifstream f("/proc/self/statm");
  long long total = 0, resident = 0;
  if (f >> total >> resident)
    return static_cast<size_t>(resident) *
           static_cast<size_t>(sysconf(_SC_PAGESIZE));
  return 0;
#endif
}

}  // namespace

// ---------------- MCP 服务会话：索引常驻 + AST 缓存（LRU） ----------------
// 只持有探查过的 TU 的 AST（ASTUnit 保活 CompilerInstance 全套），不持
// 未探查文件、不做后台任务。缓存键 = 文件绝对路径 + 清洗后编译参数哈希 +
// 主文件 mtime/size；任一变化即重建。clang 无增量 Sema：文件改后必须重
// parse（clangd 同模型），缓存命中只省"未改文件反复查"的解析。
struct EngineSession {
  std::map<std::string, CompileIndex> indexes;  // key: db 绝对路径
  struct CachedAst {
    std::string fileKey;
    std::string argsKey;
    long long mtime = 0;  // last_write_time epoch count
    long long size = -1;
    IntrusiveRefCntPtr<DiagnosticsEngine> diags;  // 生命周期须长于 unit
    std::unique_ptr<ASTUnit> unit;
    size_t costBytes = 0;  // 解析前后 RSS 差（启发式成本）
  };
  std::list<CachedAst> lru;  // front = 最近使用
  size_t cap = 8;            // LOGC_AST_CACHE_MAX 可覆盖（0 = 禁用 AST 缓存）
  // 内存预算（LOGC_AST_CACHE_MB，0 = 不限）：重模板 TU 单个可达数百 MB，
  // 只限条数不限内存会在大工程上失控。超预算从 LRU 尾驱逐，至少保留当前
  // 一个（刚解析的 TU 不能立刻丢）。
  size_t budgetBytes = 2048ull * 1024 * 1024;
  size_t usedBytes = 0;
  // 运行统计（engineSessionStats / MCP stats 工具）
  size_t cacheHits = 0;
  size_t cacheMisses = 0;
  size_t evictions = 0;
  size_t parses = 0;
  size_t fallbacks = 0;
};

EngineSession *createEngineSession() {
  auto *s = new EngineSession();
  if (const char *e = std::getenv("LOGC_AST_CACHE_MAX")) {
    long v = std::strtol(e, nullptr, 10);
    if (v >= 0) s->cap = static_cast<size_t>(v);
  }
  if (const char *e = std::getenv("LOGC_AST_CACHE_MB")) {
    long v = std::strtol(e, nullptr, 10);
    if (v >= 0) s->budgetBytes = static_cast<size_t>(v) * 1024 * 1024;
  }
  return s;
}
void destroyEngineSession(EngineSession *s) { delete s; }

EngineSessionStats engineSessionStats(const EngineSession *s) {
  EngineSessionStats st;
  if (!s) return st;
  st.cacheEntries = s->lru.size();
  st.cacheCap = s->cap;
  st.usedBytes = s->usedBytes;
  st.budgetBytes = s->budgetBytes;
  st.cacheHits = s->cacheHits;
  st.cacheMisses = s->cacheMisses;
  st.evictions = s->evictions;
  st.parses = s->parses;
  st.fallbacks = s->fallbacks;
  st.indexes = s->indexes.size();
  return st;
}

bool runSessionEngine(EngineSession &S, const CliArgs &args,
                      const std::string &compileJson,
                      const std::string &exePath, std::vector<TextEdit> *edits,
                      std::string *err, std::string *warn) {
  namespace fs = std::filesystem;
  if (args.file.empty()) {
    if (err) *err = "missing --file";
    return false;
  }
  PhaseTimer tm;
  g_timer = &tm;
  // 常驻索引 + 条目 + PCH 决策 + 单条 db：与 CLI 同一 prepareEngine。
  std::string dbKey = fs::absolute(compileJson).generic_string();
  EnginePrep prep;
  if (!prepareEngine(S.indexes[dbKey], args, compileJson, exePath, &prep, err,
                     warn)) {
    g_timer = nullptr;
    return false;
  }
  if (!prep.found) {
    ++S.fallbacks;
    bool ok = fallbackMulti(args, edits, err);
    tm.total();
    g_timer = nullptr;
    return ok;
  }
  std::vector<std::string> sources = {args.file};
  // 编译参数：单条 db → getCompileCommands → sanitize（复现 ClangTool 管线）。
  std::vector<CompileCommand> cmds = prep.db->getCompileCommands(args.file);
  // 缓存键
  std::string fileKey = fs::absolute(args.file).generic_string();
  std::error_code ec;
  auto ftime = fs::last_write_time(args.file, ec);
  long long mtime = ec ? 0 : ftime.time_since_epoch().count();
  long long fsize =
      ec ? -1 : static_cast<long long>(fs::file_size(args.file, ec));
  std::string argsKey;
  std::vector<std::string> argVec;
  if (!cmds.empty()) {
    argVec = sanitizeCompileArgs(cmds[0].CommandLine, args.file, prep.rd, "");
    std::string raw;
    for (const auto &a : argVec) {
      raw += a;
      raw += '\x1f';
    }
    if (prep.usePch) raw += prep.pcp.pch;
    char hk[32];
    std::snprintf(hk, sizeof hk, "%016zx", std::hash<std::string>{}(raw));
    argsKey = hk;
  }
  // LRU 查找（命中移到表头；键不符即作废）
  EngineSession::CachedAst *hit = nullptr;
  if (!argsKey.empty()) {
    for (auto it = S.lru.begin(); it != S.lru.end(); ++it) {
      if (it->fileKey != fileKey) continue;
      if (it->argsKey == argsKey && it->mtime == mtime && it->size == fsize) {
        S.lru.splice(S.lru.begin(), S.lru, it);
        hit = &S.lru.front();
      } else {
        S.usedBytes -= it->costBytes;
        S.lru.erase(it);
        ++S.evictions;
      }
      break;
    }
  }
  if (hit) {
    ++S.cacheHits;
    matchAndFinalize(hit->unit->getASTContext(), hit->unit->getSourceManager(),
                     args, edits, err);
    tm.mark("ast-cache-hit");
    tm.total();
    g_timer = nullptr;
    return true;
  }
  ++S.cacheMisses;
  // 未命中：ASTUnit 保活解析（createInvocation 与 ClangTool 同一驱动管线）。
  auto buildUnit = [&](bool withPch,
                       IntrusiveRefCntPtr<DiagnosticsEngine> *diagsOut)
      -> std::unique_ptr<ASTUnit> {
    std::vector<std::string> av = argVec;
    if (withPch) {
      av.push_back("-Xclang");
      av.push_back("-include-pch");
      av.push_back("-Xclang");
      av.push_back(prep.pcp.pch);
    }
    if (std::getenv("LOGCOMMENTER_DEBUG")) av.push_back("-v");
    std::vector<const char *> ptrs;
    for (const auto &a : av) ptrs.push_back(a.c_str());
    auto diagOpts = std::make_shared<DiagnosticOptions>();
    // 必须挂 DiagnosticConsumer：驱动管线（createInvocation）就会发诊断，
    // 无 client 直接断言崩溃（getClient() && "DiagnosticClient not set!"）。
    // consumer 必须堆分配且交给引擎持有（ShouldOwnClient 默认 true）：
    // ASTUnit 的 ConfigureDiags 会 setClient(new FilterAndStore...) 并
    // delete 旧 owned client——给静态对象会堆损坏（0xC0000374）。
    // 错误经 CaptureDiagsKind::All 存进 ASTUnit，hasErrorOccurred 判定不受影响。
    IntrusiveRefCntPtr<DiagnosticsEngine> diags(
        new DiagnosticsEngine(llvm::makeIntrusiveRefCnt<DiagnosticIDs>(),
                              *diagOpts, new IgnoringDiagConsumer));
    diags->setIgnoreAllWarnings(true);
    CreateInvocationOptions opts;
    opts.Diags = diags;
    std::unique_ptr<CompilerInvocation> inv = createInvocation(ptrs, opts);
    if (!inv) return nullptr;
    inv->getFrontendOpts().ProgramAction = frontend::ParseSyntaxOnly;
    inv->getFrontendOpts().OutputFile.clear();
    IntrusiveRefCntPtr<FileManager> fm = llvm::makeIntrusiveRefCnt<FileManager>(
        inv->getFileSystemOpts(), llvm::vfs::getRealFileSystem());
    auto pchOps = std::make_shared<PCHContainerOperations>();
    auto unit = ASTUnit::LoadFromCompilerInvocation(
        std::shared_ptr<CompilerInvocation>(std::move(inv)), pchOps, diagOpts,
        diags, fm, /*OnlyLocalDecls=*/false, CaptureDiagsKind::All,
        /*PrecompilePreambleAfterNParses=*/0, TU_Complete,
        /*CacheCodeCompletionResults=*/false,
        /*IncludeBriefCommentsInCodeCompletion=*/false,
        // 用户文件视为易变（不 mmap）：会话保活 ASTUnit，mmap 会让 Windows 上
        // 对该文件执行 --write（截断重写）失败（ERROR_USER_MAPPED_FILE）——
        // 文件 ≥16KB 才会走 mmap，小样例测不出来。CLI 路径不受影响（进程退出
        // 后才落盘），只有会话 + write 的组合会踩到。
        /*UserFilesAreVolatile=*/true);
    if (unit && unit->getDiagnostics().hasErrorOccurred()) unit.reset();
    *diagsOut = diags;
    return unit;
  };
  bool pchDropped = false;
  IntrusiveRefCntPtr<DiagnosticsEngine> diags;
  std::unique_ptr<ASTUnit> unit;
  size_t rss0 = processRssBytes();
  if (!argVec.empty()) {
    unit = buildUnit(prep.usePch, &diags);
    if (!unit && prep.usePch) {
      // PCH 与当前状态不符：弃缓存裸解析重试（与 CLI 一致）。
      fs::remove_all(prep.pcp.dir, ec);
      pchDropped = true;
      unit = buildUnit(false, &diags);
    }
  }
  if (unit) {
    ++S.parses;
    // 成本 = 解析前后 RSS 差（启发式）；超条数/内存预算从 LRU 尾驱逐，
    // 至少保留当前一个（刚解析的 TU 不能立刻丢）。
    size_t rss1 = processRssBytes();
    size_t cost = rss1 > rss0 ? rss1 - rss0 : 0;
    EngineSession::CachedAst *cached = nullptr;
    if (S.cap > 0) {
      S.lru.push_front(EngineSession::CachedAst{fileKey, argsKey, mtime, fsize,
                                                diags, std::move(unit), cost});
      S.usedBytes += cost;
      while (S.lru.size() > S.cap ||
             (S.budgetBytes > 0 && S.usedBytes > S.budgetBytes &&
              S.lru.size() > 1)) {
        S.usedBytes -= S.lru.back().costBytes;
        S.lru.pop_back();
        ++S.evictions;
      }
      cached = &S.lru.front();
    }
    ASTUnit &u = cached ? *cached->unit : *unit;
    matchAndFinalize(u.getASTContext(), u.getSourceManager(), args, edits, err);
    tm.mark("parse+match");
    tm.total();
    g_timer = nullptr;
    return true;
  }
  // ASTUnit 构建失败（解析错误/invocation 失败）：回退 ClangTool 路径，
  // 诊断行为与 CLI 完全一致（含 PCH 不符重试）。
  const bool toolPch = prep.usePch && !pchDropped;
  int rc = runToolOnDb(*prep.db, sources, args, prep.rd, prep.pcp, toolPch,
                       edits, err);
  if (rc != 0 && toolPch) {
    if (edits) edits->clear();
    if (err) err->clear();
    fs::remove_all(prep.pcp.dir, ec);
    rc = runToolOnDb(*prep.db, sources, args, prep.rd, prep.pcp, false, edits,
                     err);
  }
  tm.mark("teardown");
  tm.total();
  g_timer = nullptr;
  if (rc != 0) {
    // 与 CLI 同一降级语义：解析失败（参数过期/缺头文件等）不中断操作，
    // 降级模板日志并把原因作为 warning 带回调用方。
    ++S.fallbacks;
    std::string reason = "clang parse failed";
    if (err && !err->empty()) reason += ": " + *err;
    else reason += " with code " + std::to_string(rc);
    return degradeToTemplate(args, edits, err, warn, reason);
  }
  return true;
}

}  // namespace logc
