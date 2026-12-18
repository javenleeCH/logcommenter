#pragma once
// Clang 适配层：基于 LibTooling 在指定源文件上执行 inject/comment，产出 TextEdit。
// 依赖 Clang/LibTooling，由 CMake 的 LOGCOMMENTER_BUILD_AST 控制是否构建。
#include <string>
#include <vector>

#include "../logengine/args.h"
#include "../logengine/text_edit.h"

namespace logc {

// MCP 服务会话：常驻 compile_commands 索引 + 探查过 TU 的 AST 缓存（LRU）。
// CLI 模式不创建会话（runClangEngine 传 nullptr），行为与进程生命周期不变。
// 会话只持有索引与已解析 AST，不做后台任务；AST 缓存键 = 文件绝对路径 +
// 清洗后编译参数哈希 + 主文件 mtime/size，任一变化即重建（clang 无增量
// Sema，文件改后必须重 parse——与 clangd 同模型）。
struct EngineSession;
EngineSession *createEngineSession();
void destroyEngineSession(EngineSession *s);

// 会话运行统计（MCP stats 工具 / 调优可观测性）：缓存占用与预算、命中/未命中、
// 逐出次数、成功 parse 次数、降级次数、常驻索引数。只读快照；session 为空返回零值。
struct EngineSessionStats {
  size_t cacheEntries = 0;  // 当前 LRU 中缓存的 AST 数
  size_t cacheCap = 0;      // 条数上限（LOGC_AST_CACHE_MAX）
  size_t usedBytes = 0;     // 缓存 AST 估算成本合计（解析前后 RSS 差之和）
  size_t budgetBytes = 0;   // 内存预算（LOGC_AST_CACHE_MB，0 = 不限）
  size_t cacheHits = 0;     // 命中缓存只重跑 matcher 的次数
  size_t cacheMisses = 0;   // 未命中（需要 parse / 回退）的次数
  size_t evictions = 0;     // 因超条数/预算/键失效被驱逐的 AST 数
  size_t parses = 0;        // 成功构建 ASTUnit 的次数
  size_t fallbacks = 0;     // 文本模板降级次数（含条目缺失/解析失败）
  size_t indexes = 0;       // 常驻 compile_commands 索引数
};
EngineSessionStats engineSessionStats(const EngineSession *s);

// 构建 --file 的 PCH 缓存（<compileJson>.logc-pch/）：由 runClangEngine 在缓存
// 缺失时 detach 自调用（--logc-internal-pch 隐藏旗标），也可显式调用预热。
// 成功返回 true；err 承载失败原因。
bool buildPchCache(const CliArgs &args, const std::string &compileJson,
                   const std::string &exePath, std::string *err);

// 对 file 执行 args 指定的动作；编译参数从 compileJson（compile_commands.json）
// 中按偏移索引精准取一条，不加载全量。exePath 为当前可执行文件路径（argv[0]），
// 用于运行时定位随包分发的 clang 内置头目录（clang-headers），不依赖构建机路径。
// 成功返回 true 并把改动写入 edits。
// 查不到编译条目时按规划 §6.1 降级为模板日志（不中断操作）：edits 仍可能有
// 内容，warn 承载给用户的提示（非空时调用方应转发到 stderr/插件提示）。
// session 非空时走服务模式：索引常驻 + AST 缓存命中只重跑 matcher。
bool runClangEngine(const CliArgs &args, const std::string &compileJson,
                    const std::string &exePath, std::vector<TextEdit> *edits,
                    std::string *err, std::string *warn = nullptr,
                    EngineSession *session = nullptr);

}  // namespace logc
