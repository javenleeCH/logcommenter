// 引擎层单测（链接 logcommenter_engine，需 AST 构建）：只测不启动 clang 解析的
// 纯逻辑——编译参数清洗、PCH 路径键、resource-dir 探测、单条 db 读写、文本降级、
// strip ops。AST 匹配路径由 E2E（e2e_apply_check / e2e_bgroup / e2e_mcp）覆盖。
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <string>
#include <vector>

#include "clang/Basic/Version.h"
#include "clang/engine_clang.h"
#include "clang/engine_internal.h"
#include "clang/ops.h"
#include "logengine/text_edit.h"
#include "test_framework.h"

namespace fs = std::filesystem;
using namespace logc;
using clang::tooling::CommandLineArguments;

namespace {

struct TempDir {
  fs::path root;

  explicit TempDir(const std::string &tag) {
    root = fs::temp_directory_path() / ("logc_engine_" + tag);
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(root, ec);
  }

  fs::path file(const std::string &rel, const std::string &content) {
    fs::path p = root / fs::path(rel);
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << content;
    return p;
  }
};

std::string readRaw(const std::string &path) {
  std::ifstream f(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(f)),
                     std::istreambuf_iterator<char>());
}

CommandLineArguments mkArgs(std::initializer_list<const char *> v) {
  return CommandLineArguments(v.begin(), v.end());
}

bool contains(const CommandLineArguments &a, const std::string &s) {
  for (const auto &x : a)
    if (x == s) return true;
  return false;
}

void writeFile(const fs::path &p, const std::string &content) {
  fs::create_directories(p.parent_path());
  std::ofstream(p, std::ios::binary) << content;
}

const char *kFallbackSrc =
    "int main() {\n  int total = 1;\n  int other = 2;\n  return total;\n}\n";

CliArgs injectArgs(const std::string &file) {
  CliArgs a;
  a.action = Action::kInject;
  a.file = file;
  return a;
}

}  // namespace

// ---- 编译参数清洗（sanitizeCompileArgs）----

TEST_CASE(engine_sanitize_gcc_args) {
  auto out = sanitizeCompileArgs(
      mkArgs({"g++", "-std=c++17", "-I", "inc", "-c", "a.cpp", "-o", "a.o"}),
      "a.cpp", "/rd", "");
  // 源文件只保留一份；-o 及其值剥离；追加 -resource-dir
  EXPECT_EQ_STR(out[0], "g++");
  EXPECT_FALSE(contains(out, "-o"));
  EXPECT_FALSE(contains(out, "a.o"));
  EXPECT_TRUE(contains(out, "a.cpp"));
  EXPECT_TRUE(contains(out, "-resource-dir=/rd"));
#if defined(__APPLE__)
  // macOS 额外补 `-target <triple>`，以及（有 SDK 时）`-isysroot <sdk>`
  EXPECT_TRUE(contains(out, "-target"));
  EXPECT_EQ(out.size(), 7u + 2u + (contains(out, "-isysroot") ? 2u : 0u));
#else
  EXPECT_EQ(out.size(), 7u);
  EXPECT_EQ_STR(out[5], "a.cpp");
  EXPECT_EQ_STR(out[6], "-resource-dir=/rd");
#endif
}

TEST_CASE(engine_sanitize_dep_file_args) {
  auto out = sanitizeCompileArgs(
      mkArgs({"clang++", "-MMD", "-MF", "dep.d", "-MT", "tgt", "-MG", "x.cpp"}),
      "x.cpp", "", "");
  EXPECT_EQ_STR(out[0], "clang++");
  EXPECT_TRUE(contains(out, "x.cpp"));
#if defined(__APPLE__)
  EXPECT_TRUE(contains(out, "-target"));
  EXPECT_EQ(out.size(), 2u + 2u + (contains(out, "-isysroot") ? 2u : 0u));
#else
  EXPECT_EQ(out.size(), 2u);
  EXPECT_EQ_STR(out[1], "x.cpp");
#endif
}

