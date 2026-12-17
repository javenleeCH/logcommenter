// B 组系统测试专用源（R 场景）：命名空间类 friend 注入。
// 头文件先于 <iostream> include：头文件本身缺 <ostream>，friend 声明需要
// 引擎自动补 include，否则 std::ostream 未声明、编译不过。
#include "ns_friend_widget.h"
#include <iostream>
#include <string>

int main() {
  app::detail::Gadget g;
  return g.level;
}
