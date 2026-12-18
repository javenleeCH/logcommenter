// Clang 适配层公共入口：runClangEngine（CLI/会话分派）+ 共用准备
// （prepareEngine：索引/条目/PCH 决策/单条 db）+ 编译参数清洗 + 文本降级。
// AST 匹配见 engine_match.cpp，PCH 见 engine_pch.cpp，会话见 engine_session.cpp。
#include "engine_clang.h"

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

#include <atomic>
#include <cctype>
#include <memory>

#ifdef _WIN32
#include <process.h>  // _getpid
#include <io.h>       // _isatty
#else
#include <unistd.h>  // getpid, isatty
#endif

#include "../logengine/preamble.h"
#include "../logengine/format_table.h"
#include "clang/Tooling/JSONCompilationDatabase.h"
#include "clang/Tooling/Tooling.h"
#include "llvm/TargetParser/Host.h"

using namespace clang;
using namespace clang::tooling;

namespace logc {

PhaseTimer *g_timer = nullptr;  // 单线程 CLI；EngineAction 回调用

std::string readAllBytes(const std::string &path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return {};
  f.seekg(0, std::ios::end);
  std::streamoff len = f.tellg();
  if (len <= 0) return {};
  std::string out(static_cast<size_t>(len), '\0');
  f.seekg(0);
  f.read(&out[0], len);
  return f ? out : std::string();
}

// stderr 是否是终端：重 TU 提示只在交互式终端打印（见 runClangEngine）。
bool stderrIsTty() {
#ifdef _WIN32
  return _isatty(_fileno(stderr)) != 0;
#else
  return isatty(fileno(stderr)) != 0;
#endif
}

#if defined(__APPLE__)
// macOS SDK 路径（`xcrun --show-sdk-path`），进程内只查一次；失败返回空串。
std::string macosSdkPath() {
  static std::string cached;
  static bool done = false;
  if (done) return cached;
  done = true;
  FILE *p = popen("xcrun --show-sdk-path 2>/dev/null", "r");
  if (!p) return cached;
  char buf[4096];
  std::string s;
  while (std::fgets(buf, sizeof buf, p)) s += buf;
  pclose(p);
  while (!s.empty() &&
         (s.back() == '\n' || s.back() == '\r' || s.back() == ' '))
    s.pop_back();
  cached = s;
  return cached;
}
#endif

// 把单条条目写为临时 compile_commands.json，避免 loadFromFile 全量解析 1GB。
// 不用 std::tmpnam：可预测文件名有竞态与符号链接攻击面（且 MSVC C4996），
// 改用 temp 目录 + 进程 PID + 进程内序号构造唯一名。
std::string writeSingleEntryDb(const std::string &entryJson) {
  static std::atomic<unsigned> seq{0};
#ifdef _WIN32
  const unsigned pid = static_cast<unsigned>(_getpid());
#else
  const unsigned pid = static_cast<unsigned>(getpid());
#endif
  std::error_code ec;
  std::filesystem::path dir = std::filesystem::temp_directory_path(ec);
  if (ec) dir = ".";
  std::filesystem::path p = dir / ("logc_cc_" + std::to_string(pid) + "_" +
                                   std::to_string(seq++) + ".json");
  std::string tmp = p.string();
  std::FILE *f = std::fopen(tmp.c_str(), "wb");
  if (!f) return {};
  std::fprintf(f, "[\n%s\n]\n", entryJson.c_str());
  std::fclose(f);
  return tmp;
}

// clang 的 resource-dir 语义：直接包含 include/ 的目录（标准布局
// <prefix>/lib/clang/<version>）；内置头（stddef.h 等）只从 <resource-dir>/include
// 查找，-isystem 对它们无效。因此 -resource-dir 必须指到版本目录一级，不能只给
// exeDir。探测顺序与实现见 engine_pch.cpp 的 findResourceDir。
// ---------------- 编译参数统一清洗 ----------------
// ClangTool adjuster 共用：剥源文件重复 token / 剥写文件类参数（unix+MSVC）/
// 注 resource-dir / 按 cl.exe 路径注入 MSVC STL 与 Windows SDK include。
// replaceSourceWith 非空时把保留的那份源文件 token 换掉（PCH 构建用：
// 对同一套编译参数解析 preamble.hpp 而不是主源文件）。
CommandLineArguments sanitizeCompileArgs(const CommandLineArguments &args,
                                         StringRef filename,
                                         const std::string &rd,
                                         const std::string &replaceSourceWith) {
  std::vector<std::string> vec(args.begin(), args.end());
  std::string cur(filename.data(), filename.size());
  auto cleaned = stripSourceFileArg(vec, cur);
  if (!replaceSourceWith.empty()) {
    std::string fn = cur, fbase;
    for (auto &c : fn)
      if (c == '\\') c = '/';
    auto slash = fn.find_last_of('/');
    fbase = slash == std::string::npos ? fn : fn.substr(slash + 1);
    for (auto &a : cleaned) {
      std::string na = a;
      for (auto &c : na)
        if (c == '\\') c = '/';
      auto p = na.find_last_of('.');
      if (p == std::string::npos) continue;
      std::string ext = na.substr(p);
      bool src = ext == ".c" || ext == ".cc" || ext == ".cpp" ||
                 ext == ".cxx" || ext == ".C";
      if (src && (na == fn || na.substr(na.find_last_of('/') + 1) == fbase)) {
        a = replaceSourceWith;
        break;
      }
    }
  }
  // 剥离写文件类参数：-MMD/-MD/-MG 与带值的 -MF/-MT/-MQ/-o/
  // -serialize-diagnostic-file；MSVC 风格 /Fo /Fe /Fp /Yc /Yu /Yl（可带贴值
  // 或分离值）。PCH 构建路径上 /Fo 派生的输出名会覆盖 PCH 目标，必须剥掉。
  std::string arch;  // 被剥离的 -arch 值（macOS 用来推导显式 -target）
  for (size_t i = 0; i < cleaned.size();) {
    const std::string &a = cleaned[i];
    // -arch <arch> 是驱动专有选项：cc1 模式不认（"unsupported option '-arch'
    // for target ''"，目标三元组还会因此变成 unknown）。macOS 的 compile_commands
    // 常带 `-arch arm64`（CMake 按 CMAKE_OSX_ARCHITECTURES 注入）。剥掉后由下面的
    // Darwin 分支显式补 -target。
    if (a == "-arch") {
      if (i + 1 < cleaned.size()) arch = cleaned[i + 1];
      const long n = (i + 1 < cleaned.size()) ? 2 : 1;
      cleaned.erase(cleaned.begin() + static_cast<long>(i),
                    cleaned.begin() + static_cast<long>(i) + n);
      continue;
    }
    if (a.rfind("-arch=", 0) == 0) {
      arch = a.substr(6);
      cleaned.erase(cleaned.begin() + static_cast<long>(i));
      continue;
    }
    if (a == "-MMD" || a == "-MD" || a == "-MG") {
      cleaned.erase(cleaned.begin() + static_cast<long>(i));
      continue;
    }
    if (a == "-MF" || a == "-MT" || a == "-MQ" || a == "-o" ||
        a == "-serialize-diagnostic-file" || a == "/Fo" || a == "/Fe" ||
        a == "/Fp" || a == "/Yc" || a == "/Yu" || a == "/Yl") {
      if (i + 1 < cleaned.size() && cleaned[i + 1][0] != '-' &&
          cleaned[i + 1][0] != '/') {
        // 值是独立 token 且形如值（不是下一个选项）
        if (a[0] == '-' || a == "/Fo" || a == "/Fe" || a == "/Fp" ||
            a == "/Yc" || a == "/Yu" || a == "/Yl") {
          cleaned.erase(cleaned.begin() + static_cast<long>(i),
                        cleaned.begin() + static_cast<long>(i) + 2);
          continue;
        }
      }
      cleaned.erase(cleaned.begin() + static_cast<long>(i));
      continue;
    }
    if (a.rfind("/Fo", 0) == 0 || a.rfind("/Fe", 0) == 0 ||
        a.rfind("/Fp", 0) == 0 || a.rfind("/Yc", 0) == 0 ||
        a.rfind("/Yu", 0) == 0 || a.rfind("/Yl", 0) == 0) {
      cleaned.erase(cleaned.begin() + static_cast<long>(i));
      continue;
    }
    ++i;
  }
  CommandLineArguments out(cleaned.begin(), cleaned.end());
#if defined(__APPLE__)
  // macOS：显式给出目标三元组。LLVM 23 的 getDefaultTargetTriple() 会用
  // std::getenv(LLVM_TARGET_TRIPLE_ENV) 覆盖默认值，而这个宏未设置时是空串——
  // macOS 的 libc 对 getenv("") 的行为与 glibc 不同，结果默认三元组变成
  // "unknown"，驱动生成的 cc1 调用是 `-triple unknown`，解析直接失败。
  // 优先按原命令的 -arch 推导；否则用进程三元组（getProcessTriple 不走该环境变量）。
  {
    bool hasTarget = false;
    bool hasSysroot = false;
    for (const auto &a : out) {
      if (a == "-target" || a == "--target" || a == "-triple" ||
          a.rfind("--target=", 0) == 0 || a.rfind("-triple=", 0) == 0) {
        hasTarget = true;
      } else if (a == "-isysroot" || a.rfind("-isysroot=", 0) == 0 ||
                 a == "--sysroot" || a.rfind("--sysroot=", 0) == 0) {
        hasSysroot = true;
      }
    }
    if (!hasTarget) {
      out.push_back("-target");
      out.push_back(arch.empty() ? llvm::sys::getProcessTriple()
                                 : arch + "-apple-macosx");
    }
    // 补 -isysroot（SDK）：驱动模拟不会像 Apple clang 那样自己查 SDK，缺了它
    // libc++ 头（<SDK>/usr/include/c++/v1）找不到，任何 #include <iostream>
    // 都会 "file not found"。xcrun 不可用（没装 Command Line Tools）时跳过。
    if (!hasSysroot) {
      const std::string sdk = macosSdkPath();
      if (!sdk.empty()) {
        out.push_back("-isysroot");
        out.push_back(sdk);
      }
    }
  }
#endif
  if (!rd.empty()) out.push_back("-resource-dir=" + rd);
  // 健壮化：MSVC(CMake) 的 compile_commands command 是 cl.exe / clang-cl。
  // 从编译器路径推导它所属工具链的 include（MSVC STL + Windows SDK ucrt/shared/um），
  // 注入 -isystem —— 不依赖环境 INCLUDE，和 clangd 依据编译器路径找头文件一致。
  // 编译器在 PATH（如 build.bat 的 CC=cl.exe）时 compiler 为相对名，parent_path 为空，
  // 目录存在性检查失败即跳过，安全。
  if (!cleaned.empty()) {
    namespace fs2 = std::filesystem;
    std::string bc = fs2::path(cleaned[0]).filename().string();
    std::string lower;
    for (char c : bc) lower += (char)((c >= 'A' && c <= 'Z') ? c + 32 : c);
    if (lower == "cl.exe" || lower == "clang-cl.exe" || lower == "clang-cl") {
      fs2::path cp(cleaned[0]);
      fs2::path ver =
          cp.parent_path().parent_path().parent_path().parent_path();
      fs2::path msvcInc = ver / "include";  // ...\MSVC\<ver>\include (MSVC STL)
      std::error_code ec;
      if (fs2::is_directory(msvcInc, ec)) {
        // clang 处理 MSVC(CMake) command 时是 clang-cl 模式，只认 -imsvc / /external:I，
        // 不认 -isystem（会被忽略）。用 -imsvc 表示 MSVC include。
        out.push_back("-imsvc" + msvcInc.string());
        fs2::path root =
            ver.parent_path().parent_path().parent_path();  // 工具链根
        fs2::path kits = root / "Windows Kits" / "10" / "Include";
        std::vector<fs2::path> sdkVers;
        ec.clear();
        for (auto it = fs2::directory_iterator(kits, ec);
             !ec && it != fs2::directory_iterator(); it.increment(ec))
          if (it->is_directory(ec)) sdkVers.push_back(it->path());
        if (!sdkVers.empty()) {
          std::sort(sdkVers.begin(), sdkVers.end());
          fs2::path sdk = sdkVers.back();  // 取最新 SDK 版本
          for (const char *sub : {"ucrt", "shared", "um"}) {
            fs2::path d = sdk / sub;
            if (fs2::is_directory(d, ec)) out.push_back("-imsvc" + d.string());
          }
        }
      }
    }
  }
  return out;
}

// ---- 编译参数缺失降级（规划 §6.1）----
// 查不到 compile_commands 条目时没有可靠编译参数，无法正确解析 AST；降级为
// “仅插入模板日志 + 提示”，不中断操作（CLI 仍退出 0，插件仍可 applyEdit）：
//   inject  --var：在目标行（--position 指定，否则首个含该标识符的行）之后插入
//           标准 [obs] 模板日志（不做类型感知，统一用地址形式保证可编译）；
//           无 --var：选中行行首插入行标记日志（整行兜底）。
//   comment  文本降级：含 pengtest 标记的行逐行行首加 "// "。多行流式链的续行
//           无法从文本识别（clang 才能给出完整语句范围），属已知局限。
// 返回 true（即使没有产出 edit），由调用方转发 warn 提示。
bool templateFallback(const CliArgs &args, std::vector<TextEdit> *edits,
                      std::string *err) {
  std::string data = readAllBytes(args.file);
  if (data.empty()) {
    if (err) *err = "cannot read: " + args.file;
    return false;
  }
  // BOM 与 VSCode/applyEdit 的文本视图一致：行号/列号从 BOM 之后起算
  if (data.size() >= 3 && (unsigned char)data[0] == 0xEF &&
      (unsigned char)data[1] == 0xBB && (unsigned char)data[2] == 0xBF)
    data = data.substr(3);

  // 按 '\n' 切行（去掉行尾 '\r'，行号与编辑器一致）
  std::vector<std::string> lines;
  {
    std::string cur;
    for (char c : data) {
      if (c == '\n') {
        if (!cur.empty() && cur.back() == '\r') cur.pop_back();
        lines.push_back(cur);
        cur.clear();
      } else {
        cur += c;
      }
    }
    lines.push_back(cur);
  }

  if (args.action == Action::kComment) {
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string &ln = lines[i];
      if (ln.find(args.marker) == std::string::npos) continue;
      // 已注释的行跳过（幂等；与 --comment 的 "// " 标记一致）
      size_t p = ln.find_first_not_of(" \t");
      if (p != std::string::npos && ln[p] == '/' && p + 1 < ln.size() &&
          ln[p + 1] == '/')
        continue;
      TextEdit e;
      e.start.line = static_cast<int>(i + 1);
      e.start.col = 1;
      e.end = e.start;
      e.text = "// ";
      edits->push_back(e);
    }
    return true;
  }
  if (args.action != Action::kInject) return true;

