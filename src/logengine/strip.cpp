#include "strip.h"

namespace logc {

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
    if (hasNl[i]) {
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