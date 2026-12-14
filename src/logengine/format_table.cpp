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
      auto is_sep = [](char c) {
        return !std::isalnum((unsigned char)c) && c != '_';
      };
      bool left_ok = pos == 0 || is_sep(s[pos - 1]);
      bool right_ok =
          pos + needle.size() == s.size() || is_sep(s[pos + needle.size()]);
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
  out.erase(
      std::remove_if(out.begin(), out.end(), [](char c) { return c == '*'; }),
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
