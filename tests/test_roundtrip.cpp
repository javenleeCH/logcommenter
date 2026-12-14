// 随机化往返（property）测试：注入观测日志 → --strip → 字节级还原。
//
// 核心承诺（AGENTS.md）：--inject 注入的观测日志经 --strip 移除后，文件字节与
// 注入前完全一致；再 strip 一次产出 0 个 edit（幂等）。test_strip / test_file_apply
// 只有固定 fixture，这里用固定种子的伪随机生成器批量产出"引擎形态"的注入结果，
// 走与 `--strip --write` 相同的落盘路径（stripObsEdits → applyEditsToFiles）。
//
// 生成器不直接拼"注入后文本"，而是模拟引擎产出 TextEdit，再用 applyEditsToFiles
// 落盘得到注入后字节——与 `--inject --write` 完全同路，行尾风格 / BOM 也由同一
// 套逻辑处理。模拟的引擎形态（src/clang/engine_match.cpp）：
//   - 变量观测：text = "\n" + 插入点所在行缩进 + 观测语句；插入点 = 声明语句
//     ';' 之后，再做行尾收敛（skipTrailingCommentAndSpace：行尾空白 / 注释留在
//     原行，块注释可跨行；后面是真实代码则保持 ';' 之后的旧插入点，同行后续
//     代码被带到观测行，由 strip 连接删除拼回）。
//   - 观测语句：内置模板 / 地址兜底 / 容器 IIFE（type_format.cpp 同形，内层 ';'
//     在花括号内）/ 自定义模板（单语句单行）。
//   - for 头部声明、形参：插到复合语句体 '{' 之后（同样做行尾收敛）。
//   - 整行兜底（position 未命中变量）：text = 缩进 + 观测语句 + "\n"，插在行首。
//   - 自动 include：头 include 块缺 <sstream>/<iostream> 时在最后一条 include
//     行尾补 `// [obs-auto]` 行；没有 include 则插到 (1,1)（addHeaderInclude）。
//   - 被注释掉的观测行：用户把独立成行的观测行注释掉（strip 仍整行删除还原）。
//
// 覆盖形态见 Coverage（最后断言每种形态都真的出现过）。可复现：种子固定为
// 1..kSampleCount，自实现 splitmix64（不依赖 <random> 的分布实现，跨平台同种子
// 同样本）；失败时打印种子与样本，设环境变量 LOGC_RT_SEED=<n> 可只跑某个种子。
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

#include "test_framework.h"
#include "logengine/file_apply.h"
#include "logengine/strip.h"

using namespace logc;

namespace {

const char *const kTmpPath = "roundtrip_test_sample.cpp";
const int kSampleCount = 500;

// ---------- 文件 IO（与 --strip --write 同一落盘路径） ----------

void writeRaw(const std::string &path, const std::string &data) {
  std::ofstream f(path, std::ios::binary | std::ios::trunc);
  f.write(data.data(), static_cast<std::streamsize>(data.size()));
}

std::string readRaw(const std::string &path) {
  std::ifstream f(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(f)),
                     std::istreambuf_iterator<char>());
}

// runStripOps（src/clang/ops.cpp）的 BOM 处理：坐标从 BOM 之后起算。
std::string stripBom(const std::string &data) {
  if (data.size() >= 3 && static_cast<unsigned char>(data[0]) == 0xEF &&
      static_cast<unsigned char>(data[1]) == 0xBB &&
      static_cast<unsigned char>(data[2]) == 0xBF)
    return data.substr(3);
  return data;
}

bool hasMarker(const std::string &line) {
  return line.find("\"[obs]") != std::string::npos ||
         line.find("// [obs-auto]") != std::string::npos;
}

int countMarkerLines(const std::string &data) {
  int n = 0;
  std::string cur;
  for (char c : data) {
    if (c == '\n') {
      if (hasMarker(cur)) ++n;
      cur.clear();
    } else {
      cur += c;
    }
  }
  if (hasMarker(cur)) ++n;
  return n;
}

bool lastLineIsObsNoNewline(const std::string &data) {
  if (data.empty() || data.back() == '\n') return false;
  const size_t nl = data.rfind('\n');
  return hasMarker(data.substr(nl == std::string::npos ? 0 : nl + 1));
}

bool hasNonAscii(const std::string &data) {
  for (unsigned char c : data)
    if (c >= 0x80) return true;
  return false;
}

std::string indentOf(const std::string &line) {
  std::string ind;
  for (char c : line) {
    if (c != ' ' && c != '\t') break;
    ind += c;
  }
  return ind;
}

// 打印用：控制字符转义（CRLF / Tab 可见），换行处真换行便于逐行比对。
std::string visible(const std::string &s) {
  std::string out;
  for (unsigned char c : s) {
    if (c == '\r') {
      out += "\\r";
    } else if (c == '\n') {
      out += "\\n\n";
    } else if (c == '\t') {
      out += "\\t";
    } else if (c < 0x20 || c == 0x7F) {
      char buf[8];
      std::snprintf(buf, sizeof buf, "\\x%02X", c);
      out += buf;
    } else {
      out += static_cast<char>(c);
    }
  }
  return out;
}

void dumpText(const char *label, const std::string &s) {
  std::printf("  %s (%zu bytes):\n", label, s.size());
  std::string line;
  for (char c : visible(s)) {
    line += c;
    if (c == '\n') {
      std::printf("  | %s", line.c_str());
      line.clear();
    }
  }
  if (!line.empty()) std::printf("  | %s\n", line.c_str());
}

