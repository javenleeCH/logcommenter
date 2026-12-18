#include "compile_index.h"

#include <cstdio>
#include <cstdlib>
#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <limits>
#include <sstream>
#include <vector>

#ifdef _WIN32
#include <stdlib.h>  // _fullpath
#else
#include <limits.h>  // PATH_MAX
#include <stdlib.h>  // realpath
#endif

namespace logc {

namespace {

// 流式扫描 compile_commands.json：分块读取，内存占用 = 固定缓冲区 + 当前
// 条目的 file 路径/键（与文件大小无关）。规划 §3.2 要求“一次性流式扫描 1GB，
// 只记录偏移，内存可忽略”，因此绝不允许把整份文件读进内存再扫描。
//
// 正向扫描：compile_commands.json 是一个顶层数组 [ {..}, {..} ]，
// 每个条目是无嵌套对象（键均为 directory/command/file/output 等字符串）。
// 严格按“引号状态 + 转义 + 括号深度”单向扫描，定位每个顶层对象的 [start,end]，
// 同时在条目内捕获 "file" 值（反转义后的路径）与 "directory" 值原文区间。
//
// 必须正向（不能反向找 '{'）：Windows 的 MSVC 命令以转义引号开头，例如
//   "command": "\"C:\\Program Files\\...\\cl.exe\" ..."
// 反向扫描无法可靠配对 '\\' 与 '\"'，会把字符串真正的开引号误判为转义引号、
// 造成括号错位而丢条目。正向转义处理则没有该问题。
//
// 键识别：字符串外记录最近一个非空白字符 prevSig；在条目层（depth==1）：
//   '{' 或 ',' 之后的字符串是键；':' 之后的字符串是值。
// 值只捕获 "file"（路径，需反转义）与 "directory"（只记原文偏移，按需读取）。
//
// N1：条目结束时不进中间 vector<FileEntry>，而是直接写入 CompileIndex 的
// 紧凑存储（pool_ 字符串池 + 定长 Rec 数组），条目里的多条堆字符串随之消除。
constexpr size_t kChunkBytes = 256 * 1024;

// 归一键表 NormRef.off 的最高位：1 = 指向 pool_（原始键 / absKey 零拷贝），
// 0 = 指向 normPool_。路径字节远小于 2^63，不会与偏移冲突。
constexpr uint64_t kFromPoolBit = uint64_t{1} << 63;

// 把一段字节追加进字符串池并回填偏移/长度。偏移是 uint64，池总长不受限；
// 单段长度受 uint32 字段宽度限制（单条路径不可能到 4GiB）。
bool appendPool(std::string *pool, std::string_view s, uint64_t *off,
                uint32_t *len) {
  if (s.size() > std::numeric_limits<uint32_t>::max()) return false;
  *off = static_cast<uint64_t>(pool->size());
  *len = static_cast<uint32_t>(s.size());
  if (!s.empty()) pool->append(s.data(), s.size());
  return true;
}

// 把路径分隔符统一为 '/'，便于跨平台比较：
// Windows 上 _fullpath 返回反斜杠，而 compile_commands.json 常为正斜杠，
// 归一后两者才能精确比较。
std::string normalizeSlashes(std::string p) {
  for (auto &c : p) {
    if (c == '\\') c = '/';
  }
  return p;
}

// 比较专用规范化：先统一斜杠；Windows 盘符与路径段一并转小写（NTFS 不区分大小写）。
// 背景：VSCode 的 document.uri.fsPath 返回小写盘符（d:\...），而 compile_commands 条目
// 常存大写盘符（D:/...）；GetFullPathName/_fullpath 保留输入盘符原始大小写，不折叠，
// 只统一斜杠后字符串比较仍不等，导致插件路径失配（命令行传相对路径走绝对化兜底才命中）。
std::string normalizeCompare(std::string p) {
  p = normalizeSlashes(std::move(p));
#ifdef _WIN32
  for (auto &c : p) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
#endif
  return p;
}

// 把路径解析为绝对路径（基于当前工作目录），失败返回空串。
// 用于把用户传入的相对路径与 compile_commands 中的绝对路径对齐。
// 返回前归一为 '/' 分隔符。
std::string absolutePath(const std::string &p) {
  std::string out;
#ifdef _WIN32
  char buf[_MAX_PATH];
  if (_fullpath(buf, p.c_str(), _MAX_PATH)) out = buf;
#else
  char buf[PATH_MAX];
  if (realpath(p.c_str(), buf)) out = buf;
#endif
  return normalizeSlashes(out);
}

// 判断路径是否绝对：Unix 以 '/' 开头；Windows 还认盘符 'X:'。
bool isAbsolutePath(std::string_view p) {
  if (!p.empty() && (p[0] == '/' || p[0] == '\\')) return true;
#ifdef _WIN32
  if (p.size() >= 2 && std::isalpha(static_cast<unsigned char>(p[0])) &&
      p[1] == ':')
    return true;
#endif
  return false;
}

// 拼接 directory 与相对 file（补一个分隔符）。
std::string joinPath(std::string_view dir, std::string_view rel) {
  std::string out(dir);
  if (!out.empty() && out.back() != '/' && out.back() != '\\') out += '/';
  out.append(rel.data(), rel.size());
  return out;
}

// JSON 字符串转义还原（用于按需读取的 directory 原文）。
std::string unescapeJson(const std::string &s) {
  std::string out;
  bool esc = false;
  for (char c : s) {
    if (esc) {
      if (c == 'n') out += '\n';
      else if (c == 't') out += '\t';
      else if (c == 'r') out += '\r';
      else out += c;  // \" \\ \/ 等
      esc = false;
    } else if (c == '\\') {
      esc = true;
    } else {
      out += c;
    }
  }
  return out;
}

}  // namespace

bool CompileIndex::scanEntries(const std::string &path, std::vector<Rec> *recs,
                               std::string *pool, std::string *err) {
  std::ifstream f(path, std::ios::binary);
  if (!f) {
    if (err) *err = "cannot open: " + path;
    return false;
  }

  std::vector<char> buf(kChunkBytes);
  size_t base = 0;  // 当前块首字节的全局偏移

  bool in_str = false, esc = false;
  int depth = 0;
  char prev_sig = 0;  // 字符串外最近一个非空白字符
  size_t entry_start = 0;
  bool has_file = false;
  std::size_t dir_off = 0, dir_len = 0;
  std::string file_path, file_buf, pending_key, key_buf;
  std::string dir_path, dir_buf;
  bool capturing_key = false;

  // 值捕获状态：file 需累积反转义内容；directory 记原文区间 + 反转义内容
  // （相对 file 条目预计算绝对归一键用，见下方条目收尾）。
  enum Cap { kNone, kFile, kDir } cap = kNone;
  size_t val_start = 0;

  auto resetEntry = [&]() {
    has_file = false;
    dir_off = dir_len = 0;
    file_path.clear();
    file_buf.clear();
    dir_path.clear();
    dir_buf.clear();
    pending_key.clear();
    key_buf.clear();
    capturing_key = false;
    cap = kNone;
  };

  for (;;) {
    f.read(buf.data(), static_cast<std::streamsize>(buf.size()));
    std::streamsize got = f.gcount();
    if (got <= 0) break;
    for (std::streamsize k = 0; k < got; ++k) {
      char c = buf[static_cast<size_t>(k)];
      const size_t abs = base + static_cast<size_t>(k);
      if (in_str) {
        if (esc) {
          esc = false;
          if (cap == kFile || cap == kDir) {
            // JSON 转义还原：Windows 路径/命令里的反斜杠、转义引号需要原样保留
            std::string &dst = (cap == kFile) ? file_buf : dir_buf;
            if (c == 'n') dst += '\n';
            else if (c == 't') dst += '\t';
            else if (c == 'r') dst += '\r';
            else dst += c;  // \" \\ \/ 等原样保留后续字符
          }
        } else if (c == '\\') {
          esc = true;
        } else if (c == '"') {
          in_str = false;
          prev_sig = '"';
          if (capturing_key) {
            pending_key = std::move(key_buf);
            key_buf.clear();
            capturing_key = false;
          } else if (cap == kFile) {
            file_path = std::move(file_buf);
            file_buf.clear();
            has_file = true;
            cap = kNone;
          } else if (cap == kDir) {
            dir_off = val_start;
            dir_len = abs - val_start;  // 原文长度（转义序列按原样计数）
            dir_path = std::move(dir_buf);
            dir_buf.clear();
            cap = kNone;
          }
        } else if (capturing_key) {
          key_buf += c;
        } else if (cap == kFile) {
          file_buf += c;
        } else if (cap == kDir) {
          dir_buf += c;
        }
        continue;
      }
      // ---- 字符串外 ----
      if (c == '"') {
        in_str = true;
        esc = false;
        if (depth == 1 && prev_sig == ':') {
          if (pending_key == "file") {
            cap = kFile;
            val_start = abs + 1;
            file_buf.clear();
          } else if (pending_key == "directory") {
            cap = kDir;
            val_start = abs + 1;
            dir_buf.clear();
          } else {
            cap = kNone;
          }
          capturing_key = false;
        } else if (depth == 1 && (prev_sig == '{' || prev_sig == ',')) {
          capturing_key = true;
          cap = kNone;
          key_buf.clear();
        } else {
          capturing_key = false;
          cap = kNone;
        }
        prev_sig = '"';
        continue;
      }
      if (c == '{') {
        if (depth == 0) {
          entry_start = abs;
          resetEntry();
        }
        ++depth;
        prev_sig = '{';
      } else if (c == '}') {
        if (depth > 0) {
          --depth;
          if (depth == 0 && has_file) {
            // 条目区间含闭合 '}'（length = end - start + 1）。直接写入紧凑
            // 存储：键/absKey 追加到 pool，定长 Rec 追加到 recs。
            const size_t entry_len = abs - entry_start + 1;
            if (entry_len > std::numeric_limits<uint32_t>::max() ||
                dir_len > std::numeric_limits<uint32_t>::max()) {
              if (err) *err = "entry too large to index: " + path;
              return false;
            }
            Rec r;
            r.offset = static_cast<uint64_t>(entry_start);
            r.length = static_cast<uint32_t>(entry_len);
            r.dirOff = static_cast<uint64_t>(dir_off);
            r.dirLen = static_cast<uint32_t>(dir_len);
            if (!appendPool(pool, file_path, &r.keyOff, &r.keyLen)) {
              if (err) *err = "file path too long to index: " + path;
              return false;
            }
            // 相对 file + 绝对 directory：建索引时一次性预计算绝对归一键，
            // 查询期 O(log n) 命中，不再落线性兜底（每条 seek+read directory）。
            if (!isAbsolutePath(file_path) && isAbsolutePath(dir_path)) {
              const std::string absKey =
                  normalizeCompare(absolutePath(joinPath(dir_path, file_path)));
              if (!absKey.empty() &&
                  !appendPool(pool, absKey, &r.absOff, &r.absLen)) {
                if (err) *err = "abs key too long to index: " + path;
                return false;
              }
            }
            recs->push_back(r);
            resetEntry();
          }
        }
        prev_sig = '}';
      } else if (!std::isspace(static_cast<unsigned char>(c))) {
        prev_sig = c;
      }
    }
    base += static_cast<size_t>(got);
    // 短读即到文件尾；恰好整块时下一轮 gcount==0 退出。
    if (got < static_cast<std::streamsize>(buf.size())) break;
  }
  if (f.bad()) {
    if (err) *err = "read failed: " + path;
    return false;
  }
  return true;
}

void CompileIndex::sortAndDedupe(std::vector<Rec> *recs,
                                 const std::string &pool) {
  const size_t n = recs->size();
  if (n < 2) return;
  auto keyAt = [&pool, recs](size_t i) -> std::string_view {
    const Rec &r = (*recs)[i];
    return std::string_view(pool.data() + r.keyOff, r.keyLen);
  };
  // 已严格升序（缓存往返的常见情形）：无需排序/去重，零临时内存。
  bool sorted = true;
  for (size_t i = 1; i < n; ++i) {
    if (!(keyAt(i - 1) < keyAt(i))) {
      sorted = false;
      break;
    }
  }
  if (sorted) return;

  // 按下标排序（只分配 4B/条的 order），同键按插入序号升序 → 同键 run 的
  // 最后一个即 last-wins（等价旧 idx_[key] = ... 的覆盖语义，且保持 map 的
  // 字典序迭代）。不直接 std::stable_sort 记录（那要一份 n 条记录的临时缓冲）。
  std::vector<uint32_t> order(n);
  for (size_t i = 0; i < n; ++i) order[i] = static_cast<uint32_t>(i);
  std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
    const std::string_view ka = keyAt(a), kb = keyAt(b);
    if (ka != kb) return ka < kb;
    return a < b;
  });
  std::vector<Rec> out;
  out.reserve(n);
  for (size_t i = 0; i < n;) {
    size_t j = i + 1;
    const std::string_view k = keyAt(order[i]);
    while (j < n && keyAt(order[j]) == k) ++j;
    out.push_back((*recs)[order[j - 1]]);
    i = j;
  }
  recs->swap(out);
}

