// 表达式级观测（position 模式）的 E2E 样例：成员访问 / 下标 / 解引用。
// 布局与 tools/e2e_bgroup.py 的 P 组断言绑定，改动需同步脚本。
#include <iostream>
#include <string>
#include <vector>

struct Inner {
  int value = 3;
  std::string name = "in";
};

struct Outer {
  Inner inner;
  int arr[3] = {1, 2, 3};
  std::vector<int> nums{4, 5};
  int bump() { return ++inner.value; }
};

int main() {
  Outer o;
  int i = 1;
  int *p = &i;
  int idx = 0;
  o.inner.value = 7;
  int s = o.arr[i] + 1;
  int t = *p + 2;
  std::vector<int> v{1, 2, 3};
  int u = v[idx++];
  int w = o.bump();
  return s + t + u + w + static_cast<int>(o.nums.size());
}
