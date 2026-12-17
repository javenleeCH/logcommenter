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
  auto es = stripObsEdits(
      "int a;\nstd::cout << \"[obs] a=\" << a << std::endl;\nint b;\n");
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
  auto es = stripObsEdits(
      "// std::cout << \"[obs] x=\" << x << std::endl;\nint y;\n");
  EXPECT_EQ(static_cast<int>(es.size()), 1);
  EXPECT_EQ(es[0].start.line, 1);
}

TEST_CASE(strip_friend_lines_removed) {
  // --friend 注入的声明/定义行带 // [obs-friend] 标记，与 [obs-auto] 一样整行删除
  std::string data =
      "struct G {\n"
      "  int x = 1;\n"
      "  friend std::ostream& operator<<(std::ostream& _os, const G& _v); "
      "// [obs-friend]\n"
      "};\n"
      "namespace app { // [obs-friend]\n"
      "std::ostream& operator<<(std::ostream& _os, const app::G& _v) { "
      "// [obs-friend]\n"
      "  _os << \"G{\" << _v.x << \"}\"; // [obs-friend]\n"
      "  return _os; // [obs-friend]\n"
      "} // [obs-friend]\n"
      "}  // namespace app // [obs-friend]\n"
      "int main() { return 0; }\n";
  auto es = stripObsEdits(data);
  // 7 行 friend/namespace 标记行（3 行声明 + 5 行定义块 = 3..10 行）：每行一条整行删除
  EXPECT_EQ(static_cast<int>(es.size()), 7);
  EXPECT_EQ(es[0].start.line, 3);
  EXPECT_EQ(es[6].start.line, 10);
  // 未被标记的类定义与 main 保留
  for (const auto &e : es) EXPECT_TRUE(e.text.empty());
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
  auto es = stripObsEdits("#include <utility>\n"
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
  std::string injected = "int main() {\n  int x = 1;\n"
                         "  std::cout << \"[obs] x=\" << x << std::endl;\n"
                         "  return x;\n}\n";
  {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << injected;
  }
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
  {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << injected;
  }
  auto r = applyEditsToFiles(p, stripObsEdits(injected));
  EXPECT_TRUE(r.ok);
  EXPECT_EQ_STR(readRaw(p), "int a;\r\nint b;\r\n");
  std::remove(p.c_str());
}

// ---- 同行尾随代码：连接删除（删"上一行行尾→观测语句结束"），代码拼回 ----

TEST_CASE(strip_trailing_code_joined) {
  // 注入形态：int x; 与 int y; 原在同一行，观测行带走了 int y;
  std::string p = "strip_test_trailing.cpp";
  std::string injected =
      "int main() {\n"
      "  int x;\n"
      "  std::cout << \"[obs] x=\" << x << std::endl; int y;\n"
      "}\n";
  auto es = stripObsEdits(injected);
  EXPECT_EQ(static_cast<int>(es.size()), 1);
  EXPECT_EQ(es[0].start.line, 2);
  EXPECT_EQ(es[0].start.col, 9);  // "  int x;" 长 8 → 行尾 col 9
  EXPECT_EQ(es[0].end.line, 3);
  EXPECT_TRUE(es[0].text.empty());
  {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << injected;
  }
  auto r = applyEditsToFiles(p, es);
  EXPECT_TRUE(r.ok);
  EXPECT_EQ_STR(readRaw(p), "int main() {\n  int x; int y;\n}\n");
  EXPECT_TRUE(stripObsEdits(readRaw(p)).empty());  // 幂等
  std::remove(p.c_str());
}

TEST_CASE(strip_trailing_code_iife_depth) {
  // 容器 IIFE 内层 ';' 在花括号内（深度>0），语句结束必须是 endl 后的 ';'
  std::string p = "strip_test_iife.cpp";
  std::string injected =
      "int main() {\n"
      "  int x;\n"
      "  std::cout << \"[obs] v=\" << [&]{ std::ostringstream os; os << 1; "
      "return os.str(); }() << std::endl; int y;\n"
      "}\n";
  {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << injected;
  }
  auto r = applyEditsToFiles(p, stripObsEdits(injected));
  EXPECT_TRUE(r.ok);
  EXPECT_EQ_STR(readRaw(p), "int main() {\n  int x; int y;\n}\n");
  std::remove(p.c_str());
}

TEST_CASE(strip_trailing_code_crlf_and_eof) {
  // CRLF 保持 + 末行无换行形态。注入形态对应原文件 "int a; int b;"（同行），
  // 连接删除后还原为同行形态
  std::string p = "strip_test_trailing_crlf.cpp";
  std::string injected = "int a;\r\nstd::cout << \"[obs] a=\" << a; int b;\r\n";
  {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << injected;
  }
  auto r = applyEditsToFiles(p, stripObsEdits(injected));
  EXPECT_TRUE(r.ok);
  EXPECT_EQ_STR(readRaw(p), "int a; int b;\r\n");
  std::remove(p.c_str());
  // 末行无换行：尾随代码留在末行
  auto es = stripObsEdits("int a;\nstd::cout << \"[obs] a=\" << a; int b;");
  EXPECT_EQ(static_cast<int>(es.size()), 1);
  EXPECT_EQ(es[0].start.line, 1);
  EXPECT_EQ(es[0].end.line, 2);
}

TEST_CASE(strip_commented_obs_with_code_whole_line) {
  // 被注释掉的观测行：找不到语句结束（行注释），保持整行删除旧语义
  auto es =
      stripObsEdits("// std::cout << \"[obs] x=\" << x; int y;\nint z;\n");
  EXPECT_EQ(static_cast<int>(es.size()), 1);
  EXPECT_EQ(es[0].start.line, 1);
  EXPECT_EQ(es[0].start.col, 1);
  EXPECT_EQ(es[0].end.line, 2);
  EXPECT_EQ(es[0].end.col, 1);
}

// ---- 重叠 edit 回归：合并类删除锚定到"前一条存活行"，区间合并 ----

TEST_CASE(strip_whole_then_connect_keeps_trailing_code) {
  // 整行删除的观测行后紧跟带尾随代码的观测行（两趟注入可达）：尾随代码不能丢
  std::string p = "strip_test_overlap_connect.cpp";
  std::string injected =
      "int x;\n"
      "  std::cout << \"[obs] line 2\" << std::endl;\n"
      "  std::cout << \"[obs] x=\" << x << std::endl; int y;\n";
  auto es = stripObsEdits(injected);
  EXPECT_EQ(static_cast<int>(es.size()), 1);
  {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << injected;
  }
  auto r = applyEditsToFiles(p, es);
  EXPECT_TRUE(r.ok);
  EXPECT_EQ_STR(readRaw(p), "int x; int y;\n");
  EXPECT_TRUE(stripObsEdits(readRaw(p)).empty());
  std::remove(p.c_str());
}

TEST_CASE(strip_adjacent_obs_eof_no_newline) {
  // 相邻两条独立观测行 + 末行无换行：合并为一条 edit（上一存活行行尾 → 文件尾）
  std::string p = "strip_test_overlap_eof.cpp";
  std::string injected = "int x = 1, y = 2;\n"
                         "std::cout << \"[obs] x=\" << x << std::endl;\n"
                         "std::cout << \"[obs] y=\" << y << std::endl;";
  auto es = stripObsEdits(injected);
  EXPECT_EQ(static_cast<int>(es.size()), 1);
  EXPECT_EQ(es[0].start.line, 1);
  EXPECT_EQ(es[0].start.col, 18);  // "int x = 1, y = 2;" 长 17 → 行尾 col 18
  EXPECT_EQ(es[0].end.line, 3);
  {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << injected;
  }
  auto r = applyEditsToFiles(p, es);
  EXPECT_TRUE(r.ok);
  EXPECT_EQ_STR(readRaw(p), "int x = 1, y = 2;");
  EXPECT_TRUE(stripObsEdits(readRaw(p)).empty());
  std::remove(p.c_str());
}

TEST_CASE(strip_connect_chain_keeps_each_trailing_code) {
  // 连续连接删除：每条锚定在前一条连接行的行尾（各自尾随代码都保留）
  std::string p = "strip_test_chain.cpp";
  std::string injected = "int a;\n"
                         "std::cout << \"[obs] a=\" << a << std::endl; int b;\n"
                         "std::cout << \"[obs] b=\" << b << std::endl; int c;\n"
                         "std::cout << \"[obs] c=\" << c << std::endl;\n";
  auto es = stripObsEdits(injected);
  EXPECT_EQ(static_cast<int>(es.size()), 3);
  {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << injected;
  }
  auto r = applyEditsToFiles(p, es);
  EXPECT_TRUE(r.ok);
  EXPECT_EQ_STR(readRaw(p), "int a; int b; int c;\n");
  std::remove(p.c_str());
}

TEST_CASE(strip_mixed_eol_restores_bytes) {
  // 混合行尾：逐行保留行尾符，strip 只删观测行
  std::string p = "strip_test_mixed_eol.cpp";
  std::string injected =
      "int a;\nstd::cout << \"[obs] a=\" << a << std::endl;\nint b;\r\n";
  {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << injected;
  }
  auto r = applyEditsToFiles(p, stripObsEdits(injected));
  EXPECT_TRUE(r.ok);
  EXPECT_EQ_STR(readRaw(p), "int a;\nint b;\r\n");
  std::remove(p.c_str());
}