// Clang 适配层实现：LibTooling 单文件处理，偏移索引精准取编译参数。
#include "engine_clang.h"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>
#include <set>

#include <llvm/ADT/SmallVector.h>

#ifdef _WIN32
#include <process.h>  // _getpid
#ifndef NOMINMAX
#define NOMINMAX  // windows.h 的 min/max 宏会破坏 LLVM 头（numeric_limits::max()）
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>    // GetProcessMemoryInfo（AST 缓存成本估算）
#else
#include <unistd.h>   // getpid / sysconf
#endif

#include <filesystem>
#include <fstream>
#include <list>

#include "../logengine/compile_index.h"
#include "../logengine/format_table.h"
#include "../logengine/args.h"
#include "../logengine/preamble.h"
#include "type_format.h"
#include "clang/AST/ASTConsumer.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/Expr.h"
#include "clang/ASTMatchers/ASTMatchFinder.h"
#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/DiagnosticIDs.h"
#include "clang/Basic/DiagnosticOptions.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Basic/Version.h"
#include "clang/Driver/CreateInvocationFromArgs.h"
#include "clang/Frontend/ASTUnit.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/CompilerInvocation.h"
#include "clang/Frontend/FrontendActions.h"
#include "clang/Lex/Lexer.h"
#include "clang/Rewrite/Core/Rewriter.h"
#include "clang/Serialization/PCHContainerOperations.h"
#include "clang/Tooling/CompilationDatabase.h"
#include "clang/Tooling/JSONCompilationDatabase.h"
#include "clang/Tooling/Tooling.h"
#include "llvm/Support/VirtualFileSystem.h"

using namespace clang;
using namespace clang::ast_matchers;
using namespace clang::tooling;

namespace logc {
namespace {

// LOGC_TIMING=1：分阶段耗时打到 stderr（诊断用，不进 JSON 协议）。
// mark 输出"上一标记到此刻"的耗时；total 输出全程。
struct PhaseTimer {
  bool on = std::getenv("LOGC_TIMING") != nullptr;
  std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
  std::chrono::steady_clock::time_point last = t0;
  void mark(const char *name) {
    if (!on) return;
    auto now = std::chrono::steady_clock::now();
    std::fprintf(stderr, "[timing] %-16s %8.1f ms\n", name,
                 std::chrono::duration<double, std::milli>(now - last).count());
    last = now;
  }
  void total() {
    if (!on) return;
    auto now = std::chrono::steady_clock::now();
    std::fprintf(stderr, "[timing] %-16s %8.1f ms\n", "TOTAL",
                 std::chrono::duration<double, std::milli>(now - t0).count());
  }
};
PhaseTimer *g_timer = nullptr;  // 单线程 CLI；EngineAction 回调用

// 取 loc 所在行的前导空白（真实缩进，跟随上下文）。
std::string lineIndentAt(const SourceManager &SM, SourceLocation loc) {
  unsigned line = SM.getSpellingLineNumber(loc);
  FileID fid = SM.getFileID(loc);
  SourceLocation ls = SM.translateLineCol(fid, line, 1);
  bool invalid = false;
  const char *data = SM.getCharacterData(ls, &invalid);
  if (invalid || !data) return "";
  std::string ind;
  for (int i = 0; i < 128 && data[i] != '\0'; ++i) {
    char c = data[i];
    if (c == ' ' || c == '\t') ind += c;
    else break;
  }
  return ind;
}

// 行尾收敛：把插入点从"';'/'{' 之后"移到行尾（行尾空白/注释之后）。
// 否则行尾注释会被带到观测行上，strip 整行删除时原注释一并丢失，
// 字节级还原破坏（CLI/MCP 同一语义）。规则：
//   - 跳过空格/制表符；遇换行停（插到换行符之前，CRLF 保持）；
//   - // 行注释跳到行尾；/* 块注释跳过 */（可跨行）；
//   - 后面是真实代码（同行人另一条语句）：保持原插入点（旧语义；
//     同行后续代码被带到观测行属既有限制，罕见）；未闭合块注释同理。
SourceLocation skipTrailingCommentAndSpace(SourceManager &SM,
                                           SourceLocation at) {
  if (at.isInvalid()) return at;
  bool invalid = false;
  const char *data = SM.getCharacterData(at, &invalid);
  if (invalid || !data) return at;
  const char *p = data;
  while (*p) {
    if (*p == ' ' || *p == '\t') { ++p; continue; }
    if (*p == '\r' || *p == '\n') break;
    if (p[0] == '/' && p[1] == '/') {
      while (*p && *p != '\r' && *p != '\n') ++p;
      break;
    }
    if (p[0] == '/' && p[1] == '*') {
      const char *close = std::strstr(p + 2, "*/");
      if (!close) return at;
      p = close + 2;
      continue;
    }
    return at;  // 真实代码：保持旧插入点
  }
  return at.getLocWithOffset(static_cast<int>(p - data));
}

// 把任意文本安全嵌入 C++ 字符串字面量（类型名可能含 '\' 或 '"'）。
std::string cStringLiteralBody(const std::string &s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (char c : s) {
    if (c == '\\' || c == '"') out += '\\';
    out += c;
  }
  return out;
}

// 从某条语句向上找最近的 enclosing FunctionDecl（全局变量观测点定位）。
const FunctionDecl *enclosingFunction(ASTContext &Ctx, const Stmt *s) {
  llvm::SmallVector<const Stmt *, 16> stack;
  stack.push_back(s);
  while (!stack.empty()) {
    const Stmt *cur = stack.pop_back_val();
    for (auto &p : Ctx.getParents(*cur)) {
      if (const auto *FD = p.get<FunctionDecl>()) return FD;
      if (const auto *st = p.get<Stmt>()) stack.push_back(st);
    }
  }
  return nullptr;
}

// 幂等探测：data 起点之后至多 256 字符 / 两个换行内是否已出现 marker。
bool textHasMarker(const char *data, const std::string &marker) {
  if (!data || marker.empty()) return false;
  int newlines = 0;
  for (int i = 0; i < 256 && data[i] != '\0'; ++i) {
    if (data[i] == '\n' && ++newlines > 2) break;
    if (data[i] == marker[0] &&
        std::strncmp(data + i, marker.c_str(), marker.size()) == 0)
      return true;
  }
  return false;
}

// 收集插入点（SourceLocation + 文本），文件处理结束后统一转 TextEdit。
// inserts   —— 主文件（--file）内的观测日志插入
// friendInserts —— 跨文件（类所在头文件）的 friend operator<< 注入
struct Collector {
  std::vector<std::pair<SourceLocation, std::string>> inserts;
  std::vector<std::pair<SourceLocation, std::string>> friendInserts;
  // friend 函数定义（非 inline，放主文件 .cpp 末尾；与类内 friend 声明配对）
  std::vector<std::string> friendDefs;
  // 观测表达式用到 std::ostringstream（容器内容打印）：主文件缺 <sstream>
  // 时在 EndSourceFileAction 补一条 include edit。
  bool needsSstream = false;
};

class Observer : public MatchFinder::MatchCallback {
 public:
  Observer(const CliArgs &args, Collector *c) : args_(args), col_(c) {}

  void run(const MatchFinder::MatchResult &res) override {
    // 预收集：inject 模式下先收 TU 内可见的全部 operator<< 声明，供类型实查
    if (const auto *FD = res.Nodes.getNodeAs<FunctionDecl>("op_shift")) {
      shiftOps_.push_back(FD);
      return;
    }
    if (args_.action == Action::kComment) {
      handleComment(res);
    } else if (args_.action == Action::kInject) {
      handleInject(res);
    }
  }

 private:
  const CliArgs &args_;
  Collector *col_;
  std::set<const VarDecl *> seen_;  // 已注入变量（canonical decl），position 模式去重
  // 已注入 friend 声明的类（canonical decl）：同一类多个变量只声明/定义一次，
  // 否则会生成重复函数定义（重定义错误）。
  std::set<const Decl *> friended_;
  std::set<unsigned> commentedLines_;  // 已注释行号（同一行多条日志只插一份 "// "）
  std::vector<const FunctionDecl *> shiftOps_;  // TU 内可见的 operator<< 声明

  bool isTarget(const StringLiteral *Str) const {
    return Str->getString().find(args_.marker) != StringRef::npos;
  }

  // 判定类型是否是可流式输出目标（operator<< 实查）：遍历 TU 内可见的
  // operator<< 自由函数，要求第一参数是 std::ostream 系、第二参数与本变量
  // 类型兼容（const T&/T 或模板参数）。ADL 重载若在本 TU 不可见则探测不到，
  // 保守降级为不可流式（与 clangd 行为近似：在可见声明范围内决议）。
  static bool isOStreamType(const ASTContext &Ctx, QualType t) {
    t = t.getNonReferenceType().getUnqualifiedType();
    const auto *RT = t->getAs<RecordType>();
    if (!RT) return false;
    std::string n = RT->getDecl()->getNameAsString();
    // std::ostream 是 std::basic_ostream<char, char_traits<char>> 的别名
    return n == "basic_ostream" || n == "ostream";
  }

  bool isStreamableViaOperator(const ASTContext &Ctx,
                               QualType varType) const {
    QualType vt = varType.getNonReferenceType().getUnqualifiedType();
    for (const FunctionDecl *FD : shiftOps_) {
      if (FD->getNumParams() < 2) continue;
      if (!isOStreamType(Ctx, FD->getParamDecl(0)->getType())) continue;
      QualType p1 =
          FD->getParamDecl(1)->getType().getNonReferenceType().getUnqualifiedType();
      // 模板参数（template<typename T>）接受任意类型
      if (p1->isTemplateTypeParmType() || p1->isDependentType()) return true;
      if (Ctx.hasSameType(p1, vt)) return true;
      // 跨 typedef / 命名空间拼写的字符串近似（保守：只在核心类型名相同时命中）
      if (simplifyType(p1.getAsString()) == simplifyType(vt.getAsString()))
        return true;
    }
    return false;
  }

  // 判定 Record 是否模板（primary 模板定义或任意特化）。
  // RecordDecl::isTemplated() 对隐式实例化特化（如 Box<int>）在某些 LLVM 版本
  // 返回 false，会把 `const Box&`（缺模板参数）的非法 friend 注入模板类。
  // 这里用描述模板 + 特化种类双判，覆盖 primary 定义与全部特化形态。
  static bool isTemplatedRecord(const RecordDecl *RD) {
    if (const auto *CXX = dyn_cast<CXXRecordDecl>(RD)) {
      if (CXX->getDescribedClassTemplate()) return true;
      return CXX->getTemplateSpecializationKind() != TSK_Undeclared;
    }
    return false;
  }

  // 类内是否已有 operator<<（friend 声明或成员）。幂等：已注入过 friend 就不再注入。
  static bool recordHasStreamOperator(const RecordDecl *RD) {
    for (const Decl *D : RD->decls()) {
      if (const auto *FD = dyn_cast<FunctionDecl>(D)) {
        if (FD->getDeclName().getAsString() == "operator<<") return true;
      }
      if (const auto *Fr = dyn_cast<FriendDecl>(D)) {
        if (const NamedDecl *ND = Fr->getFriendDecl())
          if (ND->getDeclName().getAsString() == "operator<<") return true;
      }
    }
    return false;
  }

