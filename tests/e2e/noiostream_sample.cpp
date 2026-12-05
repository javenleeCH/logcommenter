// 回归（skia 真实工程坑）：主文件没有 iostream include 时注入 cout 观测行，
// 引擎必须自动补对应 include（带 obs-auto 标记），否则 apply 后编译不过；
// strip 须把自动 include 一并移除，字节级还原。
#include <utility>

int compute(int a, int b) {
  int sum = a + b;
  return sum;
}