TEST_CASE(engine_sanitize_arch_args) {
  // -arch <arch>（macOS 的 compile_commands 常见）是驱动专有选项，cc1 模式不认：
  // 分离值与贴值两种写法都要剥离
  auto out =
      sanitizeCompileArgs(mkArgs({"clang++", "-arch", "arm64", "-arch=x86_64",
                                  "-std=c++17", "a.cpp"}),
                          "a.cpp", "", "");
  EXPECT_FALSE(contains(out, "-arch"));
  EXPECT_FALSE(contains(out, "arm64"));
  EXPECT_FALSE(contains(out, "-arch=x86_64"));
  EXPECT_TRUE(contains(out, "-std=c++17"));
  EXPECT_TRUE(contains(out, "a.cpp"));
#if defined(__APPLE__)
  // macOS：按被剥离的 -arch 补显式 -target（最后一个 -arch 生效，与驱动一致）
  EXPECT_TRUE(contains(out, "-target"));
  EXPECT_TRUE(contains(out, "x86_64-apple-macosx"));
  EXPECT_EQ(out.size(), 3u + 2u + (contains(out, "-isysroot") ? 2u : 0u));
#else
  EXPECT_EQ(out.size(), 3u);
#endif
}

TEST_CASE(engine_sanitize_msvc_args) {
  auto out = sanitizeCompileArgs(
      mkArgs({"C:\\VS\\VC\\Tools\\MSVC\\14.0\\bin\\Hostx64\\x64\\cl.exe",
              "/nologo", "/Fo", "a.obj", "/Yc", "pch.h", "/Fpa.obj", "a.cpp"}),
      "a.cpp", "/rd", "");
  // /Fo /Yc（分离值）与 /Fp（贴值）剥离；工具链目录不存在 → 不注入 -imsvc
  EXPECT_FALSE(contains(out, "/Fo"));
  EXPECT_FALSE(contains(out, "a.obj"));
  EXPECT_FALSE(contains(out, "/Yc"));
  EXPECT_FALSE(contains(out, "pch.h"));
  EXPECT_FALSE(contains(out, "/Fpa.obj"));
  EXPECT_TRUE(contains(out, "/nologo"));
  EXPECT_TRUE(contains(out, "a.cpp"));
  EXPECT_TRUE(contains(out, "-resource-dir=/rd"));
  for (const auto &a : out) EXPECT_TRUE(a.rfind("-imsvc", 0) != 0);
}

TEST_CASE(engine_sanitize_replace_source) {
  // PCH 构建：保留的那份源文件 token 换成 preamble.hpp
  auto out =
      sanitizeCompileArgs(mkArgs({"g++", "-c", "dir/a.cpp", "-o", "a.o"}),
                          "dir/a.cpp", "/rd", "preamble.hpp");
  EXPECT_TRUE(contains(out, "preamble.hpp"));
  EXPECT_FALSE(contains(out, "dir/a.cpp"));
}

// ---- PCH 路径键（pchPathsFor / pchBuildInFlight）----

TEST_CASE(engine_pch_paths_layout_and_key) {
  const std::string prefix = "/db/compile_commands.json.logc-pch/";
  PchPaths p = pchPathsFor("/db/compile_commands.json", "ENTRY", "/rd", "PRE");
  EXPECT_TRUE(p.dir.rfind(prefix, 0) == 0);
  EXPECT_EQ(p.dir.size(), prefix.size() + 16u);  // <hash16>
  EXPECT_EQ_STR(p.header, p.dir + "/preamble.hpp");
  EXPECT_EQ_STR(p.pch, p.header + ".pch");
  EXPECT_EQ_STR(p.errorMarker, p.dir + "/error");
  // 同输入同键；条目 / resource-dir / preamble 任一变化即换键
  EXPECT_EQ_STR(
      pchPathsFor("/db/compile_commands.json", "ENTRY", "/rd", "PRE").dir,
      p.dir);
  EXPECT_TRUE(
      pchPathsFor("/db/compile_commands.json", "ENTRY2", "/rd", "PRE").dir !=
      p.dir);
  EXPECT_TRUE(
      pchPathsFor("/db/compile_commands.json", "ENTRY", "/rd2", "PRE").dir !=
      p.dir);
  EXPECT_TRUE(
      pchPathsFor("/db/compile_commands.json", "ENTRY", "/rd", "PRE2").dir !=
      p.dir);
}

TEST_CASE(engine_pch_build_in_flight_marker) {
  TempDir t("inflight");
  PchPaths p = pchPathsFor((t.root / "cc.json").string(), "E", "/rd", "P");
  EXPECT_FALSE(pchBuildInFlight(p));  // 目录不存在
  fs::create_directories(p.dir);
  EXPECT_FALSE(pchBuildInFlight(p));  // 空目录
  writeFile(fs::path(p.dir) / "preamble.hpp.pch.tmp123", "x");
  EXPECT_TRUE(pchBuildInFlight(p));  // tmp 构建残留
}

// ---- resource-dir 探测 ----

