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

// 成员级展开（不改头文件、不注入 friend）：不可流式的自定义类型若是有完整
// 定义的 class/struct（非 union），生成 IIFE 逐个打印 public 非静态数据成员：
//   [&]{ const auto& _mo = <expr>; std::ostringstream _mos;
//        _mos << "{a: " << _mo.a << ", b: " << <b 的分类表达式> << "}";
//        return _mos.str(); }()
// 成员逐个按 formatForQualType 分类（容器成员展开为内容打印）；不可流式的成员
// 打印地址（数组打首元素地址，char[N] 可能未终止不按 C 串读），位域取不了地址
// 则跳过该成员。只取 public：注入点不一定在类作用域内。
// 无 public 成员、成员超过上限（16）或类型不是 record 时返回 false，由调用方
// 走地址兜底。成功时 out->streamable=true、out->needsSstream=true。
bool memberExpansionForQualType(clang::ASTContext &Ctx, clang::QualType type,
                                const std::string &expr, AstFormat *out);

}  // namespace logc