#include "strip.h"

namespace logc {

namespace {

// 观测语句结束位置：标记之后首个深度 0 的 ';'（0-based 字节索引）。
// 跟踪字符串/字符字面量（含转义）、()[]{} 深度与 //、/* */ 注释——
// 容器 IIFE 的内层 ';' 在花括号内（深度>0）不会误判。找不到（被注释掉的
// 观测行 / 自动 include 行 / 语句跨行 / 异常模板）返回 npos，调用方退回
// 整行删除（旧行为）。
size_t obsStmtEnd(const std::string &s, size_t markerPos) {
  int depth = 0;
  bool inStr = false, inChar = false;
  for (size_t i = 0; i < s.size(); ++i) {
    char c = s[i];
    if (inStr) {
      if (c == '\\') ++i;
      else if (c == '"') inStr = false;
      continue;
    }
    if (inChar) {
      if (c == '\\') ++i;
      else if (c == '\'') inChar = false;
      continue;
    }
    if (c == '"') {
      inStr = true;
      continue;
    }
    if (c == '\'') {
      inChar = true;
      continue;
    }
    if (c == '/' && i + 1 < s.size()) {
      if (s[i + 1] == '/') return std::string::npos;  // 行注释：其后无语句结束
      if (s[i + 1] == '*') {
        size_t close = s.find("*/", i + 2);
        if (close == std::string::npos) return std::string::npos;
        i = close + 1;
        continue;
      }
    }
    if (c == '(' || c == '[' || c == '{') ++depth;
    else if (c == ')' || c == ']' || c == '}') --depth;
    else if (c == ';' && depth == 0 && i > markerPos) return i;
  }
  return std::string::npos;
}

}  // namespace

std::vector<TextEdit> stripObsEdits(const std::string &data) {
  // 切行：内容去掉行尾 \r（坐标按无 \r 字节列，与 file_apply 的行模型一致），
  // 记录每行是否以 \n 结尾（末行可能无换行）。
  std::vector<std::string> lines;
  std::vector<bool> hasNl;
  {
    std::string cur;
    for (char c : data) {
      if (c == '\n') {
        if (!cur.empty() && cur.back() == '\r') cur.pop_back();
        lines.push_back(cur);
        hasNl.push_back(true);
        cur.clear();
      } else {
        cur += c;
      }
    }
    lines.push_back(cur);
    hasNl.push_back(false);
  }

  std::vector<TextEdit> edits;
  for (size_t i = 0; i < lines.size(); ++i) {
    // 观测标记约定：字符串字面量以 "[obs] 开头（含被 // 注释掉的观测行）；
    // 或引擎自动补的 include 行（带 // [obs-auto] 标记，见 addHeaderInclude）
    // ——两类都整行删除，保证 inject→strip 字节级还原。
    if (lines[i].find("\"[obs]") == std::string::npos &&
        lines[i].find("// [obs-auto]") == std::string::npos)
      continue;
    const int L = static_cast<int>(i) + 1;
    TextEdit e;
    e.text = "";
    // 同行尾随代码：注入点落在 ';' 后、同行后续代码之前时，后续代码被带到
    // 观测行上（如 "log; int y;"）。整行删除会丢原代码——改为删"上一行行尾
    // → 观测语句结束"，把尾随代码拼回上一行，inject→strip 仍字节级还原。
    // 被注释掉的观测行 / 自动 include 行找不到语句结束，保持整行删除。
    size_t markerPos = lines[i].find("\"[obs]");
    size_t semi = markerPos == std::string::npos
                      ? std::string::npos
                      : obsStmtEnd(lines[i], markerPos);
    bool trailingCode =
        semi != std::string::npos &&
        lines[i].find_first_not_of(" \t", semi + 1) != std::string::npos;
    if (trailingCode) {
      e.start = L > 1
                    ? Position{L - 1, static_cast<int>(lines[i - 1].size()) + 1}
                    : Position{1, 1};
      e.end = {L, static_cast<int>(semi) + 2};  // ';' 之后（1-based 列）
    } else if (hasNl[i]) {
      e.start = {L, 1};
      e.end = {L + 1, 1};
    } else if (L > 1) {
      // 末行无换行：连同上一行的换行符一起删，避免留下空尾行
      e.start = {L - 1, static_cast<int>(lines[i - 1].size()) + 1};
      e.end = {L, static_cast<int>(lines[i].size()) + 1};
    } else {
      e.start = {1, 1};
      e.end = {1, static_cast<int>(lines[i].size()) + 1};
    }
    edits.push_back(e);
  }
  return edits;
}

}  // namespace logc