  // 类内 friend **声明**（规划 §4.1 已拍板方案：声明进类定义、函数定义放 .cpp
  // 且非 inline）。类名取自定义处；非模板、有完整定义的 Record 才支持。
  static std::string friendDeclText(const std::string &tname,
                                    const std::string &indent) {
    return "\n" + indent + "  friend std::ostream& operator<<(std::ostream& _os, const " +
           tname + "& _v);\n" + indent;
  }

  // 非 inline friend 函数**定义**（追加到主文件 .cpp 末尾），函数体读取并
  // 打印该对象的私有成员值：可流式成员直接取值；其余（容器/自定义不可流式
  // 类型）回退为地址 + 类型名，保证生成代码总能编译。
  std::string friendDefText(ASTContext &Ctx, const RecordDecl *RD) const {
    const std::string tname = RD->getNameAsString();
    std::string rhs = "\"" + cStringLiteralBody(tname) + "{\"";
    bool any = false;
    for (const FieldDecl *FD : RD->fields()) {
      const std::string fname = FD->getNameAsString();
      if (fname.empty()) continue;  // 匿名结构/联合成员：无稳定名字，跳过
      const QualType ft = FD->getType();
      const std::string expr = "_v." + fname;
      AstFormat fmt = formatForQualType(Ctx, ft, expr);
      if (!fmt.streamable && isStreamableViaOperator(Ctx, ft)) {
        fmt.streamable = true;
        fmt.expr = expr;
        fmt.needsSstream = false;
      }
      // 不可流式的位域成员取不了地址（&_v.bitfield 非法），跳过该成员
      if (!fmt.streamable && FD->isBitField()) continue;
      if (fmt.needsSstream) col_->needsSstream = true;
      if (any) rhs += " << \", \"";
      any = true;
      if (fmt.streamable) {
        rhs += " << \"" + cStringLiteralBody(fname) + "=\" << " + fmt.expr;
      } else {
        rhs += " << \"" + cStringLiteralBody(fname) + "(" +
               cStringLiteralBody(ft.getAsString()) + ")@\" << (const void*)&" +
               expr;
      }
    }
    rhs += " << \"}\"";
    return "std::ostream& operator<<(std::ostream& _os, const " + tname +
           "& _v) {\n  _os << " + rhs + ";\n  return _os;\n}\n";
  }

  // ---- --comment ----

  void handleComment(const MatchFinder::MatchResult &res) {
    const CallExpr *Call = res.Nodes.getNodeAs<CallExpr>("log_call");
    const StringLiteral *Str =
        res.Nodes.getNodeAs<StringLiteral>("func_log_str");
    if (!Call) {
      Call = res.Nodes.getNodeAs<CallExpr>("log_stream");
      Str = res.Nodes.getNodeAs<StringLiteral>("stream_log_str");
    }
    if (!Call || !Str || !isTarget(Str)) return;
    // 主文件收敛：头文件 inline 函数里的目标日志同样以主文件行号输出会错位。
    SourceManager &SM = res.Context->getSourceManager();
    if (SM.getFileID(SM.getFileLoc(Call->getBeginLoc())) != SM.getMainFileID())
      return;
    // 流式日志是链式 operator<<：match 命中的是最内层调用，须逐层上溯取整条
    // 链的范围，否则多行链只注释首行会留下悬空续行、破坏语法。
    const CallExpr *full = Call;
    for (;;) {
      auto P = res.Context->getParents(*full);
      if (P.empty()) break;
      const CallExpr *up = P[0].get<CallExpr>();
      if (!up) break;
      const FunctionDecl *FD = up->getDirectCallee();
      if (!FD || FD->getNameAsString() != "operator<<") break;
      full = up;
    }
    commentStatementLines(res, full->getSourceRange());
  }

  // 对语句范围覆盖的每一行行首插 "// "（可逆：删除 "// " 即还原）。
  // 多行语句（如链式 << 跨行）必须每行都注释，否则续行成为悬空代码。
  void commentStatementLines(const MatchFinder::MatchResult &res,
                             SourceRange R) {
    SourceManager &SM = res.Context->getSourceManager();
    SourceLocation b = SM.getSpellingLoc(R.getBegin());
    SourceLocation e = SM.getSpellingLoc(R.getEnd());
    if (b.isInvalid() || e.isInvalid()) return;
    FileID fid = SM.getFileID(b);
    unsigned bl = SM.getSpellingLineNumber(b);
    unsigned el = SM.getSpellingLineNumber(e);
    for (unsigned L = bl; L <= el; ++L) {
      // 同一行并排多条目标日志只插一份
      if (!commentedLines_.insert(L).second) continue;
      SourceLocation ls = SM.translateLineCol(fid, L, 1);
      if (ls.isInvalid()) continue;
      col_->inserts.push_back({ls, "// "});
    }
  }

  // ---- --inject ----

  void handleInject(const MatchFinder::MatchResult &res) {
    // 变量来源：位置模式可命中引用（使用处）或声明（定义处）
    const DeclRefExpr *Ref = res.Nodes.getNodeAs<DeclRefExpr>("target_ref");
    const VarDecl *VD = Ref ? llvm::dyn_cast<VarDecl>(Ref->getDecl())
                            : nullptr;
    if (!VD) VD = res.Nodes.getNodeAs<VarDecl>("target_var");
    if (!VD) return;
    // 主文件收敛：--file 之外的命中（头文件变量/形参、宏展开合成位置）一律
    // 跳过——其 (line,col) 属于别的文件，行号撞号会误过位置过滤，进入输出
    // 后 TextEdit 会指向主文件的错误位置（真实 monorepo 大头文件必炸）。
    SourceManager &SM = res.Context->getSourceManager();
    if (SM.getFileID(SM.getFileLoc(
            Ref ? Ref->getBeginLoc() : VD->getLocation())) !=
        SM.getMainFileID())
      return;
    // 位置模式：光标必须落在命中的节点（声明或引用）自身范围内；多位置
    // （MCP positions[]）任一命中即可。顺序要求：先位置过滤再 seen_ 去重——
    // varDecl 与 declRefExpr 两个 matcher 对同一变量各回调一次，若先去重，
    // "位置在引用处"的命中会被未过位置的声明命中提前占用 seen_ 而整体落空。
    if (!args_.positions.empty() &&
        !anyPositionInRange(res, Ref ? Ref->getSourceRange()
                                     : VD->getSourceRange()))
      return;
    // 多变量模式（MCP vars[]）：matcher 匹配全部声明，这里按名字集合过滤。
    if (args_.positions.empty() && !args_.vars.empty()) {
      const std::string name = VD->getNameAsString();
      bool in = false;
      for (const std::string &v : args_.vars)
        if (v == name) { in = true; break; }
      if (!in) return;
    }
    // 变量来源分三类：
    //   local  —— 函数局部变量：声明语句之后插入（原有逻辑）
    //   param  —— 形参：函数体开头插入
    //   global —— 全局变量 / 类静态成员：仅 position 模式 + 引用处命中
    //             （引用发生在函数内）才可确定观测点，插到该函数体开头；
    //             纯 --var 无法确定观测点（全局作用域不能插语句），跳过。
    const bool isParam = isa<ParmVarDecl>(VD);
    const bool isLocal = !isParam && VD->getParentFunctionOrMethod() != nullptr;
    if (!isParam && !isLocal && (args_.positions.empty() || !Ref)) return;
    if (!seen_.insert(VD->getCanonicalDecl()).second) return;

    std::string type = VD->getType().getAsString();
    std::string var = VD->getNameAsString();
    // AST 类型分类（type_format）：按 QualType 语义判定，容器生成内容打印
    // IIFE；字符串启发式（format_table）只保留给无 AST 的降级路径。
    AstFormat fmt = formatForQualType(*res.Context, VD->getType(), var);
    // operator<< 实查：白名单未覆盖的自定义类型，只要 TU 内可见存在可用重载
    // （std::ostream& << T / 模板 <<），同样可直接流式打印，避免误走地址兜底。
    if (!fmt.streamable &&
        isStreamableViaOperator(*res.Context, VD->getType())) {
      fmt.streamable = true;
      fmt.expr = var;
    }
    // friend 注入（需用户显式 --friend；规划 §4.1 已拍板方案）：对象不可流式
    // 且类型为用户可改的非模板类（有完整定义）时——类内注入 friend **声明**，
    // 非 inline 函数**定义**追加到主文件 .cpp 末尾（函数体打印私有成员值），
    // 观测表达式改为流式。
    // 不向第三方/系统头注入：只有 C_User（用户源码/头文件）才走 friend；
    // -isystem 及系统目录头（特征 C_System/C_ExternCSystem）一律跳过，回退地址兜底。
    // 类内已有 operator<<（friend 或成员）时跳过（幂等）。
    if (!fmt.streamable && args_.friend_) {
      QualType qt = VD->getType().getNonReferenceType().getUnqualifiedType();
      const auto *RT = qt->getAs<RecordType>();
      const RecordDecl *RD = RT ? RT->getDecl()->getDefinition() : nullptr;
      if (RD && RD->getBraceRange().isValid() && RD->getIdentifier() &&
          !isTemplatedRecord(RD) && !recordHasStreamOperator(RD)) {
        SourceLocation be = RD->getBraceRange().getEnd();
        SourceManager &SM = res.Context->getSourceManager();
        if (!SM.isInSystemHeader(be) &&
            SM.getFileCharacteristic(be) == SrcMgr::C_User) {
          if (friended_.insert(RD->getCanonicalDecl()).second) {
            std::string indent = lineIndentAt(SM, be);
            col_->friendInserts.push_back(
                {be, friendDeclText(RD->getNameAsString(), indent)});
            col_->friendDefs.push_back(friendDefText(*res.Context, RD));
          }
          fmt.streamable = true;
          fmt.expr = var;  // 与 operator<< 实查分支一致：观测行 << 表达式必须是变量
        }
      }
    }
    std::string line;
    std::string marker;  // 已注入幂等标记（见 alreadyObserved）
    if (!args_.tmpl.empty()) {
      // 自定义模板（--template）：{var}/{expr}/{type} 单趟替换；不可流式
      // 时 {expr} 为地址形式。幂等标记 = 首个 {expr} 前的渲染前缀（模板
      // 变更后旧观测行不再匹配，属预期：换模板即换约定）。
      const std::string expr =
          fmt.streamable ? fmt.expr : "(const void*)&" + var;
      line = renderObsTemplate(args_.tmpl, var, expr, type, &marker);
      if (marker.empty()) marker = line;
    } else if (fmt.streamable) {
      line = "std::cout << \"[obs] " + var + "=\" << " + fmt.expr +
             " << std::endl;";
      marker = "\"[obs] " + var + "=\"";
    } else {
      // 对象等不可直接 <<：地址兜底（规划要求“地址 + 类型名”，便于在海量日志里
      // 识别对象身份），保证有观测输出。
      line = "std::cout << \"[obs] " + var + " (ptr)=\" << (const void*)&" +
             var + " << \" type=" + cStringLiteralBody(type) +
             "\" << std::endl;";
      marker = "\"[obs] " + var + " (ptr)=\"";
    }
    // 插入点按来源分派：
    //   local  —— 声明语句（含 ';'）之后（旧逻辑，已修过"把 42 劈两半"缺陷）；
    //   param / global —— 所在函数体 { 之后（形参在定义处、全局在引用所在函数）。
    SourceLocation at;
    if (isLocal) {
      at = insertLocAfterDecl(res, VD);
    } else if (isParam) {
      // 形参的父可能是 null：函数指针 typedef 原型（C 头文件大量存在）的
      // 形参不属于任何 FunctionDecl，getParentFunctionOrMethod() 返回 null；
      // dyn_cast 对 null DeclContext* 会解引用崩溃，必须用 dyn_cast_or_null。
      at = insertLocAtFunctionBodyStart(
          res, dyn_cast_or_null<FunctionDecl>(
                   VD->getParentFunctionOrMethod()));
    } else {
      at = insertLocAtFunctionBodyStart(res, enclosingFunction(*res.Context, Ref));
    }
    if (at.isInvalid()) return;
    // 幂等（方案 §3.4）：插入点后两行内已有该变量的 [obs] 观测行则跳过，
    // 重复调用不叠加。
    if (alreadyObserved(res, at, marker)) return;
    // 缩进跟随上下文：新日志行与插入点所在行（声明行 / 函数体 { 行）同缩进。
    std::string indent = lineIndentAt(res.Context->getSourceManager(), at);
    col_->inserts.push_back({at, "\n" + indent + line});
    if (fmt.needsSstream) col_->needsSstream = true;
  }

