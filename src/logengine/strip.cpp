#include "strip.h"

#include <algorithm>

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

enum class Kind {
  kKeep,     // 不删
  kWhole,    // 整行删除（含行尾符）
  kConnect,  // 连接删除：上一存活行行尾 → 观测语句结束，尾随代码拼回上一行
  kEof,      // 末行无换行：上一存活行行尾 → 文件尾，不留空尾行
};

struct Range {
  size_t b, e;  // data 的字节偏移区间 [b, e)
};

}  // namespace

std::vector<TextEdit> stripObsEdits(const std::string &data) {
  // 切行：记录每行内容的字节区间 [start, end)（end 不含行尾符）与是否带换行
  // （末行可能无换行）。坐标按无 \r 的字节列，与 file_apply 的行模型一致。
  struct LineInfo {
    size_t start, end;
    bool hasNl;
  };
  std::vector<std::string> lines;
  std::vector<LineInfo> info;
  {
    size_t lineStart = 0;
    for (size_t i = 0; i < data.size(); ++i) {
      if (data[i] != '\n') continue;
      size_t end = i;
      if (end > lineStart && data[end - 1] == '\r') --end;
      lines.push_back(data.substr(lineStart, end - lineStart));
      info.push_back({lineStart, end, true});
      lineStart = i + 1;
    }
    lines.push_back(data.substr(lineStart));
    info.push_back({lineStart, data.size(), false});
  }
  const size_t n = lines.size();

  // 第一遍：分类。观测标记约定：字符串字面量以 "[obs] 开头（含被 // 注释掉的
  // 观测行）；引擎自动补的 include 行（带 // [obs-auto] 标记）；friend 注入的
  // 声明/定义行（带 // [obs-friend] 标记）——三类都删除，保证 inject→strip
  // 字节级还原（friend 注入可撤销）。
  std::vector<Kind> kinds(n, Kind::kKeep);
  std::vector<size_t> cuts(n, 0);  // kConnect：语句结束（';' 之后）的行内偏移
  for (size_t i = 0; i < n; ++i) {
    if (lines[i].find("\"[obs]") == std::string::npos &&
        lines[i].find("// [obs-auto]") == std::string::npos &&
        lines[i].find("// [obs-friend]") == std::string::npos)
      continue;
    // 同行尾随代码：注入点落在 ';' 后、同行后续代码之前时，后续代码被带到
    // 观测行上（如 "log; int y;"）。整行删除会丢原代码——改为连接删除。
    // 被注释掉的观测行 / 自动 include 行找不到语句结束，保持整行删除。
    size_t markerPos = lines[i].find("\"[obs]");
    size_t semi = markerPos == std::string::npos
                      ? std::string::npos
                      : obsStmtEnd(lines[i], markerPos);
    bool trailingCode =
        semi != std::string::npos &&
        lines[i].find_first_not_of(" \t", semi + 1) != std::string::npos;
    if (trailingCode) {
      kinds[i] = Kind::kConnect;
      cuts[i] = semi + 1;
    } else if (info[i].hasNl) {
      kinds[i] = Kind::kWhole;
    } else {
      kinds[i] = Kind::kEof;
    }
  }

  // 第二遍：转成字节偏移区间。
  std::vector<Range> ranges;
  for (size_t i = 0; i < n; ++i) {
    if (kinds[i] == Kind::kKeep) continue;
    if (kinds[i] == Kind::kWhole) {
      size_t next = (i + 1 < n) ? info[i + 1].start : data.size();
      ranges.push_back({info[i].start, next});
      continue;
    }
    // 合并类（连接删除 / 末行无换行）从"前一条存活行"的行尾删起。存活 = 未删
    // 或连接删除（尾随代码保留）。中间的行若整行被删，锚点必须越过它们——否则
    // 两条 edit 重叠：apply 降序应用后行号越界（整批失败）或尾随代码随上一行
    // 一起丢失。
    size_t b = 0;
    for (size_t j = i; j-- > 0;) {
      if (kinds[j] == Kind::kKeep || kinds[j] == Kind::kConnect) {
        b = info[j].end;
        break;
      }
    }
    size_t e =
        kinds[i] == Kind::kConnect ? info[i].start + cuts[i] : data.size();
    ranges.push_back({b, e});
  }

  // 合并重叠区间（相邻但不重叠的保持独立：一行一条 edit，与既有协议形态一致）。
  std::sort(ranges.begin(), ranges.end(),
            [](const Range &x, const Range &y) { return x.b < y.b; });
  std::vector<Range> merged;
  for (const Range &r : ranges) {
    if (!merged.empty() && r.b < merged.back().e) {
      merged.back().e = std::max(merged.back().e, r.e);
    } else {
      merged.push_back(r);
    }
  }

  // 字节偏移 → 1-based (line, col)；col = 行内容字节长 + 1 表示行尾。
  auto toPos = [&](size_t off) -> Position {
    for (size_t i = 0; i < n; ++i) {
      if (off <= info[i].end)
        return Position{static_cast<int>(i) + 1,
                        static_cast<int>(off - info[i].start) + 1};
      if (i + 1 < n && off < info[i + 1].start)
        return Position{static_cast<int>(i) + 2, 1};  // 行尾符内部 → 下一行行首
    }
    return Position{static_cast<int>(n),
                    static_cast<int>(info[n - 1].end - info[n - 1].start) + 1};
  };

  std::vector<TextEdit> edits;
  for (const Range &r : merged) {
    TextEdit e;
    e.text = "";
    e.start = toPos(r.b);
    e.end = toPos(r.e);
    edits.push_back(e);
  }
  return edits;
}

}  // namespace logc
