#include "ops.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <vector>

#include "../logengine/file_apply.h"
#include "../logengine/strip.h"
#include "../logengine/text_edit.h"

namespace logc {
namespace {

bool isCommentableFile(const std::filesystem::path &p) {
  static const char *kExts[] = {".c",   ".cc",  ".cpp", ".cxx", ".C",
                                ".h",   ".hh",  ".hpp", ".hxx", ".inl"};
  const std::string e = p.extension().string();
  for (const char *x : kExts)
    if (e == x) return true;
  return false;
}

// 递归枚举目录内 C/C++ 源/头文件（跳过隐藏目录与 node_modules），排序保证
// 输出确定性。--comment 批量与 --strip 共用。
std::vector<std::filesystem::path> collectSourceFiles(const std::string &dir) {
  namespace fs = std::filesystem;
  std::vector<fs::path> files;
  std::error_code ec;
  fs::recursive_directory_iterator it(dir, ec), end;
  for (; !ec && it != end; it.increment(ec)) {
    const std::string name = it->path().filename().string();
    if (it->is_directory(ec)) {
      if (!name.empty() && (name[0] == '.' || name == "node_modules"))
        it.disable_recursion_pending();
      continue;
    }
    if (isCommentableFile(it->path())) files.push_back(it->path());
  }
  std::sort(files.begin(), files.end());
  return files;
}

}  // namespace

OpsResult runCommentOps(const CliArgs &a, const std::string &exePath,
                        EngineSession *session) {
  namespace fs = std::filesystem;
  OpsResult r;
  std::error_code fec;
  if (!fs::is_directory(a.file, fec)) {
    // 单文件：与 inject 同一引擎入口
    std::vector<TextEdit> edits;
    std::string err, warn;
    if (!runClangEngine(a, a.compileJson, exePath, &edits, &err, &warn,
                        session)) {
      r.code = 1;
      r.stderrMsg = "error: " + err + "\n";
      return r;
    }
    if (!warn.empty()) r.stderrMsg += "warning: " + warn + "\n";
    if (a.write) {
      WriteResult wr = applyEditsToFiles(a.file, edits);
      if (!wr.ok) {
        r.code = 1;
        r.stderrMsg += "error: --write: " + wr.error + "\n";
        return r;
      }
    }
    r.json = editsToJson(a.file, edits);
    return r;
  }
  // 目录批量：单文件失败只警告不中断，全部失败才 code=1。
  const std::vector<fs::path> files = collectSourceFiles(a.file);
  std::vector<TextEdit> all;
  int failed = 0;
  for (const fs::path &f : files) {
    CliArgs per = a;
    per.file = f.string();
    std::vector<TextEdit> edits;
    std::string err, warn;
    if (!runClangEngine(per, a.compileJson, exePath, &edits, &err, &warn,
                        session)) {
      r.stderrMsg += "warning: skip " + per.file + ": " + err + "\n";
      ++failed;
      continue;
    }
    if (!warn.empty()) r.stderrMsg += "warning: " + warn + "\n";
    for (TextEdit &e : edits) {
      if (e.file.empty()) e.file = per.file;  // 批量输出必须带文件分组
      all.push_back(e);
    }
  }
  if (!files.empty() && failed == static_cast<int>(files.size())) {
    r.stderrMsg += "error: all " + std::to_string(failed) + " files failed\n";
    r.code = 1;
    return r;
  }
  if (a.write) {
    WriteResult wr = applyEditsToFiles(a.file, all);
    if (!wr.ok) {
      r.stderrMsg += "error: --write: " + wr.error + "\n";
      r.code = 1;
      return r;
    }
  }
  r.json = all.empty() ? "[]\n" : editsToJson(a.file, all);
  return r;
}

OpsResult runStripOps(const CliArgs &a) {
  namespace fs = std::filesystem;
  OpsResult r;
  std::error_code ec;
  const bool batch = fs::is_directory(a.file, ec);
  const std::vector<fs::path> files =
      batch ? collectSourceFiles(a.file) : std::vector<fs::path>{a.file};
  std::vector<TextEdit> all;
  int failed = 0;
  for (const fs::path &f : files) {
    std::ifstream in(f, std::ios::binary);
    if (!in) {
      r.stderrMsg += "warning: skip " + f.string() + ": cannot read\n";
      ++failed;
      continue;
    }
    std::string data((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
    // BOM 与 templateFallback/file_apply 一致：坐标从 BOM 之后起算
    if (data.size() >= 3 && (unsigned char)data[0] == 0xEF &&
        (unsigned char)data[1] == 0xBB && (unsigned char)data[2] == 0xBF)
      data = data.substr(3);
    for (TextEdit &e : stripObsEdits(data)) {
      if (batch) e.file = f.string();
      all.push_back(e);
    }
  }
  if (!files.empty() && failed == static_cast<int>(files.size())) {
    r.stderrMsg += "error: all " + std::to_string(failed) + " files failed\n";
    r.code = 1;
    return r;
  }
  if (a.write) {
    WriteResult wr = applyEditsToFiles(a.file, all);
    if (!wr.ok) {
      r.stderrMsg += "error: --write: " + wr.error + "\n";
      r.code = 1;
      return r;
    }
  }
  r.json = (batch && all.empty()) ? "[]\n" : editsToJson(a.file, all);
  return r;
}

}  // namespace logc