  // 插入点：优先声明语句结尾（DeclStmt，含 ';'）之后，再做行尾收敛
  // （skipTrailingCommentAndSpace：行尾空白/注释留在原行，观测行不带走
  // 它们，strip 才能字节级还原）；for/if/switch/while 头部声明的观测日志
  // 插到复合语句体开头（插在头部内会破坏语法）；体不是复合语句（无大括号）
  // 时放弃——插入会把原语句挤出循环/分支作用域。
  SourceLocation insertLocAfterDecl(const MatchFinder::MatchResult &res,
                                    const VarDecl *VD) const {
    SourceManager &SM = res.Context->getSourceManager();
    const LangOptions &LO = res.Context->getLangOpts();
    auto parents = res.Context->getParents(*VD);
    const DeclStmt *DS = parents.empty() ? nullptr : parents[0].get<DeclStmt>();
    if (DS) {
      const Stmt *body = nullptr;
      auto gp = res.Context->getParents(*DS);
      if (!gp.empty()) {
        if (const auto *F = gp[0].get<ForStmt>())
          body = F->getBody();
        else if (const auto *I = gp[0].get<IfStmt>())
          body = I->getThen();
        else if (const auto *S = gp[0].get<SwitchStmt>())
          body = S->getBody();
        else if (const auto *W = gp[0].get<WhileStmt>())
          body = W->getBody();
      }
      if (body) {
        if (!isa<CompoundStmt>(body)) return SourceLocation();
        return skipTrailingCommentAndSpace(
            SM, Lexer::getLocForEndOfToken(body->getBeginLoc(), 0, SM, LO));
      }
      return skipTrailingCommentAndSpace(
          SM, Lexer::getLocForEndOfToken(DS->getEndLoc(), 0, SM, LO));
    }
    // 无 DeclStmt（理论上函数局部都有）：退回声明末 token 之后
    return skipTrailingCommentAndSpace(
        SM, VD->getSourceRange().getEnd().getLocWithOffset(1));
  }

  // 插入点：函数体 { 之后（形参 / 全局变量观测）。仅函数**定义**（有复合体）
  // 支持；函数声明（无体）放弃——插进去会破坏语法。
  SourceLocation insertLocAtFunctionBodyStart(const MatchFinder::MatchResult &res,
                                              const FunctionDecl *FD) const {
    if (!FD) return SourceLocation();
    const Stmt *bodyStmt = FD->getBody();
    const auto *body = bodyStmt ? dyn_cast<CompoundStmt>(bodyStmt) : nullptr;
    if (!body) return SourceLocation();
    SourceManager &SM = res.Context->getSourceManager();
    const LangOptions &LO = res.Context->getLangOpts();
    return skipTrailingCommentAndSpace(
        SM, Lexer::getLocForEndOfToken(body->getBeginLoc(), 0, SM, LO));
  }

  // 幂等探测：插入点后的源码（至多两行）已含该变量的观测标记则视为已注入。
  bool alreadyObserved(const MatchFinder::MatchResult &res,
                       SourceLocation at, const std::string &marker) const {
    if (!at.isValid() || marker.empty()) return false;
    SourceManager &SM = res.Context->getSourceManager();
    bool invalid = false;
    const char *data = SM.getCharacterData(at, &invalid);
    if (invalid || !data) return false;
    return textHasMarker(data, marker);
  }

  // 位置过滤：多位置任一落在范围上（含边界）即命中。
  bool anyPositionInRange(const MatchFinder::MatchResult &res,
                          SourceRange R) const {
    for (const auto &lc : args_.positions)
      if (locInRange(res, R, lc.first, lc.second)) return true;
    return false;
  }

  // 位置过滤：传入的 position (line,col) 必须落在范围上（含边界）。
  // 命中返回 true；未给 position 时不过滤（此时由 matcher 的 hasName 收敛）。
  bool locInRange(const MatchFinder::MatchResult &res, SourceRange R,
                  int line, int col) const {
    SourceManager &SM = res.Context->getSourceManager();
    const LangOptions &LO = res.Context->getLangOpts();
    SourceLocation b = SM.getSpellingLoc(R.getBegin());
    SourceLocation e = SM.getSpellingLoc(R.getEnd());
    if (b.isInvalid() || e.isInvalid()) return false;
    unsigned bl = SM.getSpellingLineNumber(b);
    unsigned bcl = SM.getSpellingColumnNumber(b);
    unsigned el = SM.getSpellingLineNumber(e);
    unsigned ecl = SM.getSpellingColumnNumber(e);
    // clang 的 SourceRange::getEnd() 指向末 token **起点**：单 token 范围
    // （如 DeclRefExpr 的变量名）只有首字符能命中。扩到末 token 结束处，
    // 使"光标落在 token 任意位置"都算命中。
    SourceLocation e2 = Lexer::getLocForEndOfToken(e, 0, SM, LO);
    if (e2.isValid()) {
      el = SM.getSpellingLineNumber(e2);
      ecl = SM.getSpellingColumnNumber(e2) - 1;
    }
    unsigned L = static_cast<unsigned>(line);
    unsigned C = static_cast<unsigned>(col);
    if (L < bl || L > el) return false;
    if (L == bl && C < bcl) return false;
    if (L == el && C > ecl) return false;
    return true;
  }
};

// matcher 注册：CLI 的 EngineConsumer 与 MCP 缓存 AST 的重匹配共用。
// 多目标语义：positions 非空走位置模式（匹配全部引用+声明，回调按位置
// 集合过滤）；否则单变量走 hasName 精确匹配，多变量匹配全部声明、回调
// 按名字集合过滤（回调量与位置模式的全引用匹配同量级，可接受）。
void setupMatchers(MatchFinder &mf, Observer &obs, const CliArgs &args) {
  if (args.action == Action::kComment) {
    mf.addMatcher(
        callExpr(hasAnyArgument(stringLiteral().bind("func_log_str")))
            .bind("log_call"),
        &obs);
    mf.addMatcher(
        callExpr(
            callee(functionDecl(hasName("operator<<"))),
            hasArgument(1, stringLiteral().bind("stream_log_str")),
            hasArgument(0, declRefExpr(
                               to(varDecl(hasAnyName(
                                   "cout", "cerr", "clog"))))))
            .bind("log_stream"),
        &obs);
  } else if (args.action == Action::kInject) {
    // 预收集 TU 内可见的 operator<< 声明（inject 类型实查用）。
    // 收集回调在 run() 中先于 handleInject 处理（见 Observer::run）。
    mf.addMatcher(
        functionDecl(hasOverloadedOperatorName("<<")).bind("op_shift"),
        &obs);
    if (!args.positions.empty()) {
      // 有光标位置时以位置为准：匹配引用（使用处）与声明（定义处），回调里
      // 按 (line,col) 过滤。插件同时传 --var 与 --position，且 --var 可能是
      // 选区文本/整行文本——若按名字匹配，同名变量会被全文件注入、整行文本
      // 又匹配为空。位置过滤才是"选区映射到 AST 节点"的正确语义。
      mf.addMatcher(declRefExpr().bind("target_ref"), &obs);
      mf.addMatcher(varDecl().bind("target_var"), &obs);
    } else if (args.vars.size() == 1) {
      // 无位置（纯 --var）：只匹配同名声明
      mf.addMatcher(varDecl(hasName(args.vars[0])).bind("target_var"), &obs);
    } else if (args.vars.size() > 1) {
      mf.addMatcher(varDecl().bind("target_var"), &obs);
    }
  }
}

class EngineConsumer : public ASTConsumer {
 public:
  EngineConsumer(const CliArgs &args, Collector *c, MatchFinder *mf)
      : observer_(args, c), mf_(mf) {
    setupMatchers(*mf_, observer_, args);
  }
  void HandleTranslationUnit(ASTContext &Ctx) override {
    mf_->matchAST(Ctx);
  }