  const std::string &var = args.var;
  int target = 0;  // 1-based 目标行
  if (args.line > 0 && static_cast<size_t>(args.line) <= lines.size()) {
    target = args.line;
  } else if (!var.empty()) {
    // 没有位置时：按标识符边界找首个含该变量的行（通常是声明行）
    for (size_t i = 0; i < lines.size() && target == 0; ++i) {
      const std::string &ln = lines[i];
      size_t pos = 0;
      while ((pos = ln.find(var, pos)) != std::string::npos) {
        auto ident = [](char c) {
          return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
        };
        bool lb = pos == 0 || !ident(ln[pos - 1]);
        bool rb = pos + var.size() >= ln.size() || !ident(ln[pos + var.size()]);
        if (lb && rb) {
          target = static_cast<int>(i + 1);
          break;
        }
        pos += var.size();
      }
    }
  }
  if (target <= 0) {
    if (err) *err = "no matching target found";
    return false;
  }

  const std::string &tline = lines[static_cast<size_t>(target) - 1];
  std::string indent;
  for (char c : tline) {
    if (c == ' ' || c == '\t') indent += c;
    else break;
  }
  std::string log, marker;
  if (!var.empty() && !args.tmpl.empty()) {
    // 降级路径同样套用自定义模板：无 AST，{expr} 统一地址形式、{type} 为空
    log =
        renderObsTemplate(args.tmpl, var, "(const void*)&" + var, "", &marker);
    if (marker.empty()) marker = log;
  } else if (!var.empty()) {
    // 变量模板：没有 AST 就不知道类型能否 <<；为保证插入后仍可编译，统一用
    // 地址形式（任何类型都成立），提示里说明这是未做 AST 解析的占位观测。
    log = "std::cout << \"[obs] " + var + " (ptr)=\" << (const void*)&" + var +
          " << std::endl;";
    marker = "\"[obs] " + var + " (ptr)=\"";
  } else {
    log = "std::cout << \"[obs] line " + std::to_string(target) +
          "\" << std::endl;";
    marker = "\"[obs] line " + std::to_string(target) + "\"";
  }
  // 幂等：目标行前后两行内已有该 marker 则视为已注入
  int lo = target - 1 < 1 ? 1 : target - 1;
  int hi = target + 1 > static_cast<int>(lines.size())
               ? static_cast<int>(lines.size())
               : target + 1;
  for (int i = lo; i <= hi; ++i) {
    if (lines[static_cast<size_t>(i) - 1].find(marker) != std::string::npos)
      return true;
  }