// ---------- 伪随机（固定种子，跨平台可复现） ----------

struct Rng {
  uint64_t state;
  explicit Rng(uint64_t seed) : state(seed) {}
  uint64_t next() {  // splitmix64
    uint64_t z = (state += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }
  int below(int n) {
    return static_cast<int>(next() % static_cast<uint64_t>(n));
  }
  bool chance(int percent) { return below(100) < percent; }
};

template <class T, size_t N> const T &pick(Rng &r, const T (&arr)[N]) {
  return arr[r.below(static_cast<int>(N))];
}

// ---------- 形态覆盖计数 ----------

struct Coverage {
  int samples = 0;
  int lf = 0, crlf = 0, bom = 0, noFinalNewline = 0;
  int utf8 = 0, tabIndent = 0;
  int trailingLineComment = 0;   // 声明行带 // 行尾注释
  int trailingBlockComment = 0;  // 声明行带 /* */ 行尾注释
  int multiStmt = 0;             // 同行多条语句
  int join = 0;                  // 连接删除（观测行后跟真实代码）
  int joinChain = 0;             // 同一行连续多条连接删除
  int iife = 0;                  // 容器 IIFE 观测语句
  int commented = 0;             // 被注释掉的观测行
  int autoInclude = 0;           // // [obs-auto] 自动 include 行
  int wholeLineFallback = 0;     // 整行兜底观测行
  int obsLastLineNoNewline = 0;  // 末行无换行且末行是观测行
  int customTemplate = 0;        // 自定义模板（单语句单行）
  int forLoop = 0;               // for 头部声明（插到 '{' 之后）
  int paramInsert = 0;           // 形参观测（插到函数体 '{' 之后）
  int multilineDecl = 0;         // 跨行声明
};

// ---------- 样本模型与生成器 ----------

struct Sample {
  std::string orig;              // 原始源码字节（含可选 BOM）
  std::vector<TextEdit> inject;  // 模拟引擎产出的注入 edit（原始坐标）
  int obsLines = 0;              // 注入后应出现的观测行数
  std::string tags;              // 形态标签（失败时打印）
};

struct PendingEdit {
  size_t line;  // 0-based 行号（原始坐标）
  size_t col;   // 1-based 字节列（原始坐标）
  std::string text;
};

enum ObsKind { kStream, kAddr, kIifeVec, kIifeMap, kIifeNested, kTmpl };

struct Stmt {
  std::string code;  // 声明语句（含结尾 ';'）
  std::string var;   // 变量名
  ObsKind kind = kStream;
};

// 可观测语句（原始坐标）。样本必须至少有一条注入：全部语句都恰好没被选中
// 观测时，从这里补一条。
struct Candidate {
  size_t line;
  size_t stmtEnd;
  Stmt stmt;
};

struct Gen {
  Rng rng;
  Coverage *cov = nullptr;
  std::vector<std::string> lines;
  std::vector<PendingEdit> edits;
  std::vector<Candidate> candidates;
  int obsLines = 0;
  int nextId = 0;
  bool fallbackMode = false;  // 整行兜底模式（本趟无变量注入）
  bool usesSstream = false;
  bool joinOnLine = false;  // 本行已产生过连接删除

  Gen(uint64_t seed, Coverage *c) : rng(seed), cov(c) {}