void CompileIndex::rebuildNorm() {
  norm_.clear();
  normPool_.clear();
  const size_t n = recs_.size();
  if (n == 0) return;
  size_t withAbs = 0;
  for (const Rec &r : recs_) withAbs += (r.absLen != 0) ? 1 : 0;
  norm_.reserve(n + withAbs);
  for (size_t i = 0; i < n; ++i) {
    const Rec &r = recs_[i];
    const std::string_view raw = keyOf(r);
    const std::string norm = normalizeCompare(std::string(raw));
    uint64_t off;
    uint32_t len;
    if (norm.size() == raw.size() &&
        std::memcmp(norm.data(), raw.data(), raw.size()) == 0) {
      // 原始键本身已是归一键形态（小写 + 正斜杠）：零拷贝指向 pool_。
      off = kFromPoolBit | r.keyOff;
      len = r.keyLen;
    } else if (norm.size() <= std::numeric_limits<uint32_t>::max()) {
      off = static_cast<uint64_t>(normPool_.size());
      len = static_cast<uint32_t>(norm.size());
      if (!norm.empty()) normPool_.append(norm.data(), norm.size());
    } else {
      continue;  // 路径 >4GiB：不可能出现在真实 db，跳过该归一键
    }
    // first-wins：与旧线性扫描的命中顺序一致（同归一键按记录序，记录内
    // 先原始键归一、后 absKey，与旧 rebuildNorm 的两次 emplace 顺序一致）。
    norm_.push_back(NormRef{off, len, static_cast<uint32_t>(i * 2)});
    if (r.absLen != 0)
      norm_.push_back(NormRef{kFromPoolBit | r.absOff, r.absLen,
                              static_cast<uint32_t>(i * 2 + 1)});
  }
  auto normKey = [this](const NormRef &r) -> std::string_view {
    const char *base = (r.off & kFromPoolBit) ? pool_.data() : normPool_.data();
    return std::string_view(base + (r.off & ~kFromPoolBit), r.len);
  };
  std::sort(norm_.begin(), norm_.end(),
            [&normKey](const NormRef &a, const NormRef &b) {
              const std::string_view ka = normKey(a), kb = normKey(b);
              if (ka != kb) return ka < kb;
              return a.order < b.order;
            });
  // 原地去重，每个归一键保留 order 最小（插入最早）的那条 = first-wins。
  size_t w = 0;
  for (size_t i = 0; i < norm_.size(); ++i) {
    if (w > 0 && normKey(norm_[w - 1]) == normKey(norm_[i])) continue;
    norm_[w++] = norm_[i];
  }
  norm_.resize(w);
}

