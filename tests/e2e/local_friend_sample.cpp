// B 组系统测试专用源（R 场景）：局部类不能注入 friend（C++ 要求局部类的
// friend 函数在类内定义），--friend 应跳过、回退到成员级展开。
#include <iostream>
#include <string>

int main() {
  struct Local {
    int level = 1;
  };
  Local l;
  return l.level;
}
