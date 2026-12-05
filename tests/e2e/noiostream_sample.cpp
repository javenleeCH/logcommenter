// 回归（skia 真实工程坑）：主文件没有 iostream include 时注入 cout 观测行，
// 引擎必须自动补对应 include（带 obs-auto 标记），否则 apply 后编译不过；
// strip 须把自动 include 一并移除，字节级还原。
// 第二坑（SkFontMgr_win_dw.cpp）：EOF 处还有一条 include 时，自动补的头
// 必须落在文件头 include 块，而不是全文件最后一条 include 之后（否则排在
// 所有代码后面，apply 后编译不过）。文末这条 include 即该场景回归。
#include <utility>

int compute(int a, int b) {
  int sum = a + b;
  return sum;
}

#include <vector>