std::string_view CompileIndex::keyOf(const Rec &r) const {
  return std::string_view(pool_.data() + r.keyOff, r.keyLen);
}

std::string_view CompileIndex::absKeyOf(const Rec &r) const {
  return std::string_view(pool_.data() + r.absOff, r.absLen);
}

std::string_view CompileIndex::normKeyOf(const NormRef &r) const {
  const char *base = (r.off & kFromPoolBit) ? pool_.data() : normPool_.data();
  return std::string_view(base + (r.off & ~kFromPoolBit), r.len);
}

const CompileIndex::Rec *CompileIndex::findExact(std::string_view file) const {
  const auto it = std::lower_bound(
      recs_.begin(), recs_.end(), file,
      [this](const Rec &r, std::string_view key) { return keyOf(r) < key; });
  if (it == recs_.end() || keyOf(*it) != file) return nullptr;
  return &*it;
}

const CompileIndex::Rec *CompileIndex::findNormalized(
    std::string_view normalized) const {
  const auto it =
      std::lower_bound(norm_.begin(), norm_.end(), normalized,
                       [this](const NormRef &r, std::string_view key) {
                         return normKeyOf(r) < key;
                       });
  if (it == norm_.end() || normKeyOf(*it) != normalized) return nullptr;
  return &recs_[it->order >> 1];
}

