// 大 compile_commands 基准（core-only，零 Clang 依赖，CI 性能门禁用）。
// 与 tools/gen_big_cc.py 的文件命名约定强耦合：D:/work/src/mod_<i>/file_<i>.cpp。
// 输出 JSON 计时 + 峰值 RSS；任一正确性校验失败退出 1。
// 用法: logcommenter_bench <db.json> <entries> [lookups=1000]
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "logengine/compile_index.h"

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#endif

namespace {

double nowMs() {
  return std::chrono::duration<double, std::milli>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

double peakRssMb() {
#ifdef _WIN32
  PROCESS_MEMORY_COUNTERS pmc;
  if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc))
    return static_cast<double>(pmc.PeakWorkingSetSize) / (1024.0 * 1024.0);
  return -1.0;
#else
  struct rusage ru;
  if (getrusage(RUSAGE_SELF, &ru) == 0)
    return static_cast<double>(ru.ru_maxrss) / 1024.0;  // Linux: KB
  return -1.0;
#endif
}

std::string entryPath(long long i) {
  return "D:/work/src/mod_" + std::to_string(i) + "/file_" +
         std::to_string(i) + ".cpp";
}

int fail(const char *msg) {
  std::fprintf(stderr, "bench FAIL: %s\n", msg);
  return 1;
}

}  // namespace

int main(int argc, char **argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: %s <db.json> <entries> [lookups]\n", argv[0]);
    return 2;
  }
  const std::string db = argv[1];
  const long long entries = std::atoll(argv[2]);
  const int lookups = argc > 3 ? std::atoi(argv[3]) : 1000;
  if (entries <= 0 || lookups <= 0) return fail("bad entries/lookups");

  // 冷扫：先删旧缓存，保证 build 走真实流式扫描
  const std::string cache = db + ".logc-idx";
  std::remove(cache.c_str());
  logc::CompileIndex idx;
  std::string err;
  double t0 = nowMs();
  if (!idx.build(db, &err)) return fail(err.c_str());
  double buildMs = nowMs() - t0;
  if (static_cast<long long>(idx.size()) != entries)
    return fail("entry count mismatch after build");

  t0 = nowMs();
  if (!idx.saveCache(cache)) return fail("saveCache failed");
  double saveMs = nowMs() - t0;

  logc::CompileIndex warm;
  t0 = nowMs();
  if (!warm.loadCache(cache, db)) return fail("loadCache failed");
  double loadMs = nowMs() - t0;
  if (static_cast<long long>(warm.size()) != entries)
    return fail("entry count mismatch after loadCache");

  // 随机 lookup（确定性 LCG）：内容必须含期望 file 路径（防 offset 错位）
  unsigned long long rng = 0x9E3779B97F4A7C15ULL;
  t0 = nowMs();
  for (int k = 0; k < lookups; ++k) {
    rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
    const long long i = static_cast<long long>((rng >> 33) %
                                               static_cast<unsigned long long>(entries));
    const std::string want = entryPath(i);
    std::string json;
    if (!warm.readEntry(want, &json)) return fail("readEntry miss");
    if (json.find(want) == std::string::npos)
      return fail("readEntry content mismatch (offset corrupted)");
  }
  double lookupAvgMs = (nowMs() - t0) / lookups;

  std::printf(
      "{\"entries\":%lld,\"build_ms\":%.1f,\"save_ms\":%.1f,"
      "\"load_ms\":%.1f,\"lookups\":%d,\"lookup_avg_ms\":%.4f,"
      "\"peak_rss_mb\":%.1f,\"ok\":true}\n",
      entries, buildMs, saveMs, loadMs, lookups, lookupAvgMs, peakRssMb());
  return 0;
}