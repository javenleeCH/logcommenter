#include "format_table.h"

#include <algorithm>
#include <cctype>

namespace logc {

std::string simplifyType(const std::string &qualType) {
  std::string s = qualType;
  // 逐 token 去除 const/volatile/引用/struct/class 等修饰，保留核心类型
  const char *tokens[] = {"const", "volatile", "struct", "class", "&", "&&"};
  for (const char *tok : tokens) {
    std::string needle(tok);
    size_t pos = 0;
    while ((pos = s.find(needle, pos)) != std::string::npos) {
      // 仅在独立 token（两侧非字母数字下划线）时删除，避免误删子串
      auto is_sep = [](char c) { return !std::isalnum((unsigned char)c) && c != '_'; };
      bool left_ok = pos == 0 || is_sep(s[pos - 1]);
      bool right_ok = pos + needle.size() == s.size() ||
                      is_sep(s[pos + needle.size()]);
      if (left_ok && right_ok) {
        s.erase(pos, needle.size());
      } else {
        ++pos;
      }
    }
  }
  // 压缩多余空白
  std::string out;
  bool in_ws = false;
  for (char c : s) {
    if (std::isspace((unsigned char)c)) {
      in_ws = true;
    } else {
      if (in_ws && !out.empty()) out += ' ';
      out += c;
      in_ws = false;
    }
  }
  // 去掉残留的 * （指针保留其后的类型主体），本函数只用于类型识别
  out.erase(std::remove_if(out.begin(), out.end(),
                           [](char c) { return c == '*'; }),
            out.end());
  // 再次压缩
  std::string trimmed;
  bool ws = false;
  for (char c : out) {
    if (std::isspace((unsigned char)c)) {
      ws = true;
    } else {
      if (ws && !trimmed.empty()) trimmed += ' ';
      trimmed += c;
      ws = false;
    }
  }
  return trimmed;
}

bool isPrimitiveStreamable(const std::string &simplified) {
  // 基础数值 + 固定宽度整数（<cstdint>）+ C++ 扩展字符类型
  static const char *prims[] = {
      // ---- 传统基础类型 ----
      "int",   "long",  "short",  "float",  "double", "char",
      "bool",  "size_t", "unsigned", "signed", "unsigned int",
      "unsigned long", "long long", "unsigned long long", "wchar_t", "auto",
      // ---- 固定宽度有符号整数 (<cstdint>) ----
      "int8_t",  "int16_t",  "int32_t",  "int64_t",
      "int_fast8_t",  "int_fast16_t",  "int_fast32_t",  "int_fast64_t",
      "int_least8_t",  "int_least16_t",  "int_least32_t",  "int_least64_t",
      "intmax_t",
      // ---- 固定宽度无符号整数 (<cstdint>) ----
      "uint8_t",  "uint16_t",  "uint32_t",  "uint64_t",
      "uint_fast8_t",  "uint_fast16_t",  "uint_fast32_t",  "uint_fast64_t",
      "uint_least8_t",  "uint_least16_t",  "uint_least32_t",  "uint_least64_t",
      "uintmax_t",
      // ---- 指针宽度整数 ----
      "intptr_t", "uintptr_t",
      // ---- C++20 扩展字符类型 ----
      "char8_t", "char16_t", "char32_t",
      // ---- 常见 POSIX / 平台扩展 ----
      "ssize_t", "ptrdiff_t"};
  for (const char *p : prims) {
    if (simplified == p) return true;
  }
  // 字符 / 字符串指针
  if (simplified == "char *" || simplified == "const char *" ||
      simplified == "char *" || simplified == "const char*" ||
      simplified.find("char") != std::string::npos &&
          simplified.find("*") != std::string::npos) {
    return true;
  }
  // std::string 系
  if (simplified.find("std::string") != std::string::npos ||
      simplified.find("std::basic_string") != std::string::npos) {
    return true;
  }
  return false;
}

ObsFormat formatForType(const std::string &qualType, const std::string &var) {
  std::string simp = simplifyType(qualType);
  ObsFormat f;
  if (isPrimitiveStreamable(simp)) {
    f.streamable = true;
    // bool 可读化
    if (simp == "bool") {
      f.expr = "(" + var + " ? \"true\" : \"false\")";
    } else {
      f.expr = var;
    }
    return f;
  }
  // 指针（非 char*）：打印地址
  if (qualType.find('*') != std::string::npos &&
      qualType.find("char") == std::string::npos) {
    f.streamable = true;
    f.expr = var;
    return f;
  }
  // 其余（对象等）：不可直接流式打印，交由上层处理
  f.streamable = false;
  return f;
}

std::string renderObsTemplate(const std::string &tmpl, const std::string &var,
                              const std::string &expr, const std::string &type,
                              std::string *markerOut) {
  std::string out;
  out.reserve(tmpl.size() + expr.size());
  bool markerSet = false;
  for (size_t i = 0; i < tmpl.size();) {
    if (tmpl.compare(i, 5, "{var}") == 0) {
      out += var;
      i += 5;
    } else if (tmpl.compare(i, 6, "{expr}") == 0) {
      if (markerOut && !markerSet) {
        *markerOut = out;  // 首个 {expr} 之前的前缀作幂等标记
        markerSet = true;
      }
      out += expr;
      i += 6;
    } else if (tmpl.compare(i, 6, "{type}") == 0) {
      out += type;
      i += 6;
    } else {
      out += tmpl[i];
      ++i;
    }
  }
  if (markerOut && !markerSet) *markerOut = out;
  return out;
}

}  // namespace logc