  TextEdit e;
  e.start.line = target;
  if (!var.empty()) {
    // 插到目标行之后（声明/使用之后变量才在作用域内）；行尾列 = 字节长度 + 1
    e.start.col = static_cast<int>(tline.size()) + 1;
    e.text = "\n" + indent + log;
  } else {
    // 整行兜底：选中行行首（该行之前）插入一行标记日志
    e.start.col = 1;
    e.text = indent + log + "\n";
  }
  e.end = e.start;  // 纯插入：范围退化为点（必须在 col 赋值之后同步）
  edits->push_back(e);
  return true;
}

// 多目标降级（MCP vars[]/positions[]）：逐目标走单目标文本降级再合并。
// positions 优先（与 AST 路径语义一致）。CLI 单目标直接走 templateFallback。
bool fallbackMulti(const CliArgs &args, std::vector<TextEdit> *edits,
                   std::string *err) {
  if (args.vars.size() <= 1 && args.positions.size() <= 1)
    return templateFallback(args, edits, err);
  bool anyOk = false;
  std::string lastErr;
  if (!args.positions.empty()) {
    for (const auto &lc : args.positions) {
      CliArgs per = args;
      per.var.clear();
      per.vars.clear();
      per.line = lc.first;
      per.col = lc.second;
      per.positions = {lc};
      std::string e;
      if (templateFallback(per, edits, &e)) anyOk = true;
      else lastErr = e;
    }
  } else {
    for (const std::string &v : args.vars) {
      CliArgs per = args;
      per.var = v;
      per.vars = {v};
      per.line = per.col = -1;
      per.positions.clear();
      std::string e;
      if (templateFallback(per, edits, &e)) anyOk = true;
      else lastErr = e;
    }
  }
  if (!anyOk && err) *err = lastErr;
  return anyOk;
}