TEST_CASE(engine_probe_resource_dir_exact_version) {
  TempDir t("rd_exact");
  fs::path exact = t.root / "lib" / "clang" / CLANG_VERSION_STRING;
  writeFile(exact / "include" / "stddef.h", "//");
  fs::path other = t.root / "lib" / "clang" / "1.2.3";
  writeFile(other / "include" / "stddef.h", "//");
  // 精确版本优先于其他版本目录
  EXPECT_EQ_STR(probeResourceDirUnder(t.root), exact.string());
}

TEST_CASE(engine_probe_resource_dir_any_version) {
  TempDir t("rd_any");
  fs::path v = t.root / "lib" / "clang" / "1.2.3";
  writeFile(v / "include" / "stddef.h", "//");
  EXPECT_EQ_STR(probeResourceDirUnder(t.root), v.string());
}

TEST_CASE(engine_probe_resource_dir_missing) {
  TempDir t("rd_missing");
  EXPECT_TRUE(probeResourceDirUnder(t.root).empty());  // 无 lib/clang
  fs::create_directories(t.root / "lib" / "clang" / CLANG_VERSION_STRING /
                         "include");  // 有目录但无 stddef.h
  EXPECT_TRUE(probeResourceDirUnder(t.root).empty());
}

TEST_CASE(engine_find_resource_dir_exe_dir) {
  TempDir t("rd_exe");
  fs::path ver = t.root / "lib" / "clang" / CLANG_VERSION_STRING;
  writeFile(ver / "include" / "stddef.h", "//");
  fs::path exe = t.file("logcommenter", "x");
  std::string err;
  std::string rd = findResourceDir(exe.string(), &err);
  EXPECT_TRUE(err.empty());
  EXPECT_TRUE(fs::equivalent(rd, ver));
}

TEST_CASE(engine_find_resource_dir_missing_exe_dir) {
  TempDir t("rd_ghost");
  std::string err;
  EXPECT_TRUE(findResourceDir((t.root / "nope" / "logcommenter").string(), &err)
                  .empty());
  EXPECT_CONTAINS(err, "exe dir not found");
}

// ---- 单条 db 读写 ----

TEST_CASE(engine_single_entry_db_roundtrip) {
  const std::string entry =
      "{\"directory\":\"/d\",\"command\":\"c++ a.cpp\",\"file\":\"a.cpp\"}";
  std::string path = writeSingleEntryDb(entry);
  EXPECT_FALSE(path.empty());
  EXPECT_EQ_STR(readAllBytes(path), "[\n" + entry + "\n]\n");
  std::remove(path.c_str());
  EXPECT_TRUE(readAllBytes(path).empty());  // 读不到返回空串
}

// ---- 文本降级（fallbackMulti → templateFallback）----

TEST_CASE(engine_fallback_var_after_decl) {
  TempDir t("fb_var");
  fs::path p = t.file("a.cpp", kFallbackSrc);
  CliArgs a = injectArgs(p.string());
  a.var = "total";
  a.vars = {"total"};
  std::vector<TextEdit> edits;
  std::string err;
  EXPECT_TRUE(fallbackMulti(a, &edits, &err));
  EXPECT_EQ(edits.size(), 1u);
  EXPECT_EQ(edits[0].start.line, 2);
  EXPECT_EQ(edits[0].start.col, 17);  // "  int total = 1;" 长 16 → 行尾 col 17
  EXPECT_EQ_STR(edits[0].text, "\n  std::cout << \"[obs] total (ptr)=\" << "
                               "(const void*)&total << std::endl;");
}

TEST_CASE(engine_fallback_position_wins) {
  TempDir t("fb_pos");
  fs::path p = t.file("a.cpp", kFallbackSrc);
  CliArgs a = injectArgs(p.string());
  a.var = "total";
  a.vars = {"total"};
  a.line = 4;  // "  return total;"：位置优先于名字
  a.col = 1;
  a.positions = {{4, 1}};
  std::vector<TextEdit> edits;
  std::string err;
  EXPECT_TRUE(fallbackMulti(a, &edits, &err));
  EXPECT_EQ(edits.size(), 1u);
  EXPECT_EQ(edits[0].start.line, 4);
  EXPECT_EQ(edits[0].start.col, 16);  // "  return total;" 长 15
}

TEST_CASE(engine_fallback_whole_line) {
  TempDir t("fb_line");
  fs::path p = t.file("a.cpp", kFallbackSrc);
  CliArgs a = injectArgs(p.string());
  a.line = 3;
  a.col = 1;
  a.positions = {{3, 1}};
  std::vector<TextEdit> edits;
  std::string err;
  EXPECT_TRUE(fallbackMulti(a, &edits, &err));
  EXPECT_EQ(edits.size(), 1u);
  EXPECT_EQ(edits[0].start.line, 3);
  EXPECT_EQ(edits[0].start.col, 1);
  EXPECT_EQ_STR(edits[0].text,
                "  std::cout << \"[obs] line 3\" << std::endl;\n");
}

