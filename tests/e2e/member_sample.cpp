// 成员级展开（不改头文件）的 E2E 样例：无 operator<< 的 struct 逐个打印 public
// 成员；无 public 成员的 class 仍走地址兜底。布局与 tools/e2e_bgroup.py 的 Q 组
// 断言绑定，改动需同步脚本。
#include <iostream>
#include <string>
#include <vector>

struct Point {
  int x = 1;
  double y = 2.5;
  std::string tag = "p";
  std::vector<int> path{7, 8};
  int arr[2] = {3, 4};
  int bits : 3 = 2;
};

class Hidden {
  int secret = 5;

 public:
  int get() const { return secret; }
};

int main() {
  Point pt;
  Hidden h;
  return pt.x + static_cast<int>(pt.y) + h.get();
}