bool CompileIndex::build(const std::string &jsonPath, std::string *err) {
  // 分块流式扫描并直接写入紧凑存储：不把整份文件读进内存，也不攒中间
  // vector<FileEntry>（失败时已有索引保持不变）。
  std::vector<Rec> recs;
  std::string pool;
  if (!scanEntries(jsonPath, &recs, &pool, err)) return false;

  // 记录 mtime + size（isStale 双检：mtime 秒级精度下同秒重写靠 size 兜住）
  std::time_t newMtime = mtime_;
  long long newSize = size_;
  struct stat st;
  if (stat(jsonPath.c_str(), &st) == 0) {
    newMtime = st.st_mtime;
    newSize = static_cast<long long>(st.st_size);
  }
  sortAndDedupe(&recs, pool);

  recs_.swap(recs);
  pool_.swap(pool);
  mtime_ = newMtime;
  size_ = newSize;
  rebuildNorm();
  jsonPath_ = jsonPath;
  return true;
}

bool CompileIndex::locate(const std::string &file, size_t *offset,
                          size_t *length) const {
  const Rec *r = findExact(std::string_view(file.data(), file.size()));
  if (!r) return false;
  if (offset) *offset = static_cast<size_t>(r->offset);
  if (length) *length = static_cast<size_t>(r->length);
  return true;
}