TEST_CASE(engine_fallback_no_target) {
  TempDir t("fb_none");
  fs::path p = t.file("a.cpp", kFallbackSrc);
  CliArgs a = injectArgs(p.string());
  a.var = "zzz";
  a.vars = {"zzz"};
  std::vector<TextEdit> edits;
  std::string err;
  EXPECT_FALSE(fallbackMulti(a, &edits, &err));
  EXPECT_CONTAINS(err, "no matching target found");
  EXPECT_TRUE(edits.empty());
}

TEST_CASE(engine_fallback_idempotent) {
  TempDir t("fb_idem");
  fs::path p =
      t.file("a.cpp",
             "int main() {\n  int total = 1;\n"
             "  std::cout << \"[obs] total (ptr)=\" << (const void*)&total << "
             "std::endl;\n  return total;\n}\n");
  CliArgs a = injectArgs(p.string());
  a.var = "total";
  a.vars = {"total"};
  std::vector<TextEdit> edits;
  std::string err;
  EXPECT_TRUE(fallbackMulti(a, &edits, &err));
  EXPECT_TRUE(edits.empty());  // 目标行后已有 marker → 视为已注入
}

TEST_CASE(engine_fallback_custom_template) {
  TempDir t("fb_tmpl");
  fs::path p = t.file("a.cpp", kFallbackSrc);
  CliArgs a = injectArgs(p.string());
  a.var = "total";
  a.vars = {"total"};
  a.tmpl = "LOG(\"[obs] {var}=\", {expr});";
  std::vector<TextEdit> edits;
  std::string err;
  EXPECT_TRUE(fallbackMulti(a, &edits, &err));
  EXPECT_EQ(edits.size(), 1u);
  EXPECT_EQ_STR(edits[0].text,
                "\n  LOG(\"[obs] total=\", (const void*)&total);");
}

TEST_CASE(engine_fallback_multi_vars_and_positions) {
  TempDir t("fb_multi");
  fs::path p = t.file("a.cpp", kFallbackSrc);
  std::vector<TextEdit> edits;
  std::string err;
  // 多变量：逐个降级后合并
  CliArgs a = injectArgs(p.string());
  a.vars = {"total", "other"};
  EXPECT_TRUE(fallbackMulti(a, &edits, &err));
  EXPECT_EQ(edits.size(), 2u);
  EXPECT_EQ(edits[0].start.line, 2);
  EXPECT_EQ(edits[1].start.line, 3);
  // 多位置（无名字）：整行标记
  edits.clear();
  CliArgs b = injectArgs(p.string());
  b.positions = {{2, 1}, {3, 1}};
  EXPECT_TRUE(fallbackMulti(b, &edits, &err));
  EXPECT_EQ(edits.size(), 2u);
  EXPECT_CONTAINS(edits[0].text, "[obs] line 2");
  EXPECT_CONTAINS(edits[1].text, "[obs] line 3");
  // 部分命中：有产出即成功
  edits.clear();
  CliArgs c = injectArgs(p.string());
  c.vars = {"total", "zzz"};
  EXPECT_TRUE(fallbackMulti(c, &edits, &err));
  EXPECT_EQ(edits.size(), 1u);
}

TEST_CASE(engine_fallback_comment_text) {
  TempDir t("fb_comment");
  fs::path p =
      t.file("a.cpp",
             "int main() {\n  std::cout << \"pengtest\" << std::endl;\n"
             "  // std::cout << \"pengtest2\" << std::endl;\n  return 0;\n}\n");
  CliArgs a;
  a.action = Action::kComment;
  a.file = p.string();
  a.marker = "pengtest";
  std::vector<TextEdit> edits;
  std::string err;
  EXPECT_TRUE(fallbackMulti(a, &edits, &err));
  EXPECT_EQ(edits.size(), 1u);  // 已注释的行跳过（幂等）
  EXPECT_EQ(edits[0].start.line, 2);
  EXPECT_EQ(edits[0].start.col, 1);
  EXPECT_EQ_STR(edits[0].text, "// ");
}

// ---- 编译环境失败 → 模板降级（P5 / 规划 §6.1）----