 private:
  Observer observer_;
  MatchFinder *mf_;
};

// 去掉单行里的 // 与 /* */ 注释（跨行块注释状态经 inBlock 传递），保留
// 字符串/字符字面量内容，避免字面量里的注释记号被误判。供识别"真实代码行"。
std::string stripLineComments(StringRef line, bool &inBlock) {
  std::string out;
  size_t i = 0, n = line.size();
  while (i < n) {
    if (inBlock) {
      size_t close = line.find("*/", i);
      if (close == StringRef::npos) {
        i = n;
      } else {
        inBlock = false;
        i = close + 2;
      }
      continue;
    }
    char c = line[i];
    if (c == '/' && i + 1 < n && line[i + 1] == '/') break;
    if (c == '/' && i + 1 < n && line[i + 1] == '*') {
      inBlock = true;
      i += 2;
      continue;
    }
    if (c == '"' || c == '\'') {
      char q = c;
      out += c;
      ++i;
      while (i < n) {
        if (line[i] == '\\' && i + 1 < n) {
          out += line[i];
          out += line[i + 1];
          i += 2;
          continue;
        }
        out += line[i];
        if (line[i] == q) {
          ++i;
          break;
        }
        ++i;
      }
      continue;
    }
    out += c;
    ++i;
  }
  return out;
}

// 头文件 include edit：主文件已含该 include 则跳过（幂等）；否则插到
// **文件头 include 块**的最后一条 #include 之后（头部无 include 时插到
// 文件开头）。真实工程回归（skia SkFontMgr_win_dw.cpp）：EOF 处还有一条
// #include（供内联定义用），若取全文件最后一条 include，自动补的
// <iostream> 会落在所有代码之后，apply 后编译不过、幂等检查也随之失败。
// 因此只统计第一条真实代码行之前的 include；注释/预处理行不算代码
// （带块注释与字符串字面量状态跟踪）。行尾列语义与观测插入一致
// （col = 行长+1，插在换行符之前）。
void addHeaderInclude(SourceManager &SM, const std::string &header,
                      std::vector<TextEdit> *edits) {
  const FileID fid = SM.getMainFileID();
  StringRef buf = SM.getBufferData(fid);
  bool has = false, anyInc = false;
  size_t lastIncEnd = 0, pos = 0;
  bool inBlock = false, seenCode = false;
  for (;;) {
    size_t nl = buf.find('\n', pos);
    size_t end = (nl == StringRef::npos) ? buf.size() : nl;
    StringRef line = buf.slice(pos, end);
    std::string code = stripLineComments(line, inBlock);
    StringRef t = StringRef(code).trim();
    if (t.starts_with("#")) {
      if (t.drop_front(1).ltrim(" \t").starts_with("include")) {
        if (t.find(header) != StringRef::npos) has = true;
        if (!seenCode) {
          lastIncEnd = end;
          anyInc = true;
        }
      }
    } else if (!t.empty()) {
      seenCode = true;
    }
    if (nl == StringRef::npos) break;
    pos = nl + 1;
  }
  if (has) return;
  TextEdit e;  // file 留空 = 主文件：保持单文件输出协议不变成数组
  if (anyInc) {
    SourceLocation at = SM.getLocForStartOfFile(fid).getLocWithOffset(
        static_cast<int>(lastIncEnd));
    if (!at.isValid()) return;
    e.start.line = static_cast<int>(SM.getSpellingLineNumber(at));
    e.start.col = static_cast<int>(SM.getSpellingColumnNumber(at));
    e.text = "\n#include <" + header + "> // [obs-auto]";
  } else {
    e.start.line = 1;
    e.start.col = 1;
    e.text = "#include <" + header + "> // [obs-auto]\n";
  }
  e.end = e.start;
  edits->push_back(e);
}

// AST 匹配结果 → TextEdit 协议输出。CLI 的 EndSourceFileAction 与 MCP
// 缓存 AST 的重匹配共用：插入/friend/自动 include/整行兜底逻辑两条路径
// 完全一致，保证 CLI 与服务输出字节级一致。
void finalizeEdits(SourceManager &SM, const CliArgs &args, Collector &col,
                   std::vector<TextEdit> *edits, std::string *err) {
  for (auto &p : col.inserts) {
    // 协议不变量：非 friend edit 必须位于主文件（--file）。防御性兜底——
    // 头文件/宏合成位置即便漏过上游过滤，也不允许以主文件行号输出。
    if (SM.getFileID(SM.getFileLoc(p.first)) != SM.getMainFileID())
      continue;
    TextEdit e;
    e.start.line = SM.getSpellingLineNumber(p.first);
    e.start.col = SM.getSpellingColumnNumber(p.first);
    e.end = e.start;
    e.text = p.second;
    edits->push_back(e);
  }
  // friend 注入：目标在类所在文件（通常为头文件，跨文件 TextEdit）。
  // 类定义在主文件（--file）时用 --file 路径，否则用 SourceManager 解析
  // 出的头文件路径。
  for (auto &p : col.friendInserts) {
    FileID fid = SM.getFileID(p.first);
    TextEdit e;
    e.start.line = SM.getSpellingLineNumber(p.first);
    e.start.col = SM.getSpellingColumnNumber(p.first);
    e.end = e.start;
    e.text = p.second;
    if (fid == SM.getMainFileID()) {
      e.file = args.file;
    } else {
      std::string f = SM.getFilename(p.first).str();
      e.file = f.empty() ? args.file : f;
    }
    edits->push_back(e);
  }
  // friend 函数定义：非 inline，追加到主文件 .cpp 末尾（规划 §4.1 拍板方案：
  // 声明进类定义、定义放 .cpp）。插入点取“最后一个换行符之前”的行尾列，
  // 不依赖“文件末尾空行”是否存在（VSCode applyEdit / splitlines 视图里
  // 末尾换行后没有独立空行，按 N+1 行插入会越界）。
  if (!col.friendDefs.empty()) {
    const FileID fid = SM.getMainFileID();
    StringRef buf = SM.getBufferData(fid);
    size_t end = buf.size();
    if (end > 0 && buf[end - 1] == '\n') --end;
    if (end > 0 && buf[end - 1] == '\r') --end;
    SourceLocation at = SM.getLocForStartOfFile(fid).getLocWithOffset(
        static_cast<int>(end));
    if (at.isValid()) {
      TextEdit e;
      e.start.line = static_cast<int>(SM.getSpellingLineNumber(at));
      e.start.col = static_cast<int>(SM.getSpellingColumnNumber(at));
      e.end = e.start;
      e.file = args.file;
      e.text = (end == 0 ? "" : "\n\n");
      for (const std::string &def : col.friendDefs) e.text += def + "\n";
      edits->push_back(e);
    }
  }
  // 容器观测表达式用 std::ostringstream：主文件缺 <sstream> 时补 include。
  if (col.needsSstream) addHeaderInclude(SM, "sstream", edits);
  // 整行模式（产品方案 §3.4：选中整行插入该行前）：position 未落在任何
  // 变量 token 上（无注入）时，在选中行行首插入一行位置标记日志，缩进跟随
  // 原行；空行 / 该行已注入过则跳过。多位置（MCP positions[]）逐行兜底、
  // 同行去重。这里不再要求 var 为空——插件选中整行时会把整行文本当
  // --var 传过来，按名字匹配必然为空；位置才是语义依据，整行应走兜底
  // 而不是报 "no matching target found"。
  if (edits->empty() && args.action == Action::kInject &&
      !args.positions.empty()) {
    std::set<unsigned> doneLines;
    for (const auto &lc : args.positions) {
      const unsigned L = static_cast<unsigned>(lc.first);
      if (!doneLines.insert(L).second) continue;
      SourceLocation ls = SM.translateLineCol(SM.getMainFileID(), L, 1);
      if (!ls.isValid()) continue;
      bool invalid = false;
      const char *data = SM.getCharacterData(ls, &invalid);
      if (invalid || !data || *data == '\0' || *data == '\n' || *data == '\r')
        continue;
      std::string marker = "\"[obs] line " + std::to_string(L) + "\"";
      if (textHasMarker(data, marker)) continue;
      TextEdit e;
      e.start.line = static_cast<int>(L);
      e.start.col = 1;
      e.end = e.start;
      e.text = lineIndentAt(SM, ls) +
               "std::cout << \"[obs] line " + std::to_string(L) +
               "\" << std::endl;\n";
      edits->push_back(e);
    }
  }
  // 真实工程回归（skia GrPipeline.cpp）：观测行用 std::cout 但主文件没有
  // #include <iostream> → apply 后编译不过。与 <sstream> 同机制自动补
  // include：扫描主文件 edit 文本里的 std::cout/cerr/clog/ostream（friend
  // 定义用 std::ostream）。自定义模板用其他库（spdlog 等）的头由用户负责。
  bool needsIostream = false;
  for (const TextEdit &e : *edits) {
    if (!e.file.empty() && e.file != args.file) continue;  // 头文件 edit 不管
    if (e.text.find("std::cout") != std::string::npos ||
        e.text.find("std::cerr") != std::string::npos ||
        e.text.find("std::clog") != std::string::npos ||
        e.text.find("std::ostream") != std::string::npos) {
      needsIostream = true;
      break;
    }
  }
  if (needsIostream) addHeaderInclude(SM, "iostream", edits);
  if (edits->empty() && err) {
    *err = "no matching target found";
  }
}

class EngineAction : public ASTFrontendAction {
 public:
  EngineAction(const CliArgs &args, std::vector<TextEdit> *edits,
               std::string *err)
      : args_(args), edits_(edits), err_(err) {}

  // stderr 协议只承载 CLI 自身错误。clang 对被分析源码的 warning 诊断
  // （-Wdeprecated/-Wunused 等，用户代码质量信号）不属于产品输出，统一静默
  // ——即 -w 语义（仅 Warning，Error/Fatal 不受影响；cl/gcc 命令行风格都
  // 生效）。解析失败（缺头文件等）必须仍能浮出诊断。
  bool BeginSourceFileAction(CompilerInstance &CI) override {
    // 上一标记(db-setup)到此刻 = ClangTool/CompilerInstance 初始化 + PCH 装载
    if (g_timer) g_timer->mark("frontend+PCH");
    CI.getDiagnostics().setIgnoreAllWarnings(true);
    return true;
  }

  std::unique_ptr<ASTConsumer> CreateASTConsumer(CompilerInstance &CI,
                                                 StringRef) override {
    return std::make_unique<EngineConsumer>(args_, &col_, &mf_);
  }

  void EndSourceFileAction() override {
    finalizeEdits(getCompilerInstance().getSourceManager(), args_, col_,
                  edits_, err_);
    // Begin 到此刻 = 主文件解析 + AST 匹配 + edit 收集
    if (g_timer) g_timer->mark("parse+match");
  }

 private:
  const CliArgs &args_;
  std::vector<TextEdit> *edits_;
  std::string *err_;
  MatchFinder mf_;
  Collector col_;
};

struct EngineFactory : FrontendActionFactory {
  EngineFactory(const CliArgs &a, std::vector<TextEdit> *e, std::string *err)
      : args_(a), edits_(e), err_(err) {}
  std::unique_ptr<FrontendAction> create() override {
    return std::make_unique<EngineAction>(args_, edits_, err_);
  }
  const CliArgs &args_;
  std::vector<TextEdit> *edits_;
  std::string *err_;
};

// PCH 构建动作：动作启动时直接钉死输出路径与程序动作。进程内
// ToolInvocation 构建的 invocation 不走驱动的 job 派生（/Fp、-o、
// -x c++-header 都被忽略，ProgramAction 停留在编译目标语义、输出被派生为
// obj 名），必须在 FrontendOpts 上覆盖；对 cl/gcc 驱动模式通用。
class PchBuildAction : public GeneratePCHAction {
 public:
  explicit PchBuildAction(std::string out) : out_(std::move(out)) {}
  bool BeginSourceFileAction(CompilerInstance &CI) override {
    CI.getFrontendOpts().OutputFile = out_;
    CI.getFrontendOpts().ProgramAction = frontend::GeneratePCH;
    return GeneratePCHAction::BeginSourceFileAction(CI);
  }