  size_t addLine(const std::string &text) {
    lines.push_back(text);
    return lines.size() - 1;
  }
};

Stmt varOnly(const std::string &v) {
  Stmt s;
  s.var = v;
  return s;
}

Stmt makeDecl(Gen &g) {
  Stmt s;
  s.var = "v" + std::to_string(g.nextId++);
  const std::string &v = s.var;
  const std::string n = std::to_string(g.rng.below(100));
  switch (g.rng.below(16)) {
    case 0: s.code = "int " + v + " = " + n + ";"; break;
    case 1: s.code = "double " + v + " = " + n + ".5;"; break;
    case 2: s.code = "std::string " + v + " = \"s" + n + "\";"; break;
    case 3: s.code = "std::string " + v + " = \"a;b { c }\";"; break;
    case 4: s.code = "std::string " + v + " = \"q\\\"x;\";"; break;
    case 5: s.code = "char " + v + " = ';';"; break;
    case 6: s.code = "char " + v + " = '\\'';"; break;
    case 7:
      s.code = "std::vector<int> " + v + "{" + n + ", 2, 3};";
      s.kind = kIifeVec;
      break;
    case 8:
      s.code = "std::map<int, std::string> " + v + "{{1, \"a\"}, {2, \"b\"}};";
      s.kind = kIifeMap;
      break;
    case 9:
      s.code = "std::vector<std::vector<int>> " + v + "{{1}, {2, 3}};";
      s.kind = kIifeNested;
      break;
    case 10:
      s.code = "Widget " + v + ";";
      s.kind = kAddr;
      break;
    case 11: s.code = "int " + v + "[] = {1, 2, 3};"; break;
    case 12: s.code = "auto " + v + " = f(" + n + ", 2);"; break;
    case 13: s.code = "bool " + v + " = (" + n + " < 50) && ok;"; break;
    case 14: s.code = "std::string " + v + " = \"变量" + n + "\";"; break;
    default: s.code = "const char* " + v + " = \"p->q\";"; break;
  }
  if (s.kind == kStream && g.rng.chance(20)) s.kind = kTmpl;
  return s;
}

// 引擎产出的观测语句。容器 IIFE 与 type_format.cpp 同形（单行，内层 ';' 在
// 花括号内）；自定义模板都保留 "[obs] 字面量前缀，并故意塞入 ; { } // /* ' 等
// 字符检验 obsStmtEnd 的字面量 / 注释状态跟踪。
std::string obsStmt(Gen &g, const Stmt &s) {
  const std::string &v = s.var;
  switch (s.kind) {
    case kAddr:
      return "std::cout << \"[obs] " + v + " (ptr)=\" << (const void*)&" + v +
             " << \" type=Widget\" << std::endl;";
    case kIifeVec:
    case kIifeMap:
    case kIifeNested: {
      g.usesSstream = true;
      ++g.cov->iife;
      std::string body = "os << e;";
      if (s.kind == kIifeMap) body = "os << e.first << \": \" << e.second;";
      if (s.kind == kIifeNested)
        body = "os << [&]{ std::ostringstream os2; os2 << e; return os2.str(); "
               "}();";
      return "std::cout << \"[obs] " + v +
             "=\" << [&]{ std::ostringstream os; os << \"[\"; bool first = "
             "true; for (const auto& e : " +
             v + ") { if (!first) os << \", \"; first = false; " + body +
             " } os << \"]\"; return os.str(); }() << std::endl;";
    }
    case kTmpl: {
      ++g.cov->customTemplate;
      static const char *const kTemplates[] = {
          "spdlog::info(\"[obs] {v}=;{};\", {v});",
          "LOG(\"[obs] {v}=//\", {v});",
          "LOG(\"[obs] {v}=/*\", {v});",
          "LOG(\"[obs] {v}={ {v} }\", {v});",
          "LOG(\"[obs] {v}='\", {v});",
          "LOG(\"[obs] {v}=don't\", {v});",
          "LOG(\"[obs] {v}=\\\"\", {v});",
          "LOG(\"[obs] {v}=\", {v}, ';');",
          "LOG(\"[obs] 变量{v}=\", {v});",
          "LOG(\"[obs] {v}=\", {v}, R\"(;)\");",
      };
      const std::string &t = pick(g.rng, kTemplates);
      std::string out;
      for (size_t i = 0; i < t.size(); ++i) {
        if (t[i] == '{' && i + 2 < t.size() && t[i + 1] == 'v' &&
            t[i + 2] == '}') {
          out += v;
          i += 2;
        } else {
          out += t[i];
        }
      }
      return out;
    }
    case kStream:
    default:
      return "std::cout << \"[obs] " + v + "=\" << " + v + " << std::endl;";
  }
}

// skipTrailingCommentAndSpace 的行内版本：stmtEnd = 语句结束后的字节偏移。
// 该行剩余部分只有空白 / 注释时收敛到行尾；后面是真实代码（或块注释未闭合）
// 时保持原插入点。返回插入点的 0-based 字节偏移。
size_t converge(const std::string &line, size_t stmtEnd) {
  size_t p = stmtEnd;
  while (p < line.size()) {
    const char c = line[p];
    if (c == ' ' || c == '\t') {
      ++p;
      continue;
    }
    if (c == '/' && p + 1 < line.size()) {
      if (line[p + 1] == '/') return line.size();
      if (line[p + 1] == '*') {
        const size_t close = line.find("*/", p + 2);
        if (close == std::string::npos) return stmtEnd;
        p = close + 2;
        continue;
      }
    }
    return stmtEnd;  // 真实代码：保持旧插入点
  }
  return line.size();
}

// 模拟引擎对一条语句的注入（插入点 = stmtEnd 经行尾收敛后的位置）。
void observe(Gen &g, size_t lineIdx, const std::string &line, size_t stmtEnd,
             const Stmt &s) {
  const std::string indent = indentOf(line);
  const std::string obs = obsStmt(g, s);
  const size_t pos = converge(line, stmtEnd);
  std::string text = "\n" + indent + obs;
  if (pos == line.size()) {
    // 独立成行：用户可能把这行观测注释掉（strip 仍整行删除还原）
    if (g.rng.chance(12)) {
      text = "\n" + indent + "// " + obs;
      ++g.cov->commented;
    }
  } else {
    ++g.cov->join;
    if (g.joinOnLine) ++g.cov->joinChain;
    g.joinOnLine = true;
  }
  g.edits.push_back({lineIdx, pos + 1, text});
  ++g.obsLines;
}

std::string pickSep(Gen &g) {
  static const char *const kSeps[] = {
      " ", " ", " ", " ", " ", "", "  ", "\t", " /* mid */ ", " /* 中间 */ ",
  };
  return pick(g.rng, kSeps);
}

std::string pickTrailing(Gen &g) {
  static const char *const kTrailing[] = {
      "",
      "",
      "",
      "",
      "",
      "",
      "",
      "",
      " ",
      "  ",
      "\t",
      " // keep-me",
      " // keep-me",
      " // 行尾注释",
      " // 行尾注释",
      " /* keep */",
      " /* keep */",
      " /* 块注释 */  ",
      " // note  ",
  };
  return pick(g.rng, kTrailing);
}

// 一行代码：1~3 条声明语句（同行多语句）+ 语句间分隔 + 行尾空白 / 注释。
void addCodeLine(Gen &g, const std::string &indent, bool forceFirst) {
  const int count = g.rng.chance(30) ? 2 + g.rng.below(2) : 1;
  std::vector<Stmt> stmts;
  std::vector<size_t> ends;
  std::string line = indent;
  for (int i = 0; i < count; ++i) {
    if (i > 0) line += pickSep(g);
    stmts.push_back(makeDecl(g));
    line += stmts.back().code;
    ends.push_back(line.size());
  }
  const std::string trailing = pickTrailing(g);
  line += trailing;
  const size_t idx = g.addLine(line);
  if (count > 1) ++g.cov->multiStmt;
  if (trailing.find("//") != std::string::npos) ++g.cov->trailingLineComment;
  if (trailing.find("/*") != std::string::npos) ++g.cov->trailingBlockComment;
  g.joinOnLine = false;
  if (g.fallbackMode) return;
  for (int i = 0; i < count; ++i) {
    g.candidates.push_back({idx, ends[i], stmts[i]});
    const bool observed = (forceFirst && i == 0) || g.rng.chance(55);
    if (observed) observe(g, idx, line, ends[i], stmts[i]);
  }
}

void addNoiseLine(Gen &g, const std::string &indent);

// for 头部声明：观测插到复合语句体 '{' 之后（单行循环体 → 连接删除）。
void addForBlock(Gen &g, const std::string &indent) {
  const std::string v = "i" + std::to_string(g.nextId++);
  ++g.cov->forLoop;
  const bool observeIt = !g.fallbackMode && g.rng.chance(70);
  if (g.rng.chance(40)) {
    const std::string line = indent + "for (int " + v + " = 0; " + v +
                             " < 3; ++" + v + ") { sum += " + v + "; }";
    const size_t idx = g.addLine(line);
    if (observeIt) observe(g, idx, line, line.find('{') + 1, varOnly(v));
    return;
  }
  const std::string head =
      indent + "for (int " + v + " = 0; " + v + " < 3; ++" + v + ") {";
  const size_t idx = g.addLine(head);
  if (observeIt) observe(g, idx, head, head.size(), varOnly(v));
  const std::string inner = indent + "  ";
  const int body = 1 + g.rng.below(2);
  for (int i = 0; i < body; ++i) {
    if (g.rng.chance(70)) {
      addCodeLine(g, inner, false);
    } else {
      addNoiseLine(g, inner);
    }
  }
  g.addLine(indent + "}");
}

// 形参观测：插到函数体 '{' 之后（单行函数体 → 连接删除）。
void addFunctionBlock(Gen &g) {
  const std::string p = "p" + std::to_string(g.nextId++);
  ++g.cov->paramInsert;
  const bool observeIt = !g.fallbackMode && g.rng.chance(70);
  if (g.rng.chance(50)) {
    const std::string line = "void helper(int " + p + ") { use(" + p + "); }";
    const size_t idx = g.addLine(line);
    if (observeIt) observe(g, idx, line, line.find('{') + 1, varOnly(p));
    return;
  }
  const std::string head = "void helper(int " + p + ") {";
  const size_t idx = g.addLine(head);
  if (observeIt) observe(g, idx, head, head.size(), varOnly(p));
  g.addLine("  use(" + p + ");");
  g.addLine("}");
}

// 跨行声明：DeclStmt 的 ';' 在最后一行，观测行插在最后一行（行尾收敛之后）。
void addMultilineDecl(Gen &g, const std::string &indent) {
  Stmt s;
  s.var = "m" + std::to_string(g.nextId++);
  s.kind = kIifeMap;
  g.addLine(indent + "std::map<int, std::string> " + s.var + " = {");
  g.addLine(indent + "    {1, \"a;b\"},");
  g.addLine(indent + "    {2, \"c\"},");
  const std::string trailing = pickTrailing(g);
  const std::string last = indent + "};" + trailing;
  const size_t idx = g.addLine(last);
  ++g.cov->multilineDecl;
  if (!g.fallbackMode && g.rng.chance(70))
    observe(g, idx, last, last.size() - trailing.size(), s);
}

void addNoiseLine(Gen &g, const std::string &indent) {
  static const char *const kNoise[] = {
      "",
      "  ",
      "sum += 1;",
      "foo();",
      "// 注释行",
      "/* 块注释 */",
      "#if DEBUG",
      "#endif",
      "do_something(\"a;b\");",
      "if (ok) { ok = false; }",
      // 引号后有空格：不匹配 `"[obs]` 约定，strip 不得删除
      "const char* tag = \" [obs] not a marker\";",
      "os << \"G{\" << g;",
  };
  g.addLine(indent + pick(g.rng, kNoise));
}

void addHead(Gen &g) {
  static const char *const kComments[] = {
      "// file header",
      "// 头部注释",
      "/* block header */",
  };
  static const char *const kIncludes[] = {
      "#include <vector>",    "#include <string>",  "#include <map>",
      "#include \"local.h\"", "#include <cstdint>", "#include <utility>",
      "#include <iostream>",  "#include <sstream>",
  };
  const int nc = g.rng.below(3);
  for (int i = 0; i < nc; ++i) g.addLine(pick(g.rng, kComments));
  const int ni = g.rng.below(4);
  for (int i = 0; i < ni; ++i) g.addLine(pick(g.rng, kIncludes));
  if (ni > 0 && g.rng.chance(50)) g.addLine("");
}

// 整行兜底（finalizeEdits：position 未命中任何变量 token 时，在该行行首插入
// 一行位置标记日志）。空行跳过，同一行只插一条；一条都没选中时补第一条非空行。
void addWholeLineFallbacks(Gen &g) {
  auto add = [&g](size_t i) {
    const std::string &l = g.lines[i];
    g.edits.push_back({i, 1,
                       indentOf(l) + "std::cout << \"[obs] line " +
                           std::to_string(i + 1) + "\" << std::endl;\n"});
    ++g.obsLines;
    ++g.cov->wholeLineFallback;
  };
  for (size_t i = 0; i < g.lines.size(); ++i) {
    if (g.lines[i].empty() || !g.rng.chance(35)) continue;
    add(i);
  }
  if (g.obsLines == 0) {
    for (size_t i = 0; i < g.lines.size(); ++i)
      if (!g.lines[i].empty()) {
        add(i);
        break;
      }
  }
}

// addHeaderInclude：头 include 块缺 <sstream> / <iostream> 时在最后一条 include
// 行尾补 `// [obs-auto]` 行；没有 include 则插到 (1,1)。
void addAutoIncludes(Gen &g) {
  size_t lastInc = std::string::npos;
  bool hasIostream = false, hasSstream = false;
  for (size_t i = 0; i < g.lines.size(); ++i) {
    const std::string &l = g.lines[i];
    if (l.find("#include") != 0) continue;
    lastInc = i;
    if (l.find("iostream") != std::string::npos) hasIostream = true;
    if (l.find("sstream") != std::string::npos) hasSstream = true;
  }
  bool usesCout = false;
  for (const PendingEdit &e : g.edits)
    if (e.text.find("std::cout") != std::string::npos ||
        e.text.find("std::cerr") != std::string::npos ||
        e.text.find("std::clog") != std::string::npos ||
        e.text.find("std::ostream") != std::string::npos)
      usesCout = true;
  std::vector<std::string> headers;
  if (g.usesSstream && !hasSstream) headers.push_back("sstream");
  if (usesCout && !hasIostream) headers.push_back("iostream");
  for (const std::string &h : headers) {
    const std::string line = "#include <" + h + "> // [obs-auto]";
    if (lastInc == std::string::npos) {
      g.edits.push_back({0, 1, line + "\n"});
    } else {
      g.edits.push_back({lastInc, g.lines[lastInc].size() + 1, "\n" + line});
    }
    ++g.obsLines;
    ++g.cov->autoInclude;
  }
}

Sample finish(Gen &g, bool crlf, bool bom, bool finalNewline) {
  Sample s;
  const char *eol = crlf ? "\r\n" : "\n";
  for (size_t i = 0; i < g.lines.size(); ++i) {
    if (i) s.orig += eol;
    s.orig += g.lines[i];
  }
  if (finalNewline) s.orig += eol;
  if (bom) s.orig.insert(0, "\xEF\xBB\xBF");
  for (const PendingEdit &e : g.edits) {
    TextEdit t;
    t.start.line = static_cast<int>(e.line) + 1;
    t.start.col = static_cast<int>(e.col);
    t.end = t.start;
    t.text = e.text;
    s.inject.push_back(t);
  }
  s.obsLines = g.obsLines;
  return s;
}

Sample genSample(uint64_t seed, Coverage *cov) {
  Gen g(seed, cov);
  Rng &r = g.rng;
  const bool crlf = r.chance(50);
  const bool bom = r.chance(25);
  const bool finalNewline = r.chance(70);
  const std::string unit = r.chance(15) ? "\t" : "  ";
  g.fallbackMode = r.chance(15);

  ++cov->samples;
  if (crlf) ++cov->crlf;
  else ++cov->lf;
  if (bom) ++cov->bom;
  if (!finalNewline) ++cov->noFinalNewline;
  if (unit == "\t") ++cov->tabIndent;

  addHead(g);
  // 文件作用域声明（文本降级路径形态：观测行插在目标行之后）
  const int globals = r.below(3);
  for (int i = 0; i < globals; ++i) addCodeLine(g, "", false);
  if (r.chance(30)) addFunctionBlock(g);
  g.addLine("int main() {");
  const int n = 3 + r.below(10);
  for (int i = 0; i < n; ++i) {
    switch (r.below(10)) {
      case 0:
      case 1: addForBlock(g, unit); break;
      case 2: addMultilineDecl(g, unit); break;
      case 3:
      case 4: addNoiseLine(g, unit); break;
      default: addCodeLine(g, unit, false); break;
    }
  }
  g.addLine("}");
  // 末行无换行时末行取一条声明并强制观测：观测行成为无换行的末行
  if (!finalNewline || r.chance(25))
    addCodeLine(g, "", !finalNewline && !g.fallbackMode);
  if (g.fallbackMode) {
    addWholeLineFallbacks(g);
  } else if (g.obsLines == 0 && !g.candidates.empty()) {
    // 兜底：样本必须至少有一条注入
    const Candidate &c =
        g.candidates[r.below(static_cast<int>(g.candidates.size()))];
    g.joinOnLine = false;
    observe(g, c.line, g.lines[c.line], c.stmtEnd, c.stmt);
  }
  addAutoIncludes(g);

  Sample s = finish(g, crlf, bom, finalNewline);
  s.tags = std::string(crlf ? "crlf" : "lf") + (bom ? ",bom" : "") +
           (finalNewline ? "" : ",no-final-newline") +
           (g.fallbackMode ? ",whole-line-fallback" : ",var-obs") +
           ",lines=" + std::to_string(g.lines.size()) +
           ",obs=" + std::to_string(g.obsLines);
  if (hasNonAscii(s.orig)) ++cov->utf8;
  return s;
}

// ---------- 往返执行与断言 ----------

struct Roundtrip {
  bool ok = false;
  std::string injected;
  std::string restored;
  std::vector<TextEdit> edits;
  std::string err;
};

// 注入（模拟 --inject --write）→ strip（与 runStripOps 同：剥 BOM → stripObsEdits
// → applyEditsToFiles）→ 读回字节。
Roundtrip runRoundtrip(const Sample &s) {
  Roundtrip r;
  writeRaw(kTmpPath, s.orig);
  WriteResult w = applyEditsToFiles(kTmpPath, s.inject);
  if (!w.ok) {
    r.err = "inject apply failed: " + w.error;
    return r;
  }
  r.injected = readRaw(kTmpPath);
  r.edits = stripObsEdits(stripBom(r.injected));
  w = applyEditsToFiles(kTmpPath, r.edits);
  if (!w.ok) {
    r.err = "strip apply failed: " + w.error;
    return r;
  }
  r.restored = readRaw(kTmpPath);
  r.ok = true;
  return r;
}

struct Stats {
  int failed = 0;
};

void checkSample(const Sample &s, uint64_t seed, Coverage *cov, Stats *st) {
  const Roundtrip r = runRoundtrip(s);
  const bool hasObs = s.obsLines > 0 && !hasMarker(s.orig);
  const bool restored = r.ok && r.restored == s.orig;
  const int markerLines = r.ok ? countMarkerLines(r.injected) : -1;
  const bool oneEditPerLine = r.ok &&
                              static_cast<int>(r.edits.size()) == markerLines &&
                              markerLines == s.obsLines;
  const bool idempotent = r.ok && stripObsEdits(stripBom(r.restored)).empty();
  if (r.ok && lastLineIsObsNoNewline(r.injected)) ++cov->obsLastLineNoNewline;
  if (!r.ok || !hasObs || !restored || !oneEditPerLine || !idempotent) {
    if (st->failed++ < 3) {
      std::printf("  ---- roundtrip FAIL seed=%llu tags=%s ----\n",
                  static_cast<unsigned long long>(seed), s.tags.c_str());
      if (!r.err.empty()) std::printf("  error: %s\n", r.err.c_str());
      if (!hasObs)
        std::printf("  generator: obsLines=%d, marker in orig=%d\n", s.obsLines,
                    hasMarker(s.orig) ? 1 : 0);
      dumpText("orig", s.orig);
      dumpText("injected", r.injected);
      dumpText("restored", r.restored);
      std::printf(
          "  strip edits=%zu marker lines=%d expected=%d idempotent=%d\n",
          r.edits.size(), markerLines, s.obsLines, idempotent ? 1 : 0);
    }
  }
  EXPECT_TRUE(r.ok);
  EXPECT_TRUE(hasObs);
  EXPECT_EQ_STR(r.restored, s.orig);
  EXPECT_TRUE(oneEditPerLine);
  EXPECT_TRUE(idempotent);
}

// 固定样本：直接给出注入后文本与原文本（手写、对应引擎形态），走同一条
// strip → apply 落盘路径。expectedEdits = 注入后文本里的观测行数。
void checkFixed(const char *name, const std::string &injected,
                const std::string &orig, int expectedEdits) {
  writeRaw(kTmpPath, injected);
  const std::vector<TextEdit> es = stripObsEdits(stripBom(injected));
  const WriteResult w = applyEditsToFiles(kTmpPath, es);
  const std::string got = readRaw(kTmpPath);
  if (!w.ok || got != orig || static_cast<int>(es.size()) != expectedEdits) {
    std::printf("  ---- roundtrip FAIL fixed=%s ----\n", name);
    if (!w.ok) std::printf("  error: %s\n", w.error.c_str());
    dumpText("injected", injected);
    dumpText("expected", orig);
    dumpText("got", got);
  }
  EXPECT_TRUE(w.ok);
  EXPECT_EQ(static_cast<int>(es.size()), expectedEdits);
  EXPECT_EQ_STR(got, orig);
  EXPECT_TRUE(stripObsEdits(stripBom(got)).empty());
}

// 探测当前 strip 行为（已知缺口用例用）：返回 strip + apply 后的字节。
std::string probeStrip(const std::string &injected, int *edits, bool *ok) {
  writeRaw(kTmpPath, injected);
  const std::vector<TextEdit> es = stripObsEdits(stripBom(injected));
  const WriteResult w = applyEditsToFiles(kTmpPath, es);
  *edits = static_cast<int>(es.size());
  *ok = w.ok;
  return readRaw(kTmpPath);
}

}  // namespace

