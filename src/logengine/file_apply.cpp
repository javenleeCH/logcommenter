#include "file_apply.h"

#include <algorithm>
#include <fstream>
#include <map>

namespace logc {

namespace {

bool readFileBytes(const std::string &path, std::string *out,
                   std::string *err) {
  std::ifstream f(path, std::ios::binary);
  if (!f) {
    *err = "cannot open for read: " + path;
    return false;
  }
  out->assign((std::istreambuf_iterator<char>(f)),
              std::istreambuf_iterator<char>());
  if (f.bad()) {
    *err = "read failed: " + path;
    return false;
  }
  return true;
}

bool writeFileBytes(const std::string &path, const std::string &data,
                    std::string *err) {
  std::ofstream f(path, std::ios::binary | std::ios::trunc);
  if (!f) {
    *err = "cannot open for write: " + path;
    return false;
  }
  f.write(data.data(), static_cast<std::streamsize>(data.size()));
  if (!f) {
    *err = "write failed: " + path;
    return false;
  }
  return true;
}

// 一行 = 内容 + 原始行尾符。行尾符逐行保留：混合行尾（部分 LF、部分 CRLF）的
// 文件不被归一，无关行字节不变。
struct Line {
  std::string content;
  std::string term;  // "\n" / "\r\n" / ""（末行无换行）
};

// 切行（保留每行自己的行尾符）。文件以 \n 结尾时末尾会有一个空行（term 为空），
// 拼接时自然还原。孤立的 \r（老 Mac 风格、无 \n）留在 content 里原样保留。
void splitLines(const std::string &data, std::vector<Line> *lines) {
  lines->clear();
  size_t start = 0;
  for (size_t i = 0; i < data.size(); ++i) {
    if (data[i] != '\n') continue;
    size_t end = i;
    std::string term = "\n";
    if (end > start && data[end - 1] == '\r') {
      --end;
      term = "\r\n";
    }
    lines->push_back({data.substr(start, end - start), term});
    start = i + 1;
  }
  lines->push_back({data.substr(start), ""});
}

bool posLess(const Position &a, const Position &b) {
  return a.line < b.line || (a.line == b.line && a.col < b.col);
}

}  // namespace

WriteResult applyEditsToFiles(const std::string &file,
                              const std::vector<TextEdit> &edits) {
  WriteResult r;
  if (edits.empty()) {
    r.ok = true;
    return r;  // 无 edit：不动文件（幂等重跑的自然结果）
  }

  // 按 e.file 分组（空归主文件），保持首次出现顺序
  std::vector<std::string> order;
  std::map<std::string, std::vector<const TextEdit *>> groups;
  for (const TextEdit &e : edits) {
    std::string f = e.file.empty() ? file : e.file;
    if (groups.find(f) == groups.end()) order.push_back(f);
    groups[f].push_back(&e);
  }

  for (const std::string &path : order) {
    // 读取
    std::string data;
    std::string ioErr;
    if (!readFileBytes(path, &data, &ioErr)) {
      r.error = ioErr;
      return r;
    }
    // BOM 保留（行号/列号都从 BOM 之后的内容起算——BOM 在第 1 行第 1 列
    // 之前的说法不成立：clang 的 spelling column 会把 BOM 计入列偏移，
    // 但我们的插入点均来自 decl/语句位置，按无 BOM 处理并在写出时回加 BOM
    // 与 VSCode applyEdit 行为一致）
    std::string bom;
    if (data.size() >= 3 && (unsigned char)data[0] == 0xEF &&
        (unsigned char)data[1] == 0xBB && (unsigned char)data[2] == 0xBF) {
      bom = data.substr(0, 3);
      data = data.substr(3);
    }

    std::vector<Line> lines;
    splitLines(data, &lines);
    // 插入文本的换行风格跟随目标行；目标行是末行（无行尾符）时用文件里出现过
    // 的行尾风格，都没有则 LF。
    std::string defaultEol = "\n";
    for (const Line &l : lines) {
      if (!l.term.empty()) {
        defaultEol = l.term;
        break;
      }
    }

    std::vector<const TextEdit *> es = groups[path];
    // 重叠检测：区间 edit 必须互不重叠（纯插入 start==end 不算重叠，同一位置
    // 多条纯插入合法）。重叠的 edit 降序应用会让位置错位、静默丢代码——直接
    // 报错，不写坏文件。
    {
      std::vector<const TextEdit *> asc = es;
      std::stable_sort(asc.begin(), asc.end(),
                       [](const TextEdit *a, const TextEdit *b) {
                         return posLess(a->start, b->start);
                       });
      for (size_t i = 1; i < asc.size(); ++i) {
        if (posLess(asc[i]->start, asc[i - 1]->end)) {
          r.error = "overlapping edits: " + path + ":" +
                    std::to_string(asc[i]->start.line);
          return r;
        }
      }
    }
    // 按位置降序排序（位置大者先应用，行号不受先前插入影响）。同位置时保持
    // 引擎产出顺序的逆序，保证重复插入时后产出的在前面（与逐条 applyEdit 的
    // 最终布局一致）。
    std::stable_sort(es.begin(), es.end(),
                     [](const TextEdit *a, const TextEdit *b) {
                       if (a->start.line != b->start.line)
                         return a->start.line > b->start.line;
                       return a->start.col > b->start.col;
                     });

    for (const TextEdit *e : es) {
      const int sl = e->start.line, el = e->end.line;
      if (sl < 1 || el < sl || static_cast<size_t>(el) > lines.size()) {
        r.error =
            "edit position out of range: " + path + ":" + std::to_string(sl);
        return r;
      }
      const size_t si = static_cast<size_t>(sl) - 1;
      const size_t ei = static_cast<size_t>(el) - 1;
      // col 1-based 字节列；col=行长+1 → 行尾。多字节字符中间的列对不齐
      // 字符边界时回退（与插件 byteColToUtf16 的兜底一致），避免劈开
      // UTF-8 序列。start==end 退化为纯插入（left+right 即整行）；
      // start<end 为区间替换/删除（--strip 的整行删除）。
      auto clampCol = [](const std::string &line, int col) -> size_t {
        size_t c = static_cast<size_t>(col < 1 ? 1 : col);
        if (c > line.size() + 1) c = line.size() + 1;
        while (c > 1 && static_cast<unsigned char>(line[c - 1]) >= 0x80 &&
               static_cast<unsigned char>(line[c - 1]) < 0xC0) {
          --c;  // 落在多字节字符中间 → 回退到字符起始字节
        }
        return c;
      };
      const size_t scol = clampCol(lines[si].content, e->start.col);
      const size_t ecol = clampCol(lines[ei].content, e->end.col);
      const std::string left = lines[si].content.substr(0, scol - 1);
      const std::string right = lines[ei].content.substr(ecol - 1);
      // 注入文本中的 \n 必须真正换行（等价于多条独立插入）：text 按 \n
      // 拆成多行，行尾风格跟随目标行。区间删除（--strip）text 为空。
      const std::string &raw = e->text;
      std::vector<std::string> mid;
      {
        std::string cur;
        for (size_t i = 0; i < raw.size(); ++i) {
          char ch = raw[i];
          if (ch == '\n') {
            if (!cur.empty() && cur.back() == '\r') cur.pop_back();
            mid.push_back(cur);
            cur.clear();
          } else {
            cur += ch;
          }
        }
        mid.push_back(cur);  // 末段（不带换行）
      }
      // 行数组内替换：[si..ei] → left+mid[0], mid[1..n-2], mid[n-1]+right。
      // 行尾符：区间终点所在行（right 所属行）保留它自己的行尾符；text 拆出的
      // 新行用起点行的行尾风格（起点行是末行时用 defaultEol）。
      const std::string eol =
          lines[si].term.empty() ? defaultEol : lines[si].term;
      std::vector<Line> replacement;
      if (mid.size() == 1) {
        replacement.push_back({left + mid.front() + right, lines[ei].term});
      } else {
        replacement.push_back({left + mid.front(), eol});
        for (size_t i = 1; i + 1 < mid.size(); ++i)
          replacement.push_back({mid[i], eol});
        replacement.push_back({mid.back() + right, lines[ei].term});
      }
      lines.erase(lines.begin() + static_cast<long>(si),
                  lines.begin() + static_cast<long>(ei) + 1);
      lines.insert(lines.begin() + static_cast<long>(si), replacement.begin(),
                   replacement.end());
    }

    std::string out = bom;
    for (const Line &l : lines) {
      out += l.content;
      out += l.term;
    }
    if (!writeFileBytes(path, out, &ioErr)) {
      r.error = ioErr;
      return r;
    }
    ++r.filesWritten;
  }
  r.ok = true;
  return r;
}

}  // namespace logc