 private:
  std::string out_;
};

struct PchBuildFactory : FrontendActionFactory {
  explicit PchBuildFactory(std::string out) : out_(std::move(out)) {}
  std::unique_ptr<FrontendAction> create() override {
    return std::make_unique<PchBuildAction>(out_);
  }
  std::string out_;
};

// 把单条条目写为临时 compile_commands.json，避免 loadFromFile 全量解析 1GB。
// 不用 std::tmpnam：可预测文件名有竞态与符号链接攻击面（且 MSVC C4996），
// 改用 temp 目录 + 进程 PID + 进程内序号构造唯一名。
std::string writeSingleEntryDb(const std::string &entryJson) {
  static std::atomic<unsigned> seq{0};
#ifdef _WIN32
  const unsigned pid = static_cast<unsigned>(_getpid());
#else
  const unsigned pid = static_cast<unsigned>(getpid());
#endif
  std::error_code ec;
  std::filesystem::path dir = std::filesystem::temp_directory_path(ec);
  if (ec) dir = ".";
  std::filesystem::path p = dir / ("logc_cc_" + std::to_string(pid) + "_" +
                                   std::to_string(seq++) + ".json");
  std::string tmp = p.string();
  std::FILE *f = std::fopen(tmp.c_str(), "wb");
  if (!f) return {};
  std::fprintf(f, "[\n%s\n]\n", entryJson.c_str());
  std::fclose(f);
  return tmp;
}

// clang 的 resource-dir 语义：直接包含 include/ 的目录（标准布局
// <prefix>/lib/clang/<version>）；内置头（stddef.h 等）只从 <resource-dir>/include
// 查找，-isystem 对它们无效。因此 -resource-dir 必须指到版本目录一级，不能只给 exeDir。
// 探测顺序：
//   1. <exeDir>/lib/clang/<ver>        随包分发（release zip / CI 复制到 exe 旁）
//   2. <LLVM 构建树>/lib/clang/<ver>   编译期 bake（clang-resource-headers 产出）
//   3. <exeDir>                        兜底（目录存在，满足 clang 校验，但内置头缺失）
// 版本目录名可能是完整版本（23.1.3，打包脚本）或仅 major（23，LLVM 构建树），
// 优先精确匹配 CLANG_VERSION_STRING，否则接受任何含 include/stddef.h 的版本目录。
std::string probeResourceDirUnder(const std::filesystem::path &base) {
  namespace fs = std::filesystem;
  fs::path root = base / "lib" / "clang";
  std::error_code ec;
  if (!fs::is_directory(root, ec)) return "";
  fs::path exact = root / CLANG_VERSION_STRING;
  if (fs::exists(exact / "include" / "stddef.h", ec)) return exact.string();
  for (auto it = fs::directory_iterator(root, ec);
       !ec && it != fs::directory_iterator(); it.increment(ec))
    if (it->is_directory(ec) && fs::exists(it->path() / "include" / "stddef.h", ec))
      return it->path().string();
  return "";
}

std::string findResourceDir(const std::string &exePath, std::string *err) {
  namespace fs = std::filesystem;
  fs::path p(exePath);
  fs::path dir = p.has_parent_path() ? p.parent_path() : fs::path(".");
  // CI/相对启动时 argv[0] 可能是相对路径（如 ./build/logcommenter），必须转成绝对，
  // 否则 clang 对相对 -resource-dir 的解析会随工作目录漂移而找不到内置头。
  std::error_code ec;
  fs::path absDir = fs::absolute(dir, ec);
  if (ec || !fs::exists(absDir, ec)) {
    if (err) *err = "exe dir not found: " + absDir.string();
    return "";
  }
  std::string rd = probeResourceDirUnder(absDir);
  if (rd.empty()) rd = probeResourceDirUnder(fs::path(LOGC_LLVM_BIN_DIR));
  if (rd.empty()) rd = absDir.string();
  return rd;
}

// ---------------- PCH 前置头缓存 ----------------
// 目标：单文件 8s 级解析（vulkan/glm 等重模板头）降到秒级。缓存键 =
// clang 版本 + resource-dir + 编译参数（条目原文）+ 指令层 preamble 文本，
// 任一变化即换目录重建；布局 <compileJson>.logc-pch/<hash16>/：
//   preamble.hpp     指令层 preamble（行号与源文件一致）
//   preamble.hpp.pch 预编译头（tmp<pid> 构建后 rename 落位，原子）
//   error            构建失败/无收益标记（同键不再重试）

struct PchPaths {
  std::string dir;         // <compileJson>.logc-pch/<hash>
  std::string header;      // dir/preamble.hpp
  std::string pch;         // dir/preamble.hpp.pch
  std::string errorMarker; // dir/error
};

std::string readAllBytes(const std::string &path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return {};
  f.seekg(0, std::ios::end);
  std::streamoff len = f.tellg();
  if (len <= 0) return {};
  std::string out(static_cast<size_t>(len), '\0');
  f.seekg(0);
  f.read(&out[0], len);
  return f ? out : std::string();
}

PchPaths pchPathsFor(const std::string &compileJson, const std::string &entry,
                      const std::string &rd, const std::string &preamble) {
  std::string key;
  key.reserve(256);
  key += CLANG_VERSION_STRING;
  key += '\x1f';
  key += rd;
  key += '\x1f';
  key += entry;
  key += '\x1f';
  key += preamble;
  char hash[32];
  std::snprintf(hash, sizeof hash, "%016zx",
                std::hash<std::string>{}(key));
  PchPaths p;
  p.dir = compileJson + ".logc-pch/" + hash;
  p.header = p.dir + "/preamble.hpp";
  p.pch = p.header + ".pch";
  p.errorMarker = p.dir + "/error";
  return p;
}

void writeErrorMarker(const PchPaths &p, const std::string &msg) {
  namespace fs = std::filesystem;
  std::error_code ec;
  fs::create_directories(p.dir, ec);
  if (std::FILE *f = std::fopen(p.errorMarker.c_str(), "wb")) {
    std::fprintf(f, "%s\n", msg.c_str());
    std::fclose(f);
  }
}

// 目录下存在 tmp 构建文件即视为构建中（防止每次运行重复 detach）。
bool pchBuildInFlight(const PchPaths &p) {
  namespace fs = std::filesystem;
  std::error_code ec;
  if (!fs::is_directory(p.dir, ec)) return false;
  for (auto it = fs::directory_iterator(p.dir, ec);
       !ec && it != fs::directory_iterator(); it.increment(ec)) {
    if (it->path().filename().string().rfind("preamble.hpp.pch.tmp", 0) == 0)
      return true;
  }
  return false;
}

// 清理同库其他哈希的陈旧缓存（best-effort；并发占用时失败留待下次）。
void pruneStalePchDirs(const std::string &compileJson,
                       const std::string &keepDir) {
  namespace fs = std::filesystem;
  std::error_code ec;
  for (auto it = fs::directory_iterator(compileJson + ".logc-pch", ec);
       !ec && it != fs::directory_iterator(); it.increment(ec)) {
    std::error_code ec2;
    if (it->is_directory(ec2) && it->path() != fs::path(keepDir))
      fs::remove_all(it->path(), ec2);
  }
}

// 后台 detach 自调（--logc-internal-pch）构建 PCH：父进程不等待不阻塞，
// 首次运行仍是全量解析，之后命中缓存。内部路径不写 stdout/stderr
// （Unix fork 子进程共享父进程的流，输出会污染 CLI 的 JSON 协议）。
void spawnDetachedPchBuild(const std::string &exePath, const CliArgs &args,
                           const std::string &compileJson) {
  namespace fs = std::filesystem;
  std::error_code ec;
  fs::path exe = fs::absolute(fs::path(exePath), ec);
  fs::path file = fs::absolute(fs::path(args.file), ec);
  fs::path cc = fs::absolute(fs::path(compileJson), ec);
  if (ec || !fs::exists(exe, ec) || !fs::exists(file, ec)) return;
#ifdef _WIN32
  std::string e = exe.string();
  _spawnl(_P_DETACH, e.c_str(), e.c_str(), "--logc-internal-pch", "--file",
          file.string().c_str(), "--compile-commands", cc.string().c_str(),
          (char *)nullptr);
#else
  pid_t pid = fork();
  if (pid == 0) {
    if (freopen("/dev/null", "w", stdout)) {}
    if (freopen("/dev/null", "w", stderr)) {}
    execl(exe.c_str(), exe.c_str(), "--logc-internal-pch", "--file",
          file.c_str(), "--compile-commands", cc.c_str(), (char *)nullptr);
    _exit(127);
  }
#endif
}

// ---------------- 编译参数统一清洗 ----------------
// ClangTool adjuster 共用：剥源文件重复 token / 剥写文件类参数（unix+MSVC）/
// 注 resource-dir / 按 cl.exe 路径注入 MSVC STL 与 Windows SDK include。
// replaceSourceWith 非空时把保留的那份源文件 token 换掉（PCH 构建用：
// 对同一套编译参数解析 preamble.hpp 而不是主源文件）。
CommandLineArguments sanitizeCompileArgs(const CommandLineArguments &args,
                                        StringRef filename,
                                        const std::string &rd,
                                        const std::string &replaceSourceWith) {
  std::vector<std::string> vec(args.begin(), args.end());
  std::string cur(filename.data(), filename.size());
  auto cleaned = stripSourceFileArg(vec, cur);
  if (!replaceSourceWith.empty()) {
    std::string fn = cur, fbase;
    for (auto &c : fn)
      if (c == '\\') c = '/';
    auto slash = fn.find_last_of('/');
    fbase = slash == std::string::npos ? fn : fn.substr(slash + 1);
    for (auto &a : cleaned) {
      std::string na = a;
      for (auto &c : na)
        if (c == '\\') c = '/';
      auto p = na.find_last_of('.');
      if (p == std::string::npos) continue;
      std::string ext = na.substr(p);
      bool src = ext == ".c" || ext == ".cc" || ext == ".cpp" ||
                 ext == ".cxx" || ext == ".C";
      if (src && (na == fn || na.substr(na.find_last_of('/') + 1) == fbase)) {
        a = replaceSourceWith;
        break;
      }
    }
  }
  // 剥离写文件类参数：-MMD/-MD/-MG 与带值的 -MF/-MT/-MQ/-o/
  // -serialize-diagnostic-file；MSVC 风格 /Fo /Fe /Fp /Yc /Yu /Yl（可带贴值
  // 或分离值）。PCH 构建路径上 /Fo 派生的输出名会覆盖 PCH 目标，必须剥掉。
  for (size_t i = 0; i < cleaned.size();) {
    const std::string &a = cleaned[i];
    if (a == "-MMD" || a == "-MD" || a == "-MG") {
      cleaned.erase(cleaned.begin() + static_cast<long>(i));
      continue;
    }
    if (a == "-MF" || a == "-MT" || a == "-MQ" || a == "-o" ||
        a == "-serialize-diagnostic-file" || a == "/Fo" || a == "/Fe" ||
        a == "/Fp" || a == "/Yc" || a == "/Yu" || a == "/Yl") {
      if (i + 1 < cleaned.size() &&
          cleaned[i + 1][0] != '-' && cleaned[i + 1][0] != '/') {
        // 值是独立 token 且形如值（不是下一个选项）
        if (a[0] == '-' || a == "/Fo" || a == "/Fe" || a == "/Fp" ||
            a == "/Yc" || a == "/Yu" || a == "/Yl") {
          cleaned.erase(cleaned.begin() + static_cast<long>(i),
                        cleaned.begin() + static_cast<long>(i) + 2);
          continue;
        }
      }
      cleaned.erase(cleaned.begin() + static_cast<long>(i));
      continue;
    }
    if (a.rfind("/Fo", 0) == 0 || a.rfind("/Fe", 0) == 0 ||
        a.rfind("/Fp", 0) == 0 || a.rfind("/Yc", 0) == 0 ||
        a.rfind("/Yu", 0) == 0 || a.rfind("/Yl", 0) == 0) {
      cleaned.erase(cleaned.begin() + static_cast<long>(i));
      continue;
    }
    ++i;
  }
  CommandLineArguments out(cleaned.begin(), cleaned.end());
  if (!rd.empty()) out.push_back("-resource-dir=" + rd);
  // 健壮化：MSVC(CMake) 的 compile_commands command 是 cl.exe / clang-cl。
  // 从编译器路径推导它所属工具链的 include（MSVC STL + Windows SDK ucrt/shared/um），
  // 注入 -isystem —— 不依赖环境 INCLUDE，和 clangd 依据编译器路径找头文件一致。
  // 编译器在 PATH（如 build.bat 的 CC=cl.exe）时 compiler 为相对名，parent_path 为空，
  // 目录存在性检查失败即跳过，安全。
  if (!cleaned.empty()) {
    namespace fs2 = std::filesystem;
    std::string bc = fs2::path(cleaned[0]).filename().string();
    std::string lower;
    for (char c : bc) lower += (char)((c >= 'A' && c <= 'Z') ? c + 32 : c);
    if (lower == "cl.exe" || lower == "clang-cl.exe" || lower == "clang-cl") {
      fs2::path cp(cleaned[0]);
      fs2::path ver = cp.parent_path().parent_path().parent_path().parent_path();
      fs2::path msvcInc = ver / "include";  // ...\MSVC\<ver>\include (MSVC STL)
      std::error_code ec;
      if (fs2::is_directory(msvcInc, ec)) {
        // clang 处理 MSVC(CMake) command 时是 clang-cl 模式，只认 -imsvc / /external:I，
        // 不认 -isystem（会被忽略）。用 -imsvc 表示 MSVC include。
        out.push_back("-imsvc" + msvcInc.string());
        fs2::path root = ver.parent_path().parent_path().parent_path();  // 工具链根
        fs2::path kits = root / "Windows Kits" / "10" / "Include";
        std::vector<fs2::path> sdkVers;
        ec.clear();
        for (auto it = fs2::directory_iterator(kits, ec);
             !ec && it != fs2::directory_iterator(); it.increment(ec))
          if (it->is_directory(ec)) sdkVers.push_back(it->path());
        if (!sdkVers.empty()) {
          std::sort(sdkVers.begin(), sdkVers.end());
          fs2::path sdk = sdkVers.back();  // 取最新 SDK 版本
          for (const char *sub : {"ucrt", "shared", "um"}) {
            fs2::path d = sdk / sub;
            if (fs2::is_directory(d, ec)) out.push_back("-imsvc" + d.string());
          }
        }
      }
    }
  }
  return out;
}

// ClangTool 执行路径（CLI 主路径；会话路径在 ASTUnit 构建失败时兜底，
// 诊断行为与 CLI 完全一致）。adjuster 管线：sanitize + PCH 装载 + debug。
int runToolOnDb(CompilationDatabase &db,
                const std::vector<std::string> &sources, const CliArgs &args,
                const std::string &rd, const PchPaths &pcp, bool withPch,
                std::vector<TextEdit> *edits, std::string *err) {
  ClangTool tool(db, sources);
  tool.appendArgumentsAdjuster(
      [rd, withPch, &pcp](const CommandLineArguments &a, StringRef fn) {
        auto out = sanitizeCompileArgs(a, fn, rd, "");
        if (withPch) {
          // cc1 级 -include-pch（ImplicitPCHInclude）：PCH 在 TU 开头装载，
          // 主文件指令层重放（宏同值重定义、头文件 guard 跳过）语义等价。
          out.push_back("-Xclang");
          out.push_back("-include-pch");
          out.push_back("-Xclang");
          out.push_back(pcp.pch);
        }
        if (std::getenv("LOGCOMMENTER_DEBUG")) {
          std::error_code ec;
          std::string hdr = rd + "/include/stddef.h";
          std::fprintf(stderr,
                       "[logc] resource-dir=%s clang=%s stddef=%s pch=%s\n",
                       rd.c_str(), CLANG_VERSION_STRING,
                       std::filesystem::exists(hdr, ec) ? "yes" : "no",
                       withPch ? pcp.pch.c_str() : "(none)");
          out.push_back("-v");  // 打印 clang 实际 include 搜索路径
        }
        return out;
      });
  EngineFactory factory(args, edits, err);
  return tool.run(&factory);
}

// ---- 编译参数缺失降级（规划 §6.1）----
// 查不到 compile_commands 条目时没有可靠编译参数，无法正确解析 AST；降级为
// “仅插入模板日志 + 提示”，不中断操作（CLI 仍退出 0，插件仍可 applyEdit）：
//   inject  --var：在目标行（--position 指定，否则首个含该标识符的行）之后插入
//           标准 [obs] 模板日志（不做类型感知，统一用地址形式保证可编译）；
//           无 --var：选中行行首插入行标记日志（整行兜底）。
//   comment  文本降级：含 pengtest 标记的行逐行行首加 "// "。多行流式链的续行
//           无法从文本识别（clang 才能给出完整语句范围），属已知局限。
// 返回 true（即使没有产出 edit），由调用方转发 warn 提示。
bool templateFallback(const CliArgs &args, std::vector<TextEdit> *edits,
                      std::string *err) {
  std::string data = readAllBytes(args.file);
  if (data.empty()) {
    if (err) *err = "cannot read: " + args.file;
    return false;
  }
  // BOM 与 VSCode/applyEdit 的文本视图一致：行号/列号从 BOM 之后起算
  if (data.size() >= 3 && (unsigned char)data[0] == 0xEF &&
      (unsigned char)data[1] == 0xBB && (unsigned char)data[2] == 0xBF)
    data = data.substr(3);

  // 按 '\n' 切行（去掉行尾 '\r'，行号与编辑器一致）
  std::vector<std::string> lines;
  {
    std::string cur;
    for (char c : data) {
      if (c == '\n') {
        if (!cur.empty() && cur.back() == '\r') cur.pop_back();
        lines.push_back(cur);
        cur.clear();
      } else {
        cur += c;
      }
    }
    lines.push_back(cur);
  }

  if (args.action == Action::kComment) {
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string &ln = lines[i];
      if (ln.find(args.marker) == std::string::npos) continue;
      // 已注释的行跳过（幂等；与 --comment 的 "// " 标记一致）
      size_t p = ln.find_first_not_of(" \t");
      if (p != std::string::npos && ln[p] == '/' &&
          p + 1 < ln.size() && ln[p + 1] == '/')
        continue;
      TextEdit e;
      e.start.line = static_cast<int>(i + 1);
      e.start.col = 1;
      e.end = e.start;
      e.text = "// ";
      edits->push_back(e);
    }
    return true;
  }
  if (args.action != Action::kInject) return true;

