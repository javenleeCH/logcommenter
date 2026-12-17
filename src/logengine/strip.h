#pragma once
// --strip：按工具观测标记约定整行移除观测日志（纯逻辑，零 Clang 依赖）。
// 约定：观测行的字符串字面量以 "[obs] 开头（内置模板与自定义模板都应保留
// 该前缀，strip/幂等共用）；引擎自动补的 include 行带 // [obs-auto] 标记、
// --friend 注入的声明/定义行带 // [obs-friend] 标记，一并删除。整行删除，
// 不解析 AST。
#include <string>
#include <vector>

#include "text_edit.h"

namespace logc {

// data 为文件内容（BOM 由调用方剥离，坐标与 templateFallback/file_apply 一致）。
// 产出区间删除 TextEdit（text 为空）：
//   有换行的行 L：[L:1, L+1:1)；
//   末行无换行：从上一行行尾删到本行行尾（连同换行符），首行则 [1:1, 1:len+1)。
std::vector<TextEdit> stripObsEdits(const std::string &data);

}  // namespace logc