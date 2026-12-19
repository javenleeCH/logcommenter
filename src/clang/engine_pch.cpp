// PCH 前置头缓存与 resource-dir 探测：哈希键/构建中标记/失败标记/陈旧清理、
// 后台 detach 自调构建、同步构建入口 buildPchCache（--logc-internal-pch）。
#include "engine_internal.h"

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

#ifdef _WIN32
#include <process.h>  // _getpid
#ifndef NOMINMAX
#define NOMINMAX  // windows.h 的 min/max 宏会破坏 LLVM 头
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>  // CreateProcessA（低优先级后台 PCH 构建）
#else
#include <unistd.h>  // getpid / fork / nice
#endif

#include "../logengine/preamble.h"
#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/Version.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/FrontendActions.h"
#include "clang/Tooling/JSONCompilationDatabase.h"
#include "clang/Tooling/Tooling.h"

using namespace clang;
using namespace clang::tooling;

namespace logc {

// PCH 构建动作：动作启动时直接钉死输出路径与程序动作。进程内
// ToolInvocation 构建的 invocation 不走驱动的 job 派生（/Fp、-o、
// -x c++-header 都被忽略，ProgramAction 停留在编译目标语义、输出被派生为
// obj 名），必须在 FrontendOpts 上覆盖；对 cl/gcc 驱动模式通用。
class PchBuildAction : public GeneratePCHAction {
 public:
  explicit PchBuildAction(std::string out) : out_(std::move(out)) {}
  bool BeginSourceFileAction(CompilerInstance &CI) override {
    CI.getFrontendOpts().OutputFile = out_;
    CI.getFrontendOpts().ProgramAction = frontend::GeneratePCH;
    return GeneratePCHAction::BeginSourceFileAction(CI);
  }

