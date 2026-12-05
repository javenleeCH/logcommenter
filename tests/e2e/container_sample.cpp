#include <iostream>
#include <vector>
#include <map>
#include <string>

// 容器观测 E2E 样例：vector/map/嵌套容器应生成内容打印（IIFE + <sstream>），
// 不再落地址兜底。
int main() {
  std::vector<int> nums = {1, 2, 3};
  std::map<std::string, int> ages = {{"a", 1}};
  std::vector<std::vector<int>> grid = {{1}, {2, 3}};
  return static_cast<int>(nums.size());
}