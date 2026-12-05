#pragma once
#include <string>

namespace logc {

// MCP stdio 服务（JSON-RPC 2.0，按行分帧）。stdout 只承载协议消息，
// 日志/计时走 stderr。三个 tool：inject / comment / strip，参数镜像 CLI。
// 会话内索引常驻 + 探查过的 TU AST 缓存（LRU）；stdin EOF 返回 0。
int runMcpServer(const std::string &exePath);

}  // namespace logc