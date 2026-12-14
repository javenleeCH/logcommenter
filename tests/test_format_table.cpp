#include "test_framework.h"
#include "logengine/format_table.h"

using namespace logc;

// ---- simplifyType（operator<< 实查的类型规整）----

TEST_CASE(simplify_strips_cvref) {
  EXPECT_EQ_STR(simplifyType("const int"), "int");
  EXPECT_EQ_STR(simplifyType("const volatile double &"), "double");
  EXPECT_EQ_STR(simplifyType("struct Foo"), "Foo");
}

TEST_CASE(simplify_strips_pointer_star) {
  // const 与 * 都被去掉，只留核心类型片段
  EXPECT_EQ_STR(simplifyType("const char *"), "char");
  EXPECT_EQ_STR(simplifyType("MyClass *"), "MyClass");
}

TEST_CASE(simplify_keeps_embedded_tokens) {
  // constify / classify 等只是含 const / class 子串，不是独立 token，不得删
  EXPECT_EQ_STR(simplifyType("constify"), "constify");
  EXPECT_EQ_STR(simplifyType("classify"), "classify");
}

TEST_CASE(simplify_collapses_whitespace) {
  EXPECT_EQ_STR(simplifyType("  std::string   const  "), "std::string");
}

// ---- renderObsTemplate（--template）----

TEST_CASE(template_render_substitution) {
  std::string marker;
  std::string line = renderObsTemplate(
      "std::cerr << \"[obs] {var}=\" << {expr} << \" ({type})\" << std::endl;",
      "x", "x", "int", &marker);
  EXPECT_EQ_STR(line,
                "std::cerr << \"[obs] x=\" << x << \" (int)\" << std::endl;");
  // 幂等标记 = 首个 {expr} 之前的完整前缀（含其后的 " << "）
  EXPECT_EQ_STR(marker, "std::cerr << \"[obs] x=\" << ");
}

TEST_CASE(template_render_expr_braces_not_rescanned) {
  // {expr} 内容里的花括号原样保留，不被二次替换
  std::string expr =
      "[]{ std::ostringstream o; o << \"{\"; return o.str(); }()";
  std::string line = renderObsTemplate("log({expr});", "v", expr, "T", nullptr);
  EXPECT_EQ_STR(line, "log(" + expr + ");");
}

TEST_CASE(template_render_no_expr_marker_whole_line) {
  std::string marker;
  std::string line = renderObsTemplate("SPDLOG_INFO(\"[obs] {var} hit\");", "n",
                                       "n", "int", &marker);
  EXPECT_EQ_STR(line, "SPDLOG_INFO(\"[obs] n hit\");");
  EXPECT_EQ_STR(marker, line);
}

TEST_CASE(template_render_unknown_placeholder_kept) {
  std::string line =
      renderObsTemplate("f({var}, {nope});", "a", "a", "int", nullptr);
  EXPECT_EQ_STR(line, "f(a, {nope});");
}
