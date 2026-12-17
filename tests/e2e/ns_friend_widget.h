#pragma once
// B 组系统测试专用头（R 场景）：命名空间里的类 + 头文件不含 <ostream>。
// 验证 --friend 注入在真实工程形态下仍可编译：
//   1) friend 声明用到 std::ostream → 头文件缺 <ostream> 时引擎应自动补
//      一条 include（带 obs-auto 标记）；
//   2) 类的定义在命名空间里 → friend 定义必须包回同一命名空间并写限定类型名
//      （否则 ADL 找不到 / 参数类型不可见）；
//   3) 注入行带 obs-friend 标记 → --strip 可整行撤销、字节级还原。
namespace app {
namespace detail {
  struct Gadget {
    int level = 1;
  };
}  // namespace detail
}  // namespace app