bool degradeToTemplate(const CliArgs &args, std::vector<TextEdit> *edits,
                       std::string *err, std::string *warn,
                       const std::string &reason) {
  if (edits) edits->clear();
  std::string ferr;
  if (!fallbackMulti(args, edits, &ferr)) {
    if (err) *err = reason.empty() ? ferr : reason + "；模板降级失败: " + ferr;
    return false;
  }
  if (err) err->clear();
  if (warn) *warn = reason + "；已降级为模板日志（未做 AST 解析）";
  return true;
}

bool prepareEngine(CompileIndex &idx, const CliArgs &args,
                   const std::string &compileJson, const std::string &exePath,
                   EnginePrep *prep, std::string *err, std::string *warn) {
  namespace fs = std::filesystem;
  // 入口统一绝对化（CLI 与会话共用）：--compile-commands 传相对路径时，派生的
  // .logc-idx/.logc-pch 缓存路径与 -include-pch 都会按 cwd 漂移（cc1 还会按
  // fdebug-compilation-dir 二次拼接相对 PCH 路径，导致缓存永远 miss）。后续全部
  // 使用点改用 cc。
  std::string cc = compileJson;
  {
    std::error_code aec;
    if (fs::path ap = fs::absolute(fs::path(compileJson), aec);
        !aec && !ap.empty())
      cc = ap.string();
  }
  std::string cache = cc + ".logc-idx";
  if (idx.size() == 0 || idx.isStale()) {
    if (!idx.loadCache(cache, cc) || idx.isStale()) {
      std::string berr;
      if (!idx.build(cc, &berr)) {
        // P5 / 规划 §6.1：db 不可读或损坏同样不中断操作——不写缓存、走模板降级。
        if (err) err->clear();
        if (warn)
          *warn = "compile_commands unavailable (" + berr +
                  ")；已降级为模板日志（未做 AST 解析）";
        prep->found = false;
        return true;
      }
      idx.saveCache(cache);
    }
  }
  if (g_timer) g_timer->mark("index");
  std::string entry;
  prep->found = idx.readEntry(args.file, &entry);
  if (g_timer) g_timer->mark("lookup");
  if (!prep->found) {
    // 规划 §6.1：编译参数缺失不报错退出，降级为模板日志并提示
    if (warn) {
      *warn = "file not found in compile_commands: " + args.file +
              "；已降级为模板日志（未做 AST 解析）";
      if (args.friend_ && args.action == Action::kInject)
        *warn += "；--friend 需要 AST，已忽略";
    }
    return true;
  }
  // PCH 决策：缓存命中本次即加速；未命中且无失败/构建中标记 → 后台 detach
  // 构建，下次命中。LOGC_DISABLE_PCH=1 整体跳过（测试隔离）。
  prep->rd = findResourceDir(exePath, err);
  if (!std::getenv("LOGC_DISABLE_PCH")) {
    std::string preamble = extractPreamble(readAllBytes(args.file));
    if (!preamble.empty()) {
      prep->pcp = pchPathsFor(cc, entry, prep->rd, preamble);
      std::error_code ec;
      if (fs::exists(prep->pcp.pch, ec)) {
        prep->usePch = true;
      } else if (!fs::exists(prep->pcp.errorMarker, ec) &&
                 !pchBuildInFlight(prep->pcp)) {
        spawnDetachedPchBuild(exePath, args, cc);
      }
    }
  }
  // "重 TU" 启发式：直接 include ≥ 50 或源文件 ≥ 1 MiB → 冷解析通常以秒计。
  {
    const std::string data = readAllBytes(args.file);
    prep->fileBytes = data.size();
    prep->directIncludes = countDirectIncludes(data);
    prep->heavy = prep->directIncludes >= 50 || prep->fileBytes >= (1u << 20);
  }
  if (g_timer) g_timer->mark("pch-decide");
  prep->tmpDb = writeSingleEntryDb(entry);
  if (prep->tmpDb.empty()) {
    if (err) err->clear();
    if (warn)
      *warn =
          "cannot create temp compile db；已降级为模板日志（未做 AST 解析）";
    prep->found = false;
    return true;
  }
  std::string loadErr;
  prep->db = JSONCompilationDatabase::loadFromFile(
      prep->tmpDb, loadErr, JSONCommandLineSyntax::AutoDetect);
  if (!prep->db) {
    if (err) err->clear();
    if (warn)
      *warn =
          "bad compile db (" + loadErr + ")；已降级为模板日志（未做 AST 解析）";
    prep->found = false;
    return true;
  }
  if (g_timer) g_timer->mark("db-setup");
  return true;
}

