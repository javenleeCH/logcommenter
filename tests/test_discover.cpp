#include <filesystem>
#include <fstream>
#include <string>

#include "logengine/discover.h"
#include "test_framework.h"

namespace fs = std::filesystem;

namespace {

// 临时目录树：构造探测场景，析构时整体删除。
struct TempTree {
  fs::path root;

  explicit TempTree(const std::string &tag) {
    root = fs::temp_directory_path() / ("logc_discover_" + tag);
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
  }
  ~TempTree() {
    std::error_code ec;
    fs::remove_all(root, ec);
  }

  // rel 用 '/' 分段逐段拼接，保证路径是本机分隔符：discover 返回规范化后的
  // 绝对路径（Windows 下统一反斜杠），直接与 root / "a/b" 的字符串比较会不等。
  static fs::path join(const fs::path &base, const std::string &rel) {
    fs::path p = base;
    size_t pos = 0;
    for (;;) {
      size_t slash = rel.find('/', pos);
      std::string part = rel.substr(
          pos, slash == std::string::npos ? std::string::npos : slash - pos);
      if (!part.empty()) p /= part;
      if (slash == std::string::npos) break;
      pos = slash + 1;
    }
    return p;
  }

  fs::path file(const std::string &rel, const std::string &content = "{}") {
    fs::path p = join(root, rel);
    fs::create_directories(p.parent_path());
    std::ofstream(p) << content;
    return p;
  }
  fs::path dir(const std::string &rel) {
    fs::path p = join(root, rel);
    fs::create_directories(p);
    return p;
  }
};

}  // namespace

TEST_CASE(discover_hits_in_start_dir) {
  TempTree t("start");
  fs::path cc = t.file("build/compile_commands.json");
  fs::path src = t.file("build/src/a.cpp", "int a;");
  EXPECT_EQ_STR(logc::discoverCompileCommands(src.string()), cc.string());
}

TEST_CASE(discover_walks_up_to_ancestor) {
  TempTree t("up");
  fs::path cc = t.file("compile_commands.json");
  fs::path src = t.file("a/b/c/deep.cpp", "int x;");
  EXPECT_EQ_STR(logc::discoverCompileCommands(src.string()), cc.string());
}

TEST_CASE(discover_prefers_nearest) {
  TempTree t("near");
  t.file("compile_commands.json");
  fs::path cc = t.file("a/b/compile_commands.json");
  fs::path src = t.file("a/b/c.cpp", "int x;");
  EXPECT_EQ_STR(logc::discoverCompileCommands(src.string()), cc.string());
}

TEST_CASE(discover_accepts_directory_start) {
  TempTree t("dir");
  fs::path cc = t.file("compile_commands.json");
  fs::path d = t.dir("src");
  EXPECT_EQ_STR(logc::discoverCompileCommands(d.string()), cc.string());
}

TEST_CASE(discover_miss_returns_empty) {
  TempTree t("miss");
  fs::path src = t.file("a/b/c.cpp", "int x;");
  // 限 2 层：只走 a/b、a，不会一路走到根（根下恰好有同名文件时结果不确定）
  EXPECT_TRUE(logc::discoverCompileCommands(src.string(), 2).empty());
}

TEST_CASE(discover_respects_max_levels) {
  TempTree t("levels");
  fs::path cc = t.file("compile_commands.json");
  fs::path src = t.file("a/b/c.cpp", "int x;");
  // 根在 3 层之上（a/b/c → a/b → a → root）：限 2 层够不到
  EXPECT_TRUE(logc::discoverCompileCommands(src.string(), 2).empty());
  EXPECT_EQ_STR(logc::discoverCompileCommands(src.string(), 3), cc.string());
}

TEST_CASE(discover_ignores_directory_named_like_db) {
  TempTree t("isdir");
  t.dir("compile_commands.json");  // 同名目录不是文件，不算命中
  fs::path src = t.file("a/b.cpp", "int x;");
  EXPECT_TRUE(logc::discoverCompileCommands(src.string(), 2).empty());
}

TEST_CASE(discover_nonexistent_start_uses_parent) {
  TempTree t("ghost");
  fs::path cc = t.file("build/compile_commands.json");
  fs::path ghost = t.root / "build" / "src" / "ghost.cpp";  // 文件不存在
  EXPECT_EQ_STR(logc::discoverCompileCommands(ghost.string()), cc.string());
}
