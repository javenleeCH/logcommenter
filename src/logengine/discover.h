#pragma once
// compile_commands.json 自动探测：未显式指定时，自目标文件所在目录逐级向上查找。
// 纯逻辑（std::filesystem），零 Clang 依赖，可独立单测。
#include <string>

namespace logc {

// 自 startPath 起逐级向上探测 compile_commands.json。
//   * startPath 可以是文件（取其父目录）或目录；相对路径按当前工作目录解析；
//   * 命中返回该文件的绝对路径（就近优先），未命中返回空串；
//   * maxLevels 限制向上层数（防御性上限，到文件系统根即停）。
std::string discoverCompileCommands(const std::string &startPath,
                                    int maxLevels = 64);

}  // namespace logc