 private:
  std::string out_;
};

struct PchBuildFactory : FrontendActionFactory {
  explicit PchBuildFactory(std::string out) : out_(std::move(out)) {}
  std::unique_ptr<FrontendAction> create() override {
    return std::make_unique<PchBuildAction>(out_);
  }
  std::string out_;
};

std::string probeResourceDirUnder(const std::filesystem::path &base) {
  namespace fs = std::filesystem;
  fs::path root = base / "lib" / "clang";
  std::error_code ec;
  if (!fs::is_directory(root, ec)) return "";
  fs::path exact = root / CLANG_VERSION_STRING;
  if (fs::exists(exact / "include" / "stddef.h", ec)) return exact.string();
  for (auto it = fs::directory_iterator(root, ec);
       !ec && it != fs::directory_iterator(); it.increment(ec))
    if (it->is_directory(ec) &&
        fs::exists(it->path() / "include" / "stddef.h", ec))
      return it->path().string();
  return "";
}

std::string findResourceDir(const std::string &exePath, std::string *err) {
  namespace fs = std::filesystem;
  fs::path p(exePath);
  fs::path dir = p.has_parent_path() ? p.parent_path() : fs::path(".");
  // CI/相对启动时 argv[0] 可能是相对路径（如 ./build/logcommenter），必须转成绝对，
  // 否则 clang 对相对 -resource-dir 的解析会随工作目录漂移而找不到内置头。
  std::error_code ec;
  fs::path absDir = fs::absolute(dir, ec);
  if (ec || !fs::exists(absDir, ec)) {
    if (err) *err = "exe dir not found: " + absDir.string();
    return "";
  }
  std::string rd = probeResourceDirUnder(absDir);
  if (rd.empty()) rd = probeResourceDirUnder(fs::path(LOGC_LLVM_BIN_DIR));
  if (rd.empty()) {
    // 开发布局：exe 在 <repo>/build/<preset>/，工具链资源头在
    // <repo>/.toolchain/lib/clang/<major>。逐级向上（最多 3 层）探测
    // .toolchain 与裸前缀（后者覆盖 exe 装在 <repo>/build/bin/ 的变体）。
    fs::path cur = absDir;
    for (int i = 0; i < 3 && rd.empty(); ++i) {
      cur = cur.parent_path();
      if (cur.empty()) break;
      rd = probeResourceDirUnder(cur / ".toolchain");
      if (rd.empty()) rd = probeResourceDirUnder(cur);
    }
  }
  if (rd.empty()) rd = absDir.string();
  return rd;
}

// ---------------- PCH 前置头缓存 ----------------
// 目标：单文件 8s 级解析（vulkan/glm 等重模板头）降到秒级。缓存键 =
// clang 版本 + resource-dir + 编译参数（条目原文）+ 指令层 preamble 文本，
// 任一变化即换目录重建；布局 <compileJson>.logc-pch/<hash16>/：
//   preamble.hpp     指令层 preamble（行号与源文件一致）
//   preamble.hpp.pch 预编译头（tmp<pid> 构建后 rename 落位，原子）
//   error            构建失败/无收益标记（同键不再重试）

PchPaths pchPathsFor(const std::string &compileJson, const std::string &entry,
                     const std::string &rd, const std::string &preamble) {
  std::string key;
  key.reserve(256);
  key += CLANG_VERSION_STRING;
  key += '\x1f';
  key += rd;
  key += '\x1f';
  key += entry;
  key += '\x1f';
  key += preamble;
  char hash[32];
  std::snprintf(hash, sizeof hash, "%016zx", std::hash<std::string>{}(key));
  PchPaths p;
  p.dir = compileJson + ".logc-pch/" + hash;
  p.header = p.dir + "/preamble.hpp";
  p.pch = p.header + ".pch";
  p.errorMarker = p.dir + "/error";
  return p;
}

void writeErrorMarker(const PchPaths &p, const std::string &msg) {
  namespace fs = std::filesystem;
  std::error_code ec;
  fs::create_directories(p.dir, ec);
  if (std::FILE *f = std::fopen(p.errorMarker.c_str(), "wb")) {
    std::fprintf(f, "%s\n", msg.c_str());
    std::fclose(f);
  }
}

// 目录下存在 tmp 构建文件即视为构建中（防止每次运行重复 detach）。
bool pchBuildInFlight(const PchPaths &p) {
  namespace fs = std::filesystem;
  std::error_code ec;
  if (!fs::is_directory(p.dir, ec)) return false;
  for (auto it = fs::directory_iterator(p.dir, ec);
       !ec && it != fs::directory_iterator(); it.increment(ec)) {
    if (it->path().filename().string().rfind("preamble.hpp.pch.tmp", 0) == 0)
      return true;
  }
  return false;
}

// 清理同库其他哈希的陈旧缓存（best-effort；并发占用时失败留待下次）。
void pruneStalePchDirs(const std::string &compileJson,
                       const std::string &keepDir) {
  namespace fs = std::filesystem;
  std::error_code ec;
  for (auto it = fs::directory_iterator(compileJson + ".logc-pch", ec);
       !ec && it != fs::directory_iterator(); it.increment(ec)) {
    std::error_code ec2;
    if (it->is_directory(ec2) && it->path() != fs::path(keepDir))
      fs::remove_all(it->path(), ec2);
  }
}

// 后台 detach 自调（--logc-internal-pch）构建 PCH：父进程不等待不阻塞，
// 首次运行仍是全量解析，之后命中缓存。内部路径不写 stdout/stderr
// （Unix fork 子进程共享父进程的流，输出会污染 CLI 的 JSON 协议）。
void spawnDetachedPchBuild(const std::string &exePath, const CliArgs &args,
                           const std::string &compileJson) {
  namespace fs = std::filesystem;
  std::error_code ec;
  fs::path exe = fs::absolute(fs::path(exePath), ec);
  fs::path file = fs::absolute(fs::path(args.file), ec);
  fs::path cc = fs::absolute(fs::path(compileJson), ec);
  if (ec || !fs::exists(exe, ec) || !fs::exists(file, ec)) return;
#ifdef _WIN32
  std::string cmd = "\"" + exe.string() + "\" --logc-internal-pch --file \"" +
                    file.string() + "\" --compile-commands \"" + cc.string() +
                    "\"";
  std::vector<char> cmdline(cmd.begin(), cmd.end());
  cmdline.push_back('\0');
  STARTUPINFOA si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  // CREATE_NO_WINDOW：不弹控制台窗口；BELOW_NORMAL_PRIORITY_CLASS：后台 PCH
  // 构建让出 CPU 给前台冷解析（合成重 TU 实测并发构建时首次解析 2.2s→~2.0s，
  // 无后台构建基线 ~1.6s）；不继承句柄，父进程退出后子进程继续完成 PCH 构建。
  if (CreateProcessA(nullptr, cmdline.data(), nullptr, nullptr, FALSE,
                     CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr,
                     nullptr, &si, &pi)) {
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
  }
#else
  pid_t pid = fork();
  if (pid == 0) {
    if (freopen("/dev/null", "w", stdout)) {}
    if (freopen("/dev/null", "w", stderr)) {}
    // 与 Windows BELOW_NORMAL_PRIORITY_CLASS 对应：后台构建让出 CPU。
    (void)nice(10);
    execl(exe.c_str(), exe.c_str(), "--logc-internal-pch", "--file",
          file.c_str(), "--compile-commands", cc.c_str(), (char *)nullptr);
    _exit(127);
  }
#endif
}

bool buildPchCache(const CliArgs &args, const std::string &compileJson,
                   const std::string &exePath, std::string *err) {
  (void)err;
  if (args.file.empty() || compileJson.empty()) return false;
  namespace fs = std::filesystem;
  // 入口统一绝对化（与 prepareEngine 相同理由）：后台 detach 自调以绝对路径
  // 传参，但外部也可能相对调用；缓存键/目录必须落在绝对路径上。
  std::string cc = compileJson;
  {
    std::error_code aec;
    if (fs::path ap = fs::absolute(fs::path(compileJson), aec);
        !aec && !ap.empty())
      cc = ap.string();
  }
  // 与 prepareEngine 相同的取参路径（复用 .logc-idx 索引缓存）
  CompileIndex idx;
  std::string cache = cc + ".logc-idx";
  std::string ierr;
  if (!idx.loadCache(cache, cc) || idx.isStale()) {
    if (!idx.build(cc, &ierr)) return false;
    idx.saveCache(cache);
  }
  std::string entry;
  if (!idx.readEntry(args.file, &entry)) return false;
  std::string rd = findResourceDir(exePath, nullptr);
  std::string preamble = extractPreamble(readAllBytes(args.file));
  PchPaths pcp = pchPathsFor(cc, entry, rd, preamble);
  std::error_code ec;
  if (fs::exists(pcp.pch, ec)) return true;  // 幂等
  if (preamble.empty()) {
    writeErrorMarker(pcp, "no include in preamble");
    return true;
  }
  if (fs::exists(pcp.errorMarker, ec)) return true;  // 同键已失败，不重试
  fs::create_directories(pcp.dir, ec);
  // 1) 落盘 preamble（.hpp 后缀让驱动按 C++ 头推断语言，行号与源文件一致）
  {
    std::FILE *f = std::fopen(pcp.header.c_str(), "wb");
    if (!f) return false;
    std::fwrite(preamble.data(), 1, preamble.size(), f);
    std::fclose(f);
  }
  // 2) 单条 db + ClangTool + GeneratePCHAction（clear 默认 adjuster 去掉
  //    -fsyntax-only，PCH 必须能写输出）
  std::string tmpDb = writeSingleEntryDb(entry);
  if (tmpDb.empty()) return false;
  std::string loadErr;
  auto db = JSONCompilationDatabase::loadFromFile(
      tmpDb, loadErr, JSONCommandLineSyntax::AutoDetect);
  if (!db) {
    std::remove(tmpDb.c_str());
    return false;
  }
  std::vector<std::string> sources = {args.file};
  ClangTool tool(*db, sources);
  tool.clearArgumentsAdjusters();
  std::string tmpPch = pcp.pch + ".tmp" +
                       std::to_string(
#ifdef _WIN32
                           static_cast<unsigned>(_getpid())
#else
                           static_cast<unsigned>(getpid())
#endif
                       );
  tool.appendArgumentsAdjuster(
      [rd, &pcp, tmpPch](const CommandLineArguments &a, StringRef fn) {
        auto out = sanitizeCompileArgs(a, fn, rd, pcp.header);
        if (std::getenv("LOGCOMMENTER_DEBUG")) {
          std::fprintf(stderr, "[logc] pch-build args:");
          for (auto &x : out) std::fprintf(stderr, " %s", x.c_str());
          std::fprintf(stderr, "\n");
        }
        return out;
      });
  // 后台构建：诊断全静默（子进程共享父进程的流，不能打印）；失败经 error
  // marker 文件沉淀。LOGCOMMENTER_DEBUG=1 时保留诊断便于排查。
  IgnoringDiagConsumer diags;
  if (!std::getenv("LOGCOMMENTER_DEBUG")) tool.setDiagnosticConsumer(&diags);
  PchBuildFactory factory(tmpPch);
  int rc = tool.run(&factory);
  if (std::getenv("LOGCOMMENTER_DEBUG")) {
    std::fprintf(stderr, "[logc] pch-build rc=%d dir:", rc);
    std::error_code ec2;
    for (auto it = fs::directory_iterator(pcp.dir, ec2);
         !ec2 && it != fs::directory_iterator(); it.increment(ec2))
      std::fprintf(stderr, " %s(%lld)", it->path().filename().string().c_str(),
                   (long long)fs::file_size(it->path(), ec2));
    std::fprintf(stderr, "\n");
  }
  std::remove(tmpDb.c_str());
  if (rc != 0) {
    fs::remove(tmpPch, ec);
    writeErrorMarker(pcp, "pch build failed rc=" + std::to_string(rc));
    return false;
  }
  // 3) 原子落位：tmp<pid> rename 到最终名。并发构建时后到者 rename 失败，
  //    以"最终名已存在"收敛为成功。
  fs::rename(tmpPch, pcp.pch, ec);
  if (ec && !fs::exists(pcp.pch, ec)) {
    fs::remove(tmpPch, ec);
    writeErrorMarker(pcp, "pch rename failed");
    return false;
  }
  fs::remove(tmpPch, ec);  // rename 失败但目标已存在的残留
  pruneStalePchDirs(cc, pcp.dir);
  return true;
}

}  // namespace logc
