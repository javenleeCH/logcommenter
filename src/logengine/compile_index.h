#pragma once
// 偏移索引：将 compile_commands.json 中每个 file 条目映射到 (offset, length)。
// 构建 = 一次性流式扫描；查询 = seek+read 原文件那一条，O(1)，不加载全量。
//
// 内存布局（N1 优化）：不再使用 std::map<std::string, Entry> +
// std::map<std::string, std::string>（每条目一个红黑树节点 + 多份堆字符串，
// 50 万条时索引自身就占 ~200MB）。改为紧凑的「排序数组 + 连续字符串池」：
//   recs_  定长 Rec（48B/条，POD，无指针无堆分配），按原始 file 键字典序
//          排序且键唯一——与旧 std::map 的迭代序完全一致（缓存输出逐字节
//          不变），精确查找 O(log n) 二分。
//   pool_  全部原始键 + absKey 的连续字节池（Rec 只存偏移/长度）。
//   norm_  归一键表 NormRef（16B/条）：按归一键排序的数组，value 是记录
//          下标（order >> 1）而不是原始键字符串；归一后的键与原始键字节
//          相同时最高位标记零拷贝指向 pool_，不同才写入 normPool_。
// build 直接流式写入紧凑存储（不再先攒一整份 vector<FileEntry> 再搬进
// map），排序去重后原地复用；查询仍为 O(log n)。
#include <cstdint>
#include <ctime>
#include <string>
#include <string_view>
#include <vector>

namespace logc {

class CompileIndex {
 public:
  // 单条目索引（保留的公开视图类型，兼容旧调用方；内部存储不再按此布局，
  // 见文件头与类尾的内存布局说明）。
  // dirLen == 0 表示该条目没有提取到 directory，相对路径兜底将退化。
  struct Entry {
    size_t offset = 0;
    size_t length = 0;
    size_t dirOff = 0;
    size_t dirLen = 0;
    // 相对 file 条目预计算的绝对归一键（directory 拼接 + absolutePath +
    // normalizeCompare）。真实 gn/CMake db 常存相对路径（skia 3347 条全是），
    // 没有它绝对路径查询会落进逐条 seek+read 的线性兜底（实测 ~100ms）。
    std::string absKey;
  };

  // 流式扫描 jsonPath，建立 file -> Entry 索引。offset 指向条目 '{'，
  // length 覆盖该条目 JSON（含闭合 '}'）。失败返回 false 并写 err。
  bool build(const std::string &jsonPath, std::string *err = nullptr);

  // 查询某文件条目的字节区间；未命中返回 false
  bool locate(const std::string &file, size_t *offset, size_t *length) const;

  // 读取该文件的原始条目 JSON 文本（seek+read，不加载全量文件）。
  // file 可为相对路径：未精确命中时按"绝对路径 + 条目 directory 拼接"兜底匹配。
  bool readEntry(const std::string &file, std::string *entryJson) const;

  // 持久化索引到 cachePath（JSON lines），供下次直接加载，避免重扫 1GB
  bool saveCache(const std::string &cachePath) const;

  // 从 cachePath 加载索引；jsonPath 为 compile_commands.json 路径（用于 mtime 失效判断）
  bool loadCache(const std::string &cachePath, const std::string &jsonPath);

  size_t size() const { return recs_.size(); }
  const std::string &path() const { return jsonPath_; }

  // 索引是否过期（compile_commands.json 的 mtime 或大小变化）
  bool isStale() const;

  // 当前 JSON 文件的 mtime（已过期或不存在返回 0）
  std::time_t sourceMtime() const;

  // 当前 JSON 文件的字节大小（不存在返回 -1）
  long long sourceSize() const;

 private:
  // 紧凑条目记录（48B）：偏移/长度指向原 JSON 与 pool_，无指针无堆分配。
  struct Rec {
    uint64_t offset = 0;  // 条目 '{' 在 json 中的字节偏移
    uint64_t dirOff = 0;  // directory 值原文在 json 中的偏移
    uint64_t keyOff = 0;  // 原始 file 键在 pool_ 中的偏移
    uint64_t absOff = 0;  // absKey 在 pool_ 中的偏移（absLen == 0 表示无）
    uint32_t length = 0;  // 条目 JSON 字节数（含闭合 '}'）
    uint32_t dirLen = 0;  // directory 值原文长度（0 = 未提取到）
    uint32_t keyLen = 0;
    uint32_t absLen = 0;
  };
  // 归一键引用（16B）：off 最高位为 1 表示指向 pool_（原始键归一后与自身
  // 相同 / absKey 本身已是归一键，零拷贝），为 0 指向 normPool_。
  // order = recs_ 下标 * 2 + (0 = 原始键的归一键，1 = absKey)：既记录插入
  // 顺序（排序时同键按 order 升序 → first-wins 与旧 norm_.emplace 一致），
  // 又能直接反查记录。
  struct NormRef {
    uint64_t off = 0;
    uint32_t len = 0;
    uint32_t order = 0;
  };

  // 按已知 (offset,length) seek+read 单条条目
  bool readAt(size_t offset, size_t length, std::string *entryJson) const;
  // pool_ 中的原始键 / absKey 视图
  std::string_view keyOf(const Rec &r) const;
  std::string_view absKeyOf(const Rec &r) const;
  // 归一键视图（按最高位选择 pool_ / normPool_）
  std::string_view normKeyOf(const NormRef &r) const;
  // 精确命中（按原始键二分）；未命中返回 nullptr
  const Rec *findExact(std::string_view file) const;
  // 归一命中（按归一键二分）；未命中返回 nullptr
  const Rec *findNormalized(std::string_view normalized) const;
  // 重建归一化查找表（normalizeCompare 后的键 → 记录下标）。readEntry 的
  // 归一匹配必须 O(log n)：逐条 normalizeCompare 线性扫描在 1GB 级条目数
  // （数十万）下每次查询都要归一全部路径，"秒级定位"不成立。
  void rebuildNorm();
  // 流式扫描 json 并直接写入紧凑存储（recs/pool）；不保留中间 FileEntry 数组。
  static bool scanEntries(const std::string &path, std::vector<Rec> *recs,
                          std::string *pool, std::string *err);
  // 按原始键排序、同键 last-wins 去重（与旧 idx_[key] = ... 覆盖语义一致）。
  static void sortAndDedupe(std::vector<Rec> *recs, const std::string &pool);

  std::string jsonPath_;
  std::vector<Rec> recs_;      // 按原始键排序且唯一（二分查找）
  std::string pool_;           // 原始键 + absKey 字节池
  std::vector<NormRef> norm_;  // 归一键表（按归一键排序、first-wins 去重）
  std::string normPool_;       // 与原始键字节不同的归一键
  std::time_t mtime_ = 0;
  // 文件大小：mtime 秒级精度下同秒重写（改内容）检测不到，补 size 双保险。
  long long size_ = 0;
};

}  // namespace logc