TEST_CASE(engine_degrade_to_template_inject) {
  TempDir t("degrade_var");
  fs::path p = t.file("a.cpp", kFallbackSrc);
  CliArgs a = injectArgs(p.string());
  a.var = "total";
  a.vars = {"total"};
  // 模拟解析失败前已写入的残留 edits 与错误：降级必须清空并产出模板日志
  std::vector<TextEdit> edits(1);
  edits[0].text = "stale";
  std::string err = "clang parse failed with code 1";
  std::string warn;
  EXPECT_TRUE(
      degradeToTemplate(a, &edits, &err, &warn, "clang parse failed: boom"));
  EXPECT_EQ(edits.size(), 1u);
  EXPECT_TRUE(edits[0].text != "stale");
  EXPECT_EQ(edits[0].start.line, 2);
  EXPECT_CONTAINS(edits[0].text, "[obs] total (ptr)=");
  EXPECT_TRUE(err.empty());
  EXPECT_CONTAINS(warn, "clang parse failed: boom");
  EXPECT_CONTAINS(warn, "降级");
}

TEST_CASE(engine_degrade_comment_and_failure) {
  TempDir t("degrade_cmt");
  fs::path p = t.file(
      "a.cpp", "int main() {\n  std::cout << \"pengtest\" << std::endl;\n}\n");
  CliArgs a;
  a.action = Action::kComment;
  a.file = p.string();
  std::vector<TextEdit> edits;
  std::string err = "old";
  std::string warn;
  EXPECT_TRUE(degradeToTemplate(a, &edits, &err, &warn, "parse failed"));
  EXPECT_EQ(edits.size(), 1u);
  EXPECT_EQ_STR(edits[0].text, "// ");
  EXPECT_TRUE(err.empty());
  EXPECT_CONTAINS(warn, "降级");
  // 降级本身也失败（目标不存在 / 源码不可读）：返回 false 并保留原因
  CliArgs bad = injectArgs(p.string());
  bad.var = "zzz";
  bad.vars = {"zzz"};
  edits.assign(1, TextEdit{});
  err.clear();
  warn.clear();
  EXPECT_FALSE(degradeToTemplate(bad, &edits, &err, &warn, "parse failed"));
  EXPECT_CONTAINS(err, "parse failed");
  EXPECT_CONTAINS(err, "no matching target found");
  EXPECT_TRUE(edits.empty());
}

TEST_CASE(engine_unreadable_db_degrades) {
  // P5：--compile-commands 指向不存在的 db 时不再失败退出，降级模板日志
  TempDir t("degrade_db");
  fs::path p = t.file("a.cpp", kFallbackSrc);
  CliArgs a = injectArgs(p.string());
  a.var = "total";
  a.vars = {"total"};
  std::vector<TextEdit> edits;
  std::string err, warn;
  bool ok = runClangEngine(a, (t.root / "no_such_cc.json").string(),
                           "logcommenter", &edits, &err, &warn, nullptr);
  EXPECT_TRUE(ok);
  EXPECT_EQ(edits.size(), 1u);
  EXPECT_CONTAINS(edits[0].text, "[obs] total (ptr)=");
  EXPECT_TRUE(err.empty());
  EXPECT_CONTAINS(warn, "compile_commands unavailable");
  EXPECT_CONTAINS(warn, "降级");
}

// ---- strip ops（目录批量 / 幂等 / write 落盘）----

TEST_CASE(engine_strip_ops_batch_dir) {
  TempDir t("strip_ops");
  t.file("a.cpp", "int a;\nstd::cout << \"[obs] a=\" << a << std::endl;\n");
  t.file("b.cpp", "int b;\n");
  t.file("notes.txt", "std::cout << \"[obs] x=\" << x;\n");
  CliArgs a;
  a.action = Action::kStrip;
  a.file = t.root.string();
  OpsResult r = runStripOps(a);
  EXPECT_EQ(r.code, 0);
  EXPECT_CONTAINS(r.json, "a.cpp");
  EXPECT_TRUE(r.json.find("b.cpp") == std::string::npos);  // 干净文件不进输出
  EXPECT_TRUE(r.json.find("notes.txt") ==
              std::string::npos);  // 非源文件扩展名不收
  a.write = true;                  // 落盘还原
  OpsResult r3 = runStripOps(a);
  EXPECT_EQ(r3.code, 0);
  EXPECT_EQ_STR(readRaw((t.root / "a.cpp").string()), "int a;\n");
  OpsResult r2 = runStripOps(a);  // 幂等：还原后再跑无 edit
  EXPECT_EQ(r2.code, 0);
  EXPECT_EQ_STR(r2.json, "[]\n");
}