  const std::string &var = args.var;
  int target = 0;  // 1-based 目标行
  if (args.line > 0 && static_cast<size_t>(args.line) <= lines.size()) {
    target = args.line;
  } else if (!var.empty()) {
    // 没有位置时：按标识符边界找首个含该变量的行（通常是声明行）
    for (size_t i = 0; i < lines.size() && target == 0; ++i) {
      const std::string &ln = lines[i];
      size_t pos = 0;
      while ((pos = ln.find(var, pos)) != std::string::npos) {
        auto ident = [](char c) {
          return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
        };
        bool lb = pos == 0 || !ident(ln[pos - 1]);
        bool rb = pos + var.size() >= ln.size() || !ident(ln[pos + var.size()]);
        if (lb && rb) {
          target = static_cast<int>(i + 1);
          break;
        }
        pos += var.size();
      }
    }
  }
  if (target <= 0) {
    if (err) *err = "no matching target found";
    return false;
  }

  const std::string &tline = lines[static_cast<size_t>(target) - 1];
  std::string indent;
  for (char c : tline) {
    if (c == ' ' || c == '\t') indent += c;
    else break;
  }
  std::string log, marker;
  if (!var.empty() && !args.tmpl.empty()) {
    // 降级路径同样套用自定义模板：无 AST，{expr} 统一地址形式、{type} 为空
    log = renderObsTemplate(args.tmpl, var, "(const void*)&" + var, "", &marker);
    if (marker.empty()) marker = log;
  } else if (!var.empty()) {
    // 变量模板：没有 AST 就不知道类型能否 <<；为保证插入后仍可编译，统一用
    // 地址形式（任何类型都成立），提示里说明这是未做 AST 解析的占位观测。
    log = "std::cout << \"[obs] " + var + " (ptr)=\" << (const void*)&" + var +
          " << std::endl;";
    marker = "\"[obs] " + var + " (ptr)=\"";
  } else {
    log = "std::cout << \"[obs] line " + std::to_string(target) +
          "\" << std::endl;";
    marker = "\"[obs] line " + std::to_string(target) + "\"";
  }
  // 幂等：目标行前后两行内已有该 marker 则视为已注入
  int lo = target - 1 < 1 ? 1 : target - 1;
  int hi = target + 1 > static_cast<int>(lines.size())
               ? static_cast<int>(lines.size())
               : target + 1;
  for (int i = lo; i <= hi; ++i) {
    if (lines[static_cast<size_t>(i) - 1].find(marker) != std::string::npos)
      return true;
  }

