#pragma once
// CLI 参数解析：把 argv 解析为请求结构。纯逻辑，可独立单测。
#include <string>
#include <vector>

namespace logc {

enum class Action { kInject, kComment, kStrip, kNone };

struct CliArgs {
  Action action = Action::kNone;
  std::string file;
  std::string var;  // inject 用：选中的变量名
  int line = -1;    // inject/comment 用：选中行（1-based）
  int col = -1;     // inject 用：选中列（1-based）
  // 多目标（MCP inject 的 vars[]/positions[]；CLI 单 --var/--position 由
  // parseArgs 同步填充为单元素）。引擎按这两个集合匹配：positions 非空走
  // 位置模式（任一位置命中即可），否则按 vars 名字集合匹配声明。
  // var/line/col 保留给文本降级路径（templateFallback）与 CLI 兼容。
  std::vector<std::string> vars;
  std::vector<std::pair<int, int>> positions;
  std::string compileJson;  // compile_commands.json 路径
  std::string marker =
      "pengtest";    // comment 用：日志标记字符串（--marker 自定义）
  std::string tmpl;  // inject 用：观测日志模板（--template，{var}/{expr}/{type}
                     // 占位符；空 = 内置 std::cout 形式）
  bool friend_ =
      false;  // inject 用：对象不可流式且为用户可改的非模板类时，在类内注入
              // friend operator<< 声明（改类所在头文件），非 inline 定义
              // 追加到当前主文件末尾（需用户显式确认）
  bool write =
      false;         // --write：edit 直接写入目标文件（含跨文件 friend 头文件）
  bool mcp = false;  // --mcp：stdio JSON-RPC 服务模式（AST 常驻，CLI 保留）
  bool internalPch = false;  // 隐藏内部旗标 --logc-internal-pch：构建 PCH 缓存
                             // 后退出（由引擎后台 detach 自调用，非用户接口）
  bool prewarm = false;  // --prewarm：同步预热 PCH 前置头缓存后退出（公开入口，
                         // 与 --logc-internal-pch 同一构建路径；不产出 edit）
  bool version = false;  // --version：打印版本后退出 0（优先于其他动作）
  bool help = false;
  std::string error;  // 非空表示解析失败
};

// 解析命令行。失败返回 error 非空。
CliArgs parseArgs(int argc, const char **argv);

// 解析 "line:col" 形式的选区；返回 true 且写 line/col
bool parsePosition(const std::string &pos, int *line, int *col);

// 从编译命令行参数中剥离与目标源文件重复的源文件 token。
// MSVC(CMake) compile_commands 的 command 字段常自带源文件路径 + /Fo 输出参数，
// 而 ClangTool 又会把 --file 的源文件注入一次，导致"多个输入 + /Fo 单输出"冲突
// （cannot specify '/Fo' when compiling multiple source files）。返回过滤后的参数。
std::vector<std::string> stripSourceFileArg(
    const std::vector<std::string> &args, const std::string &sourceFile);

}  // namespace logc
