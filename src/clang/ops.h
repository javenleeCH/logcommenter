#pragma once
// 文件/目录级操作（--comment 批量、--strip）：CLI 与 MCP 共用。
// 输出与进程流解耦：json 承载协议输出，stderrMsg 承载 warning/error，
// code 承载退出码语义（0 成功 / 1 失败）。CLI 打印到 stdout/stderr，
// MCP 装进 tools/call 结果。
#include <string>

#include "../logengine/args.h"
#include "engine_clang.h"

namespace logc {

struct OpsResult {
  int code = 0;
  std::string json;
  std::string stderrMsg;
};

// --comment：a.file 为目录时递归批量（有条目走 AST、无条目文本降级），
// 单文件时走 runClangEngine。session 非空时索引常驻（MCP）。
OpsResult runCommentOps(const CliArgs &a, const std::string &exePath,
                        EngineSession *session);

// --strip：纯文本整行移除观测日志，文件/目录均可，无需 compile_commands。
OpsResult runStripOps(const CliArgs &a);

}  // namespace logc