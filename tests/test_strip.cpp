// strip 单测：按 "[obs] 标记约定整行删除观测日志（纯逻辑）。
// 覆盖：中间行/末行无换行/多行/注释掉的观测行/friend 定义不受影响/
// 与 file_apply 的落盘往返。
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include "test_framework.h"
#include "logengine/strip.h"
#include "logengine/file_apply.h"

using namespace logc;

namespace {
std::string readRaw(const std::string &path) {
  std::ifstream f(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(f)),
                     std::istreambuf_iterator<char>());
}
}  // namespace

TEST_CASE(strip_middle_line) {
  auto es = stripObsEdits("int a;\nstd::cout << \"[obs] a=\" << a << std::endl;\nint b;\n");
  EXPECT_EQ(static_cast<int>(es.size()), 1);
  EXPECT_EQ(es[0].start.line, 2);
  EXPECT_EQ(es[0].start.col, 1);
  EXPECT_EQ(es[0].end.line, 3);
  EXPECT_EQ(es[0].end.col, 1);
  EXPECT_TRUE(es[0].text.empty());
}

TEST_CASE(strip_multiple_and_keep_others) {
  // friend 定义行（无 "[obs]）与普通代码不受影响
  std::string data =
      "#include <iostream>\n"
      "std::ostream& operator<<(std::ostream& o, const G& g) { o << \"G{\"; return o; }\n"
      "int main() {\n"
      "  int x = 1;\n"
      "  std::cout << \"[obs] x=\" << x << std::endl;\n"
      "  std::cout << \"[obs] line 6\" << std::endl;\n"
      "  return x;\n"
      "}\n";
  auto es = stripObsEdits(data);
  EXPECT_EQ(static_cast<int>(es.size()), 2);
  EXPECT_EQ(es[0].start.line, 5);
  EXPECT_EQ(es[1].start.line, 6);
}

TEST_CASE(strip_commented_obs_removed) {
  auto es = stripObsEdits("// std::cout << \"[obs] x=\" << x << std::endl;\nint y;\n");
  EXPECT_EQ(static_cast<int>(es.size()), 1);
  EXPECT_EQ(es[0].start.line, 1);
}

TEST_CASE(strip_last_line_no_newline) {
  // 末行无换行：从上一行行尾删起（连同换行符），不留空尾行
  auto es = stripObsEdits("int a;\nstd::cout << \"[obs] a=\" << a;");
  EXPECT_EQ(static_cast<int>(es.size()), 1);
  EXPECT_EQ(es[0].start.line, 1);
  EXPECT_EQ(es[0].start.col, 7);  // "int a;" 长 6 → 行尾 col 7
  EXPECT_EQ(es[0].end.line, 2);
}

TEST_CASE(strip_no_match_empty) {
  auto es = stripObsEdits("int a;\nint b;\n");
  EXPECT_TRUE(es.empty());
}

TEST_CASE(strip_auto_include_removed) {
  // 引擎自动补的 include（// [obs-auto] 标记）与观测行一并删除
  auto es = stripObsEdits(
      "#include <utility>\n"
      "#include <iostream> // [obs-auto]\n"
      "int f() {\n"
      "  int sum = 1;\n"
      "  std::cout << \"[obs] sum=\" << sum << std::endl;\n"
      "  return sum;\n"
      "}\n");
  EXPECT_EQ(static_cast<int>(es.size()), 2);
  EXPECT_EQ(es[0].start.line, 2);
  EXPECT_EQ(es[1].start.line, 5);
}

TEST_CASE(strip_write_roundtrip) {
  // 落盘往返：注入形态的文件经 strip + applyEditsToFiles 后还原
  std::string p = "strip_test_roundtrip.cpp";
  std::string orig = "int main() {\n  int x = 1;\n  return x;\n}\n";
  std::string injected =
      "int main() {\n  int x = 1;\n"
      "  std::cout << \"[obs] x=\" << x << std::endl;\n"
      "  return x;\n}\n";
  { std::ofstream f(p, std::ios::binary | std::ios::trunc); f << injected; }
  auto r = applyEditsToFiles(p, stripObsEdits(injected));
  EXPECT_TRUE(r.ok);
  EXPECT_EQ_STR(readRaw(p), orig);
  // 幂等：再 strip 无 edit
  EXPECT_TRUE(stripObsEdits(readRaw(p)).empty());
  std::remove(p.c_str());
}

TEST_CASE(strip_write_crlf_preserved) {
  std::string p = "strip_test_crlf.cpp";
  std::string injected =
      "int a;\r\nstd::cout << \"[obs] a=\" << a;\r\nint b;\r\n";
  { std::ofstream f(p, std::ios::binary | std::ios::trunc); f << injected; }
  auto r = applyEditsToFiles(p, stripObsEdits(injected));
  EXPECT_TRUE(r.ok);
  EXPECT_EQ_STR(readRaw(p), "int a;\r\nint b;\r\n");
  std::remove(p.c_str());
}