  TextEdit e;
  e.start.line = target;
  if (!var.empty()) {
    // 插到目标行之后（声明/使用之后变量才在作用域内）；行尾列 = 字节长度 + 1
    e.start.col = static_cast<int>(tline.size()) + 1;
    e.text = "\n" + indent + log;
  } else {
    // 整行兜底：选中行行首（该行之前）插入一行标记日志
    e.start.col = 1;
    e.text = indent + log + "\n";
  }
  e.end = e.start;  // 纯插入：范围退化为点（必须在 col 赋值之后同步）
  edits->push_back(e);
  return true;
}

// 多目标降级（MCP vars[]/positions[]）：逐目标走单目标文本降级再合并。
// positions 优先（与 AST 路径语义一致）。CLI 单目标直接走 templateFallback。
bool fallbackMulti(const CliArgs &args, std::vector<TextEdit> *edits,
                   std::string *err) {
  if (args.vars.size() <= 1 && args.positions.size() <= 1)
    return templateFallback(args, edits, err);
  bool anyOk = false;
  std::string lastErr;
  if (!args.positions.empty()) {
    for (const auto &lc : args.positions) {
      CliArgs per = args;
      per.var.clear();
      per.vars.clear();
      per.line = lc.first;
      per.col = lc.second;
      per.positions = {lc};
      std::string e;
      if (templateFallback(per, edits, &e)) anyOk = true;
      else lastErr = e;
    }
  } else {
    for (const std::string &v : args.vars) {
      CliArgs per = args;
      per.var = v;
      per.vars = {v};
      per.line = per.col = -1;
      per.positions.clear();
      std::string e;
      if (templateFallback(per, edits, &e)) anyOk = true;
      else lastErr = e;
    }
  }
  if (!anyOk && err) *err = lastErr;
  return anyOk;
}

// ---- CLI / 会话共用准备：索引 → 条目 → PCH 决策 → 单条 db ----
// idx 由调用方持有（CLI 局部 / 会话常驻），失效与重建逻辑只此一份。
// 失败返回 false（err 承载）；prep->found=false 表示条目缺失，调用方走
// fallbackMulti（warn 已置）。tmpDb 由 EnginePrep 析构清理（RAII）。
struct EnginePrep {
  bool found = false;
  std::string rd;  // resource-dir
  PchPaths pcp;
  bool usePch = false;
  std::string tmpDb;
  std::unique_ptr<CompilationDatabase> db;
  ~EnginePrep() {
    if (!tmpDb.empty()) std::remove(tmpDb.c_str());
  }
};

bool prepareEngine(CompileIndex &idx, const CliArgs &args,
                   const std::string &compileJson, const std::string &exePath,
                   EnginePrep *prep, std::string *err, std::string *warn) {
  namespace fs = std::filesystem;
  std::string cache = compileJson + ".logc-idx";
  if (idx.size() == 0 || idx.isStale()) {
    if (!idx.loadCache(cache, compileJson) || idx.isStale()) {
      if (!idx.build(compileJson, err)) return false;
      idx.saveCache(cache);
    }
  }
  if (g_timer) g_timer->mark("index");
  std::string entry;
  prep->found = idx.readEntry(args.file, &entry);
  if (g_timer) g_timer->mark("lookup");
  if (!prep->found) {
    // 规划 §6.1：编译参数缺失不报错退出，降级为模板日志并提示
    if (warn) {
      *warn = "file not found in compile_commands: " + args.file +
              "；已降级为模板日志（未做 AST 解析）";
      if (args.friend_ && args.action == Action::kInject)
        *warn += "；--friend 需要 AST，已忽略";
    }
    return true;
  }
  // PCH 决策：缓存命中本次即加速；未命中且无失败/构建中标记 → 后台 detach
  // 构建，下次命中。LOGC_DISABLE_PCH=1 整体跳过（测试隔离）。
  prep->rd = findResourceDir(exePath, err);
  if (!std::getenv("LOGC_DISABLE_PCH")) {
    std::string preamble = extractPreamble(readAllBytes(args.file));
    if (!preamble.empty()) {
      prep->pcp = pchPathsFor(compileJson, entry, prep->rd, preamble);
      std::error_code ec;
      if (fs::exists(prep->pcp.pch, ec)) {
        prep->usePch = true;
      } else if (!fs::exists(prep->pcp.errorMarker, ec) &&
                 !pchBuildInFlight(prep->pcp)) {
        spawnDetachedPchBuild(exePath, args, compileJson);
      }
    }
  }
  if (g_timer) g_timer->mark("pch-decide");
  prep->tmpDb = writeSingleEntryDb(entry);
  if (prep->tmpDb.empty()) {
    if (err) *err = "cannot create temp compile db";
    return false;
  }
  std::string loadErr;
  prep->db = JSONCompilationDatabase::loadFromFile(
      prep->tmpDb, loadErr, JSONCommandLineSyntax::AutoDetect);
  if (!prep->db) {
    if (err) *err = "bad compile db: " + loadErr;
    return false;
  }
  if (g_timer) g_timer->mark("db-setup");
  return true;
}

// 当前进程 RSS（字节）：AST 缓存成本估算用（启发式——含分配器噪声，
// 释放后 RSS 未必回落，预算按各 TU 解析成本之和累计）。失败返回 0
// （macOS 无 /proc：预算退化为不生效，条数上限仍有效）。
size_t processRssBytes() {
#ifdef _WIN32
  PROCESS_MEMORY_COUNTERS pmc{};
  if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc))
    return static_cast<size_t>(pmc.WorkingSetSize);
  return 0;
#else
  std::ifstream f("/proc/self/statm");
  long long total = 0, resident = 0;
  if (f >> total >> resident)
    return static_cast<size_t>(resident) *
           static_cast<size_t>(sysconf(_SC_PAGESIZE));
  return 0;
#endif
}

}  // namespace

// ---------------- MCP 服务会话：索引常驻 + AST 缓存（LRU） ----------------
// 只持有探查过的 TU 的 AST（ASTUnit 保活 CompilerInstance 全套），不持
// 未探查文件、不做后台任务。缓存键 = 文件绝对路径 + 清洗后编译参数哈希 +
// 主文件 mtime/size；任一变化即重建。clang 无增量 Sema：文件改后必须重
// parse（clangd 同模型），缓存命中只省"未改文件反复查"的解析。
struct EngineSession {
  std::map<std::string, CompileIndex> indexes;  // key: db 绝对路径
  struct CachedAst {
    std::string fileKey;
    std::string argsKey;
    long long mtime = 0;  // last_write_time epoch count
    long long size = -1;
    IntrusiveRefCntPtr<DiagnosticsEngine> diags;  // 生命周期须长于 unit
    std::unique_ptr<ASTUnit> unit;
    size_t costBytes = 0;  // 解析前后 RSS 差（启发式成本）
  };
  std::list<CachedAst> lru;  // front = 最近使用
  size_t cap = 8;            // LOGC_AST_CACHE_MAX 可覆盖（0 = 禁用 AST 缓存）
  // 内存预算（LOGC_AST_CACHE_MB，0 = 不限）：重模板 TU 单个可达数百 MB，
  // 只限条数不限内存会在大工程上失控。超预算从 LRU 尾驱逐，至少保留当前
  // 一个（刚解析的 TU 不能立刻丢）。
  size_t budgetBytes = 2048ull * 1024 * 1024;
  size_t usedBytes = 0;
};

EngineSession *createEngineSession() {
  auto *s = new EngineSession();
  if (const char *e = std::getenv("LOGC_AST_CACHE_MAX")) {
    long v = std::strtol(e, nullptr, 10);
    if (v >= 0) s->cap = static_cast<size_t>(v);
  }
  if (const char *e = std::getenv("LOGC_AST_CACHE_MB")) {
    long v = std::strtol(e, nullptr, 10);
    if (v >= 0) s->budgetBytes = static_cast<size_t>(v) * 1024 * 1024;
  }
  return s;
}
void destroyEngineSession(EngineSession *s) { delete s; }

namespace {

// 在（缓存的或新建的）AST 上跑 matcher 并产出 TextEdit。CLI 路径经
// EngineAction::EndSourceFileAction 走同一 finalizeEdits，输出字节级一致。
void matchAndFinalize(ASTContext &Ctx, SourceManager &SM, const CliArgs &args,
                      std::vector<TextEdit> *edits, std::string *err) {
  Collector col;
  Observer obs(args, &col);
  MatchFinder mf;
  setupMatchers(mf, obs, args);
  mf.matchAST(Ctx);
  finalizeEdits(SM, args, col, edits, err);
}

bool runSessionEngine(EngineSession &S, const CliArgs &args,
                      const std::string &compileJson,
                      const std::string &exePath,
                      std::vector<TextEdit> *edits, std::string *err,
                      std::string *warn) {
  namespace fs = std::filesystem;
  if (args.file.empty()) {
    if (err) *err = "missing --file";
    return false;
  }
  PhaseTimer tm;
  g_timer = &tm;
  // 常驻索引 + 条目 + PCH 决策 + 单条 db：与 CLI 同一 prepareEngine。
  std::string dbKey = fs::absolute(compileJson).generic_string();
  EnginePrep prep;
  if (!prepareEngine(S.indexes[dbKey], args, compileJson, exePath, &prep, err,
                     warn)) {
    g_timer = nullptr;
    return false;
  }
  if (!prep.found) {
    bool ok = fallbackMulti(args, edits, err);
    tm.total();
    g_timer = nullptr;
    return ok;
  }
  std::vector<std::string> sources = {args.file};
  // 编译参数：单条 db → getCompileCommands → sanitize（复现 ClangTool 管线）。
  std::vector<CompileCommand> cmds = prep.db->getCompileCommands(args.file);
  // 缓存键
  std::string fileKey = fs::absolute(args.file).generic_string();
  std::error_code ec;
  auto ftime = fs::last_write_time(args.file, ec);
  long long mtime = ec ? 0 : ftime.time_since_epoch().count();
  long long fsize = ec ? -1 : static_cast<long long>(fs::file_size(args.file, ec));
  std::string argsKey;
  std::vector<std::string> argVec;
  if (!cmds.empty()) {
    argVec = sanitizeCompileArgs(cmds[0].CommandLine, args.file, prep.rd, "");
    std::string raw;
    for (const auto &a : argVec) {
      raw += a;
      raw += '\x1f';
    }
    if (prep.usePch) raw += prep.pcp.pch;
    char hk[32];
    std::snprintf(hk, sizeof hk, "%016zx", std::hash<std::string>{}(raw));
    argsKey = hk;
  }
  // LRU 查找（命中移到表头；键不符即作废）
  EngineSession::CachedAst *hit = nullptr;
  if (!argsKey.empty()) {
    for (auto it = S.lru.begin(); it != S.lru.end(); ++it) {
      if (it->fileKey != fileKey) continue;
      if (it->argsKey == argsKey && it->mtime == mtime && it->size == fsize) {
        S.lru.splice(S.lru.begin(), S.lru, it);
        hit = &S.lru.front();
      } else {
        S.usedBytes -= it->costBytes;
        S.lru.erase(it);
      }
      break;
    }
  }
  if (hit) {
    matchAndFinalize(hit->unit->getASTContext(), hit->unit->getSourceManager(),
                     args, edits, err);
    tm.mark("ast-cache-hit");
    tm.total();
    g_timer = nullptr;
    return true;
  }
  // 未命中：ASTUnit 保活解析（createInvocation 与 ClangTool 同一驱动管线）。
  auto buildUnit = [&](bool withPch,
                       IntrusiveRefCntPtr<DiagnosticsEngine> *diagsOut)
      -> std::unique_ptr<ASTUnit> {
    std::vector<std::string> av = argVec;
    if (withPch) {
      av.push_back("-Xclang");
      av.push_back("-include-pch");
      av.push_back("-Xclang");
      av.push_back(prep.pcp.pch);
    }
    if (std::getenv("LOGCOMMENTER_DEBUG")) av.push_back("-v");
    std::vector<const char *> ptrs;
    for (const auto &a : av) ptrs.push_back(a.c_str());
    auto diagOpts = std::make_shared<DiagnosticOptions>();
    // 必须挂 DiagnosticConsumer：驱动管线（createInvocation）就会发诊断，
    // 无 client 直接断言崩溃（getClient() && "DiagnosticClient not set!"）。
    // consumer 必须堆分配且交给引擎持有（ShouldOwnClient 默认 true）：
    // ASTUnit 的 ConfigureDiags 会 setClient(new FilterAndStore...) 并
    // delete 旧 owned client——给静态对象会堆损坏（0xC0000374）。
    // 错误经 CaptureDiagsKind::All 存进 ASTUnit，hasErrorOccurred 判定不受影响。
    IntrusiveRefCntPtr<DiagnosticsEngine> diags(new DiagnosticsEngine(
        llvm::makeIntrusiveRefCnt<DiagnosticIDs>(), *diagOpts,
        new IgnoringDiagConsumer));
    diags->setIgnoreAllWarnings(true);
    CreateInvocationOptions opts;
    opts.Diags = diags;
    std::unique_ptr<CompilerInvocation> inv = createInvocation(ptrs, opts);
    if (!inv) return nullptr;
    inv->getFrontendOpts().ProgramAction = frontend::ParseSyntaxOnly;
    inv->getFrontendOpts().OutputFile.clear();
    IntrusiveRefCntPtr<FileManager> fm = llvm::makeIntrusiveRefCnt<FileManager>(
        inv->getFileSystemOpts(), llvm::vfs::getRealFileSystem());
    auto pchOps = std::make_shared<PCHContainerOperations>();
    auto unit = ASTUnit::LoadFromCompilerInvocation(
        std::shared_ptr<CompilerInvocation>(std::move(inv)), pchOps, diagOpts,
        diags, fm, /*OnlyLocalDecls=*/false, CaptureDiagsKind::All,
        /*PrecompilePreambleAfterNParses=*/0, TU_Complete,
        /*CacheCodeCompletionResults=*/false,
        /*IncludeBriefCommentsInCodeCompletion=*/false,
        /*UserFilesAreVolatile=*/false);
    if (unit && unit->getDiagnostics().hasErrorOccurred()) unit.reset();
    *diagsOut = diags;
    return unit;
  };
  bool pchDropped = false;
  IntrusiveRefCntPtr<DiagnosticsEngine> diags;
  std::unique_ptr<ASTUnit> unit;
  size_t rss0 = processRssBytes();
  if (!argVec.empty()) {
    unit = buildUnit(prep.usePch, &diags);
    if (!unit && prep.usePch) {
      // PCH 与当前状态不符：弃缓存裸解析重试（与 CLI 一致）。
      fs::remove_all(prep.pcp.dir, ec);
      pchDropped = true;
      unit = buildUnit(false, &diags);
    }
  }
  if (unit) {
    // 成本 = 解析前后 RSS 差（启发式）；超条数/内存预算从 LRU 尾驱逐，
    // 至少保留当前一个（刚解析的 TU 不能立刻丢）。
    size_t rss1 = processRssBytes();
    size_t cost = rss1 > rss0 ? rss1 - rss0 : 0;
    EngineSession::CachedAst *cached = nullptr;
    if (S.cap > 0) {
      S.lru.push_front(EngineSession::CachedAst{
          fileKey, argsKey, mtime, fsize, diags, std::move(unit), cost});
      S.usedBytes += cost;
      while (S.lru.size() > S.cap ||
             (S.budgetBytes > 0 && S.usedBytes > S.budgetBytes &&
              S.lru.size() > 1)) {
        S.usedBytes -= S.lru.back().costBytes;
        S.lru.pop_back();
      }
      cached = &S.lru.front();
    }
    ASTUnit &u = cached ? *cached->unit : *unit;
    matchAndFinalize(u.getASTContext(), u.getSourceManager(), args, edits, err);
    tm.mark("parse+match");
    tm.total();
    g_timer = nullptr;
    return true;
  }
  // ASTUnit 构建失败（解析错误/invocation 失败）：回退 ClangTool 路径，
  // 诊断行为与 CLI 完全一致（含 PCH 不符重试）。
  const bool toolPch = prep.usePch && !pchDropped;
  int rc = runToolOnDb(*prep.db, sources, args, prep.rd, prep.pcp, toolPch,
                       edits, err);
  if (rc != 0 && toolPch) {
    if (edits) edits->clear();
    if (err) err->clear();
    fs::remove_all(prep.pcp.dir, ec);
    rc = runToolOnDb(*prep.db, sources, args, prep.rd, prep.pcp, false, edits,
                     err);
  }
  tm.mark("teardown");
  tm.total();
  g_timer = nullptr;
  if (rc != 0 && err && err->empty()) {
    *err = "clang tool failed with code " + std::to_string(rc);
  }
  return rc == 0;
}

}  // namespace

