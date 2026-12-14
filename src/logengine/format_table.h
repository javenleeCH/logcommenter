#pragma once
// 观测格式表：类型字符串规整与观测模板渲染。不依赖 Clang，可独立单测。
// 类型 → 打印表达式的判定在 AST 侧（src/clang/type_format.*，QualType 语义），
// 这里只保留 operator<< 实查用到的类型规整与 --template 渲染。
#include <string>

namespace logc {

// 规整 QualType 字符串：去掉 const/volatile/引用/前导空格，返回核心类型片段
std::string simplifyType(const std::string &qualType);

// 渲染观测日志模板（--template）：单趟替换 {var}/{expr}/{type} 占位符
// （不递归替换，expr 内的花括号原样保留）。markerOut 非空时写入幂等探测
// 标记 = 渲染结果中首个 {expr} 之前的前缀；模板无 {expr} 时为整行渲染结果。
// 约定：模板应保留 "[obs] 字面量前缀（strip/幂等共用该标记约定）。
std::string renderObsTemplate(const std::string &tmpl, const std::string &var,
                              const std::string &expr, const std::string &type,
                              std::string *markerOut = nullptr);

}  // namespace logc
