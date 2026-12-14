#pragma once
// AST 类型分类 → 观测表达式（引擎侧格式表）。
// 与 logengine/format_table（字符串近似，供无 AST 的路径/单测）不同，这里
// 直接按 QualType 的语义分类：内建类型/枚举/指针/函数指针/std::string 系/
// STL 容器，杜绝字符串启发式的误判（char16_t*、函数指针、名字含 char 的
// 自定义类型等）。容器生成 IIFE 内容打印表达式（需要 <sstream>，由引擎
// 负责补 include edit）。
#include <string>

#include "clang/AST/ASTContext.h"
#include "clang/AST/Type.h"

namespace logc {

struct AstFormat {
  bool streamable = false;  // expr 可直接作为 std::ostream << 的右操作数
  bool needsSstream =
      false;         // 生成表达式用到 std::ostringstream（需 <sstream>）
  std::string expr;  // 观测表达式（基于传入的访问表达式构造）
};

// 按 QualType 分类并生成观测表达式。varExpr 是变量/成员的访问表达式
// （如 "v" 或 "_v.field"）。depth 为容器嵌套深度：超过上限的元素回退
// 地址打印，避免表达式无限膨胀。不可流式时 streamable=false，由调用方
// 决定 operator<< 实查 / friend / 地址兜底。
AstFormat formatForQualType(clang::ASTContext &Ctx, clang::QualType type,
                            const std::string &varExpr, int depth = 0);

}  // namespace logc