bool runClangEngine(const CliArgs &args, const std::string &compileJson,
                    const std::string &exePath, std::vector<TextEdit> *edits,
                    std::string *err, std::string *warn,
                    EngineSession *session) {
  if (session) {
    return runSessionEngine(*session, args, compileJson, exePath, edits, err,
                            warn);
  }
  if (args.file.empty()) {
    if (err) *err = "missing --file";
    return false;
  }
  CompileIndex idx;
  PhaseTimer tm;
  g_timer = &tm;
  // 索引/条目/PCH 决策/单条 db：与会话路径同一 prepareEngine（只此一份）。
  EnginePrep prep;
  if (!prepareEngine(idx, args, compileJson, exePath, &prep, err, warn)) {
    g_timer = nullptr;
    return false;
  }
  // 重 TU 提示：仅当 stderr 是终端时打印——插件与脚本会把成功路径上的 stderr
  // 当作降级警告弹给用户，不该每次都多一条。已有 PCH 时不必提示。
  if (prep.found && prep.heavy && !prep.usePch && stderrIsTty()) {
    std::fprintf(
        stderr,
        "note: heavy translation unit (%d direct includes, %zu KB); the "
        "first parse can take several seconds - later runs hit the PCH "
        "cache (%s.logc-pch), or use --mcp to keep the AST warm\n",
        prep.directIncludes, prep.fileBytes / 1024, compileJson.c_str());
  }
  if (!prep.found) {
    bool ok = fallbackMulti(args, edits, err);
    tm.total();
    g_timer = nullptr;
    return ok;
  }
  std::vector<std::string> sources = {args.file};
  // 静态链接的 clang 无系统 resource-dir（编译期默认路径只在构建机上存在）。
  // 内置头（stddef.h 等）只从 <resource-dir>/include 查找，-isystem 对它们无效，
  // 因此 -resource-dir 必须指向直接包含 include/ 的版本目录（见 findResourceDir）。
  int rc = runToolOnDb(*prep.db, sources, args, prep.rd, prep.pcp, prep.usePch,
                       edits, err);
  if (rc != 0 && prep.usePch) {
    // PCH 与当前状态不符（依赖头被改、缓存损坏）：弃缓存，裸解析重试一次。
    if (edits) edits->clear();
    if (err) err->clear();
    std::error_code ec;
    std::filesystem::remove_all(prep.pcp.dir, ec);
    rc = runToolOnDb(*prep.db, sources, args, prep.rd, prep.pcp, false, edits,
                     err);
  }
  tm.mark("teardown");
  tm.total();
  g_timer = nullptr;
  if (rc != 0) {
    // P5 / 规划 §6.1：参数过期、缺头文件等解析失败 → 不中断操作，降级模板日志。
    std::string reason = "clang parse failed";
    if (err && !err->empty()) reason += ": " + *err;
    else reason += " with code " + std::to_string(rc);
    return degradeToTemplate(args, edits, err, warn, reason);
  }
  return true;
}

}  // namespace logc