bool runClangEngine(const CliArgs &args, const std::string &compileJson,
                    const std::string &exePath,
                    std::vector<TextEdit> *edits, std::string *err,
                    std::string *warn, EngineSession *session) {
  if (session) {
    return runSessionEngine(*session, args, compileJson, exePath, edits, err,
                            warn);
  }
  if (args.file.empty()) {
    if (err) *err = "missing --file";
    return false;
  }
  CompileIndex idx;
  PhaseTimer tm;
  g_timer = &tm;
  // 索引/条目/PCH 决策/单条 db：与会话路径同一 prepareEngine（只此一份）。
  EnginePrep prep;
  if (!prepareEngine(idx, args, compileJson, exePath, &prep, err, warn)) {
    g_timer = nullptr;
    return false;
  }
  if (!prep.found) {
    bool ok = fallbackMulti(args, edits, err);
    tm.total();
    g_timer = nullptr;
    return ok;
  }
  std::vector<std::string> sources = {args.file};
  // 静态链接的 clang 无系统 resource-dir（编译期默认路径只在构建机上存在）。
  // 内置头（stddef.h 等）只从 <resource-dir>/include 查找，-isystem 对它们无效，
  // 因此 -resource-dir 必须指向直接包含 include/ 的版本目录（见 findResourceDir）。
  int rc = runToolOnDb(*prep.db, sources, args, prep.rd, prep.pcp, prep.usePch,
                       edits, err);
  if (rc != 0 && prep.usePch) {
    // PCH 与当前状态不符（依赖头被改、缓存损坏）：弃缓存，裸解析重试一次。
    if (edits) edits->clear();
    if (err) err->clear();
    std::error_code ec;
    std::filesystem::remove_all(prep.pcp.dir, ec);
    rc = runToolOnDb(*prep.db, sources, args, prep.rd, prep.pcp, false, edits,
                     err);
  }
  tm.mark("teardown");
  tm.total();
  g_timer = nullptr;
  if (rc != 0 && err && err->empty()) {
    *err = "clang tool failed with code " + std::to_string(rc);
  }
  return rc == 0;
}bool buildPchCache(const CliArgs &args, const std::string &compileJson,
                   const std::string &exePath, std::string *err) {
  (void)err;
  if (args.file.empty() || compileJson.empty()) return false;
  namespace fs = std::filesystem;
  // 与 runClangEngine 相同的取参路径（复用 .logc-idx 索引缓存）
  CompileIndex idx;
  std::string cache = compileJson + ".logc-idx";
  std::string ierr;
  if (!idx.loadCache(cache, compileJson) || idx.isStale()) {
    if (!idx.build(compileJson, &ierr)) return false;
    idx.saveCache(cache);
  }
  std::string entry;
  if (!idx.readEntry(args.file, &entry)) return false;
  std::string rd = findResourceDir(exePath, nullptr);
  std::string preamble = extractPreamble(readAllBytes(args.file));
  PchPaths pcp = pchPathsFor(compileJson, entry, rd, preamble);
  std::error_code ec;
  if (fs::exists(pcp.pch, ec)) return true;  // 幂等
  if (preamble.empty()) {
    writeErrorMarker(pcp, "no include in preamble");
    return true;
  }
  if (fs::exists(pcp.errorMarker, ec)) return true;  // 同键已失败，不重试
  fs::create_directories(pcp.dir, ec);
  // 1) 落盘 preamble（.hpp 后缀让驱动按 C++ 头推断语言，行号与源文件一致）
  {
    std::FILE *f = std::fopen(pcp.header.c_str(), "wb");
    if (!f) return false;
    std::fwrite(preamble.data(), 1, preamble.size(), f);
    std::fclose(f);
  }
  // 2) 单条 db + ClangTool + GeneratePCHAction（clear 默认 adjuster 去掉
  //    -fsyntax-only，PCH 必须能写输出）
  std::string tmpDb = writeSingleEntryDb(entry);
  if (tmpDb.empty()) return false;
  std::string loadErr;
  auto db = JSONCompilationDatabase::loadFromFile(tmpDb, loadErr,
                                                  JSONCommandLineSyntax::AutoDetect);
  if (!db) {
    std::remove(tmpDb.c_str());
    return false;
  }
  std::vector<std::string> sources = {args.file};
  ClangTool tool(*db, sources);
  tool.clearArgumentsAdjusters();
  std::string tmpPch =
      pcp.pch + ".tmp" + std::to_string(
#ifdef _WIN32
                             static_cast<unsigned>(_getpid())
#else
                             static_cast<unsigned>(getpid())
#endif
      );
  tool.appendArgumentsAdjuster(
      [rd, &pcp, tmpPch](const CommandLineArguments &a, StringRef fn) {
        auto out = sanitizeCompileArgs(a, fn, rd, pcp.header);
        if (std::getenv("LOGCOMMENTER_DEBUG")) {
          std::fprintf(stderr, "[logc] pch-build args:");
          for (auto &x : out) std::fprintf(stderr, " %s", x.c_str());
          std::fprintf(stderr, "\n");
        }
        return out;
      });
  // 后台构建：诊断全静默（子进程共享父进程的流，不能打印）；失败经 error
  // marker 文件沉淀。LOGCOMMENTER_DEBUG=1 时保留诊断便于排查。
  IgnoringDiagConsumer diags;
  if (!std::getenv("LOGCOMMENTER_DEBUG"))
    tool.setDiagnosticConsumer(&diags);
  PchBuildFactory factory(tmpPch);
  int rc = tool.run(&factory);
  if (std::getenv("LOGCOMMENTER_DEBUG")) {
    std::fprintf(stderr, "[logc] pch-build rc=%d dir:", rc);
    std::error_code ec2;
    for (auto it = fs::directory_iterator(pcp.dir, ec2);
         !ec2 && it != fs::directory_iterator(); it.increment(ec2))
      std::fprintf(stderr, " %s(%lld)", it->path().filename().string().c_str(),
                   (long long)fs::file_size(it->path(), ec2));
    std::fprintf(stderr, "\n");
  }
  std::remove(tmpDb.c_str());
  if (rc != 0) {
    fs::remove(tmpPch, ec);
    writeErrorMarker(pcp, "pch build failed rc=" + std::to_string(rc));
    return false;
  }
  // 3) 原子落位：tmp<pid> rename 到最终名。并发构建时后到者 rename 失败，
  //    以"最终名已存在"收敛为成功。
  fs::rename(tmpPch, pcp.pch, ec);
  if (ec && !fs::exists(pcp.pch, ec)) {
    fs::remove(tmpPch, ec);
    writeErrorMarker(pcp, "pch rename failed");
    return false;
  }
  fs::remove(tmpPch, ec);  // rename 失败但目标已存在的残留
  pruneStalePchDirs(compileJson, pcp.dir);
  return true;
}

}  // namespace logc