bool CompileIndex::readEntry(const std::string &file,
                             std::string *entryJson) const {
  const std::string_view fv(file.data(), file.size());
  // 精确命中：O(log n)
  if (const Rec *r = findExact(fv))
    return readAt(static_cast<size_t>(r->offset), r->length, entryJson);
  // 归一命中（斜杠方向 + Windows 盘符/路径段大小写）：预建 norm_ 表，
  // O(log n)。覆盖 VSCode fsPath 小写盘符 vs compile_commands 大写盘符。
  if (const Rec *r = findNormalized(normalizeCompare(file)))
    return readAt(static_cast<size_t>(r->offset), r->length, entryJson);

  // 第二遍兜底：compile_commands 里是绝对路径而用户传相对路径时，先把用户路径绝对化，
  // 再与"条目绝对路径"或"directory 拼接相对 file"归一后的结果比较。
  // 按原始键升序（与旧 std::map 迭代序一致）。
  std::string abs = absolutePath(file);
  if (abs.empty()) return false;
  const std::string nabs = normalizeCompare(abs);
  for (const Rec &r : recs_) {
    const std::string_view key = keyOf(r);
    std::string kabs;
    if (isAbsolutePath(key)) {
      kabs = absolutePath(std::string(key));
    } else if (r.dirLen > 0) {
      // 条目 file 是相对路径：基准是该条目的 directory（真实 monorepo 常见，
      // 如鸿蒙 "file":"../../../foundation/..." + "directory":"/srv/workspace/..."），
      // 不是当前工作目录。按需读 directory 原文后反转义，再拼接绝对化比较。
      std::string dirRaw;
      if (readAt(static_cast<size_t>(r.dirOff), r.dirLen, &dirRaw)) {
        std::string dir = unescapeJson(dirRaw);
        if (!dir.empty() && isAbsolutePath(dir))
          kabs = absolutePath(joinPath(dir, key));
      }
    }
    if (!kabs.empty() && normalizeCompare(kabs) == nabs) {
      return readAt(static_cast<size_t>(r.offset), r.length, entryJson);
    }
  }
  return false;
}

bool CompileIndex::readAt(size_t off, size_t len,
                          std::string *entryJson) const {
  std::ifstream f(jsonPath_, std::ios::binary);
  if (!f) return false;
  f.seekg(static_cast<std::streamoff>(off));
  entryJson->resize(len);
  f.read(&(*entryJson)[0], static_cast<std::streamsize>(len));
  return f.good();
}

bool CompileIndex::saveCache(const std::string &cachePath) const {
  std::ofstream f(cachePath, std::ios::trunc);
  if (!f) return false;
  // v4：相对 file 条目预计算绝对归一键（"a" 字段，skia 真实 db 全相对路径，
  // 无此键绝对查询落线性兜底 ~100ms）。v3：键 JSON 转义修复 + #src 状态行。
  // 旧缓存不兼容，loadCache 返回 false 由调用方重建。
  // 输出序 = recs_ 的原始键升序（与旧 std::map 迭代序一致），格式逐字节不变。
  f << "#logc-idx-v4\n";
  f << "#src " << size_ << " " << mtime_ << "\n";
  // 键含反斜杠（Windows 路径）或引号时必须转义：loadCache 按 JSON 转义解析，
  // 不转义则 "\x" 被当转义序列、反斜杠被吞，缓存往返后 key 损坏、查找失败。
  auto esc = [](std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
      if (c == '\\' || c == '"') out += '\\';
      out += c;
    }
    return out;
  };
  for (const Rec &r : recs_) {
    f << "{\"f\":\"" << esc(keyOf(r)) << "\",\"o\":" << r.offset
      << ",\"l\":" << r.length << ",\"d\":" << r.dirOff
      << ",\"dl\":" << r.dirLen;
    if (r.absLen != 0) f << ",\"a\":\"" << esc(absKeyOf(r)) << "\"";
    f << "}\n";
  }
  return f.good();
}

