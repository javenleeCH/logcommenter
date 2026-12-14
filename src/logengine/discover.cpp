#include "discover.h"

#include <filesystem>

namespace logc {

std::string discoverCompileCommands(const std::string &startPath,
                                    int maxLevels) {
  namespace fs = std::filesystem;
  std::error_code ec;
  fs::path dir = startPath.empty() ? fs::current_path(ec) : fs::path(startPath);
  if (ec) return "";
  // 相对路径按 cwd 解析后再向上走：否则 "src/a.cpp" 走到相对路径顶层就停了，
  // 够不到 <cwd>/build/compile_commands.json。
  dir = fs::absolute(dir, ec);
  if (ec) return "";
  if (!fs::is_directory(dir, ec)) dir = dir.parent_path();
  for (int i = 0; i < maxLevels && !dir.empty(); ++i) {
    fs::path cand = dir / "compile_commands.json";
    if (fs::is_regular_file(cand, ec)) return cand.string();
    fs::path parent = dir.parent_path();
    if (parent.empty() || parent == dir) break;  // 到文件系统根
    dir = parent;
  }
  return "";
}

}  // namespace logc