TEST_CASE(roundtrip_random_samples) {
  Coverage cov;
  Stats st;
  const char *env = std::getenv("LOGC_RT_SEED");
  const bool single = env && *env;
  const uint64_t first = single ? std::strtoull(env, nullptr, 10) : 1;
  const uint64_t last = single ? first : static_cast<uint64_t>(kSampleCount);
  std::printf("  roundtrip: seeds %llu..%llu\n",
              static_cast<unsigned long long>(first),
              static_cast<unsigned long long>(last));
  for (uint64_t seed = first; seed <= last; ++seed)
    checkSample(genSample(seed, &cov), seed, &cov, &st);
  if (st.failed > 3)
    std::printf(
        "  ... %d more failing samples (re-run with LOGC_RT_SEED=<n>)\n",
        st.failed - 3);
  std::printf(
      "  coverage: samples=%d lf=%d crlf=%d bom=%d no-final-nl=%d utf8=%d "
      "tab=%d trailing-//=%d trailing-/*=%d multi-stmt=%d join=%d "
      "join-chain=%d iife=%d commented=%d auto-include=%d "
      "whole-line-fallback=%d obs-last-no-nl=%d template=%d for=%d param=%d "
      "multiline-decl=%d\n",
      cov.samples, cov.lf, cov.crlf, cov.bom, cov.noFinalNewline, cov.utf8,
      cov.tabIndent, cov.trailingLineComment, cov.trailingBlockComment,
      cov.multiStmt, cov.join, cov.joinChain, cov.iife, cov.commented,
      cov.autoInclude, cov.wholeLineFallback, cov.obsLastLineNoNewline,
      cov.customTemplate, cov.forLoop, cov.paramInsert, cov.multilineDecl);
  std::remove(kTmpPath);
  if (single) return;  // 单种子复现模式不校验整体覆盖

  // 每种形态都必须真的出现过（防止生成器退化导致"绿但没覆盖"）
#define EXPECT_COVERED(field)                                              \
  do {                                                                     \
    ++testfw::checks();                                                    \
    if (!(cov.field > 0))                                                  \
      testfw::report(__FILE__, __LINE__, "coverage gap: " #field " == 0"); \
  } while (0)
  EXPECT_COVERED(lf);
  EXPECT_COVERED(crlf);
  EXPECT_COVERED(bom);
  EXPECT_COVERED(noFinalNewline);
  EXPECT_COVERED(utf8);
  EXPECT_COVERED(tabIndent);
  EXPECT_COVERED(trailingLineComment);
  EXPECT_COVERED(trailingBlockComment);
  EXPECT_COVERED(multiStmt);
  EXPECT_COVERED(join);
  EXPECT_COVERED(joinChain);
  EXPECT_COVERED(iife);
  EXPECT_COVERED(commented);
  EXPECT_COVERED(autoInclude);
  EXPECT_COVERED(wholeLineFallback);
  EXPECT_COVERED(obsLastLineNoNewline);
  EXPECT_COVERED(customTemplate);
  EXPECT_COVERED(forLoop);
  EXPECT_COVERED(paramInsert);
  EXPECT_COVERED(multilineDecl);
#undef EXPECT_COVERED
}

// 随机生成器不产出的引擎形态（手写注入后文本）：跨行块注释的行尾收敛、连续
// 连接删除、两趟注入、多声明符、BOM + CRLF + 首行观测、UTF-8 行尾注释 +
// 末行无换行、无观测行的 no-op、自定义模板字面量。
TEST_CASE(roundtrip_fixed_engine_forms) {
  const std::string obs = "std::cout << \"[obs] a=\" << a << std::endl;";

  // 块注释跨行且其后有真实代码：收敛跳过块注释到下一行，再遇真实代码 → 保持
  // ';' 之后的旧插入点，块注释被带到观测行（连接删除拼回）
  checkFixed("block-comment-spans-lines-then-code",
             "int a;\n" + obs + " /* c\n */ int b;\n",
             "int a; /* c\n */ int b;\n", 1);

  // 块注释跨行且其后无真实代码：收敛到 '*/' 所在行行尾，观测行独立成行
  checkFixed("block-comment-spans-lines-eol",
             "int a; /* c\n */\n " + obs + "\nint b;\n",
             "int a; /* c\n */\nint b;\n", 1);

  // 同行三条语句全部观测：连续三行连接删除（最后一行独立成行）
  checkFixed("join-chain-three-statements",
             "int a;\n" + obs +
                 " int b;\n"
                 "std::cout << \"[obs] b=\" << b << std::endl; int c;\n"
                 "std::cout << \"[obs] c=\" << c << std::endl;\n",
             "int a; int b; int c;\n", 3);

  // 两趟注入：第二趟的观测插在第一趟观测行尾（同一行既有连接删除又有独立行）
  checkFixed("incremental-two-runs",
             "int x;\n  std::cout << \"[obs] x=\" << x << std::endl; int y;\n"
             "  std::cout << \"[obs] y=\" << y << std::endl;\n",
             "int x; int y;\n", 2);

  // 多声明符：两条观测插在同一位置 → 相邻的两条独立观测行
  checkFixed("multi-declarator-two-obs",
             "  int x = 1, y = 2;\n"
             "  std::cout << \"[obs] x=\" << x << std::endl;\n"
             "  std::cout << \"[obs] y=\" << y << std::endl;\n",
             "  int x = 1, y = 2;\n", 2);

  // UTF-8 行尾注释 + 末行无换行：从上一行行尾（多字节字符之后）删起
  checkFixed("utf8-trailing-comment-last-line-no-newline",
             "int g = 1; // 全局变量\nstd::cout << \"[obs] g (ptr)=\" << "
             "(const void*)&g << \" type=int\" << std::endl;",
             "int g = 1; // 全局变量", 1);

  // BOM + CRLF + 首行即观测行（整行兜底插在 (1,1)）
  checkFixed("bom-crlf-first-line-obs",
             "\xEF\xBB\xBFstd::cout << \"[obs] line 1\" << std::endl;\r\n"
             "int a;\r\n",
             "\xEF\xBB\xBFint a;\r\n", 1);

  // 两条自动 include（<sstream> + <iostream>）插在同一位置
  checkFixed("auto-include-two-headers",
             "#include <vector>\n#include <iostream> // [obs-auto]\n"
             "#include <sstream> // [obs-auto]\nstd::vector<int> v;\n"
             "std::cout << \"[obs] v=\" << [&]{ std::ostringstream os; return "
             "os.str(); }() << std::endl;\n",
             "#include <vector>\nstd::vector<int> v;\n", 3);

  // 自定义模板：字面量里塞 ; { } // /* ' "（obsStmtEnd 必须跟踪字面量状态）
  checkFixed("custom-template-literals-standalone",
             "int x;\nLOG(\"[obs] x=;{};///*'\\\"\", x);\n", "int x;\n", 1);
  checkFixed("custom-template-literals-join",
             "int x;\nLOG(\"[obs] x=;{};///*'\\\"\", x); int y;\n",
             "int x; int y;\n", 1);

  // 无观测行：近似的标记（引号后有空格）不得被删，文件不被改写
  checkFixed("no-obs-noop",
             "int a;\nconst char* tag = \" [obs] not a marker\";\n",
             "int a;\nconst char* tag = \" [obs] not a marker\";\n", 0);

  std::remove(kTmpPath);
}

// ---- 已知缺口（characterization）：当前 strip / file_apply 不还原的形态 ----
// 断言的是**当前行为**而非期望行为：修复对应缺陷后需同步更新 / 删除这些用例。
// 每条都是可达的引擎产物，最小复现见注释。
TEST_CASE(roundtrip_known_gaps) {
  int edits = 0;
  bool ok = false;

  // 1) 观测语句跨行（内置模板的容器 IIFE 是单行；只有带换行的自定义模板会产出
  //    这种形态）。strip 按行约定只删含标记的首行，余下行留在文件里。
  {
    const std::string injected =
        "std::vector<int> v;\n"
        "std::cout << \"[obs] v=\" << [&]{ std::ostringstream os;\n"
        "  os << v; return os.str(); }() << std::endl;\n";
    const std::string got = probeStrip(injected, &edits, &ok);
    EXPECT_TRUE(ok);
    EXPECT_EQ(edits, 1);
    EXPECT_EQ_STR(got, "std::vector<int> v;\n"
                       "  os << v; return os.str(); }() << std::endl;\n");
  }

  // 2) 整行删除的观测行后面紧跟连接删除的观测行（两趟注入：第一趟 --var x 在
  //    "int x; int y;" 上产出带尾随代码的观测行；第二趟 --position 落在该观测行
  //    的非变量 token 上 → 整行兜底在其前再插一行；或第二趟换自定义模板对同一
  //    变量再注入）。两条 edit 重叠：连接删除从上一行行尾删起，而上一行整行
  //    被删 → 尾随代码 int y; 丢失。
  {
    const std::string injected =
        "int x;\n"
        "  std::cout << \"[obs] line 2\" << std::endl;\n"
        "  std::cout << \"[obs] x=\" << x << std::endl; int y;\n";
    const std::string got = probeStrip(injected, &edits, &ok);
    EXPECT_TRUE(ok);
    EXPECT_EQ(edits, 2);
    EXPECT_EQ_STR(got, "int x;\n");
  }

  // 3) 混合行尾：file_apply 只要文件里出现一处 CRLF，写回时所有换行都按 CRLF
  //    拼接 → 与注入前（LF + CRLF 混合）字节不等，strip 顺带改了无关行的行尾。
  {
    const std::string injected =
        "int a;\nstd::cout << \"[obs] a=\" << a << std::endl;\nint b;\r\n";
    const std::string got = probeStrip(injected, &edits, &ok);
    EXPECT_TRUE(ok);
    EXPECT_EQ(edits, 1);
    EXPECT_EQ_STR(got, "int a;\r\nint b;\r\n");
  }

  // 4) 自定义模板在观测语句之后还有内容（第二条语句 / 行尾注释）：strip 把
  //    ';' 之后的一切都当作"被带走的同行代码"拼回上一行 → 模板多余内容留在文件里。
  {
    const std::string got = probeStrip(
        "int x;\nLOG(\"[obs] x=\", x); std::cout << std::endl;\n", &edits, &ok);
    EXPECT_TRUE(ok);
    EXPECT_EQ(edits, 1);
    EXPECT_EQ_STR(got, "int x; std::cout << std::endl;\n");
  }
  {
    const std::string got =
        probeStrip("int x;\nLOG(\"[obs] x=\", x); // note\n", &edits, &ok);
    EXPECT_TRUE(ok);
    EXPECT_EQ(edits, 1);
    EXPECT_EQ_STR(got, "int x; // note\n");
  }

  // 5) 相邻两条独立观测行 + 末行无换行（单趟可达：多声明符 "int x = 1, y = 2;"
  //    位于无换行的末行，两条观测插在同一位置）。末行无换行的那条 edit 从上一行
  //    行尾删起，把两行并成一行（行数 -1）；上一行自己的整行删除 [L:1, L+1:1)
  //    的 end 行号随即越界 → applyEditsToFiles 整批报 "out of range"，文件原样
  //    未改（--strip --write 直接失败）。与 2) 同源：strip 的两条 edit 重叠。
  {
    const std::string injected =
        "int x = 1, y = 2;\n"
        "std::cout << \"[obs] x=\" << x << std::endl;\n"
        "std::cout << \"[obs] y=\" << y << std::endl;";
    const std::string got = probeStrip(injected, &edits, &ok);
    EXPECT_FALSE(ok);
    EXPECT_EQ(edits, 2);
    EXPECT_EQ_STR(got, injected);
  }

  std::remove(kTmpPath);
}