bool CompileIndex::loadCache(const std::string &cachePath,
                             const std::string &jsonPath) {
  std::ifstream f(cachePath);
  if (!f) return false;
  // 版本检测 + #src 状态行（json 的 size/mtime 快照）：旧格式或缺失时返回
  // false，调用方走 build 重建。
  std::string firstLine;
  if (!std::getline(f, firstLine) || firstLine != "#logc-idx-v4") return false;
  std::string srcLine;
  if (!std::getline(f, srcLine) || srcLine.rfind("#src ", 0) != 0) return false;
  std::istringstream is(srcLine.substr(5));
  long long newSize = 0;
  std::time_t newMtime = 0;
  if (!(is >> newSize >> newMtime)) return false;

  // 解析到局部紧凑存储，成功后再换入（格式错误/失败时不破坏已有索引）。
  std::vector<Rec> recs;
  std::string pool;
  std::string line;
  while (std::getline(f, line)) {
    // 解析 {"f":"...","o":123,"l":456}；file 用 JSON 转义
    auto val = [&](const std::string &key) -> std::string {
      size_t k = line.find("\"" + key + "\":");
      if (k == std::string::npos) return "";
      size_t v = line.find('"', k + key.size() + 3);
      if (v == std::string::npos) return "";
      ++v;
      std::string s;
      bool esc = false;
      while (v < line.size()) {
        char c = line[v];
        if (esc) {
          if (c == 'n') s += '\n';
          else if (c == 't') s += '\t';
          else if (c == 'r') s += '\r';
          else if (c == '"') s += '"';
          else if (c == '\\') s += '\\';
          else s += c;
          esc = false;
        } else if (c == '\\') {
          esc = true;
        } else if (c == '"') {
          return s;
        } else {
          s += c;
        }
        ++v;
      }
      return s;
    };
    std::string file = val("f");
    // o/l 是数字字段（"o":123），不能用字符串解析，直接从 `"key":` 后读整数
    auto num = [&](const std::string &key) -> long long {
      size_t k = line.find("\"" + key + "\":");
      if (k == std::string::npos) return -1;
      size_t v = k + key.size() + 3;
      while (v < line.size() &&
             (line[v] == ' ' || line[v] == '\t' || line[v] == '\r')) {
        ++v;
      }
      if (v >= line.size()) return -1;
      return std::strtoll(line.c_str() + v, nullptr, 10);
    };
    long long o = num("o"), l = num("l");
    long long d = num("d"), dl = num("dl");
    if (file.empty() || o < 0 || l < 0) continue;
    Rec r;
    r.offset = static_cast<uint64_t>(o);
    r.length = static_cast<uint32_t>(l);
    if (d > 0) r.dirOff = static_cast<uint64_t>(d);
    if (dl > 0) r.dirLen = static_cast<uint32_t>(dl);
    if (!appendPool(&pool, file, &r.keyOff, &r.keyLen)) continue;
    std::string absKey = val("a");
    if (!absKey.empty()) {
      r.absOff = static_cast<uint64_t>(pool.size());
      r.absLen = static_cast<uint32_t>(absKey.size());
      pool += absKey;
    }
    recs.push_back(r);
  }
  // 旧实现用 std::map 插入（同键后者覆盖）再按升序遍历建 norm_；这里排序时
  // 同键按 cache 行序取最后一条，保持同样的 last-wins 与字典序。
  sortAndDedupe(&recs, pool);

  recs_.swap(recs);
  pool_.swap(pool);
  mtime_ = newMtime;
  size_ = newSize;
  rebuildNorm();
  jsonPath_ = jsonPath;
  return true;
}

std::time_t CompileIndex::sourceMtime() const {
  struct stat st;
  if (stat(jsonPath_.c_str(), &st) == 0) return st.st_mtime;
  return 0;
}

long long CompileIndex::sourceSize() const {
  struct stat st;
  if (stat(jsonPath_.c_str(), &st) == 0)
    return static_cast<long long>(st.st_size);
  return -1;
}

bool CompileIndex::isStale() const {
  // mtime + size 双检：mtime 只有秒级精度，同秒内重写 json（改内容）靠
  // size 变化兜住，避免用旧 offset 读错条目。
  std::time_t cur = sourceMtime();
  if (cur == 0) return false;
  if (cur != mtime_) return true;
  return sourceSize() != size_;
}

}  // namespace logc
