// AST 匹配与 edit 产出层：Observer/matcher 注册、finalizeEdits（自动补头/
// friend/主文件收敛）、ClangTool 的 Action/Factory 与执行路径、缓存 AST 重匹配。
// CLI 与会话共用本层，输出字节级一致。
#include "engine_internal.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "../logengine/args.h"
#include "../logengine/compile_index.h"
#include "../logengine/text_edit.h"

#include <cctype>
#include <map>
#include <memory>
#include <set>

#include <llvm/ADT/SmallVector.h>

#include "../logengine/format_table.h"
#include "type_format.h"
#include "clang/AST/ASTConsumer.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/ASTMatchers/ASTMatchFinder.h"
#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Basic/Version.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/FrontendActions.h"
#include "clang/Lex/Lexer.h"
#include "clang/Rewrite/Core/Rewriter.h"
#include "clang/Tooling/Tooling.h"

using namespace clang;
using namespace clang::ast_matchers;
using namespace clang::tooling;

namespace logc {
namespace {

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
    if (*p == ' ' || *p == '\t') {
      ++p;
      continue;
    }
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

// 表达式是否可安全重复求值（无副作用）：字面量、变量/枚举常量引用、成员访问、
// 内建下标、内建一元/二元运算（不含赋值与自增自减）。调用、new/delete、重载
// 运算符、语句表达式等一律视为不纯——观测行会在语句后重新求值，不纯的表达式
// 会改变程序语义。
bool isPureExpr(const Stmt *S) {
  const auto *E = dyn_cast_or_null<Expr>(S);
  if (!E) return false;
  E = E->IgnoreParenImpCasts();
  if (isa<IntegerLiteral>(E) || isa<FloatingLiteral>(E) ||
      isa<CharacterLiteral>(E) || isa<StringLiteral>(E) ||
      isa<CXXBoolLiteralExpr>(E) || isa<CXXNullPtrLiteralExpr>(E) ||
      isa<CXXThisExpr>(E))
    return true;
  if (const auto *DRE = dyn_cast<DeclRefExpr>(E)) {
    const ValueDecl *D = DRE->getDecl();
    return isa<VarDecl>(D) || isa<EnumConstantDecl>(D) || isa<FieldDecl>(D) ||
           isa<FunctionDecl>(D);
  }
  if (const auto *ME = dyn_cast<MemberExpr>(E))
    return isPureExpr(ME->getBase());
  if (const auto *ASE = dyn_cast<ArraySubscriptExpr>(E))
    return isPureExpr(ASE->getBase()) && isPureExpr(ASE->getIdx());
  if (const auto *UO = dyn_cast<UnaryOperator>(E))
    return !UO->isIncrementDecrementOp() && isPureExpr(UO->getSubExpr());
  if (const auto *BO = dyn_cast<BinaryOperator>(E))
    return !BO->isAssignmentOp() && isPureExpr(BO->getLHS()) &&
           isPureExpr(BO->getRHS());
  return false;
}

// 观测目标必须是纯左值：数据成员访问（obj.f / p->f / this->f）、内建下标
// （arr[i]）、解引用（*p）。成员函数、枚举等不是观测目标。
bool isPureLValueTarget(const Expr *E) {
  E = E->IgnoreParenImpCasts();
  if (const auto *ME = dyn_cast<MemberExpr>(E)) {
    const auto *D = ME->getMemberDecl();
    if (!isa<FieldDecl>(D) && !isa<VarDecl>(D)) return false;
    return isPureExpr(ME->getBase());
  }
  if (const auto *ASE = dyn_cast<ArraySubscriptExpr>(E))
    return isPureExpr(ASE->getBase()) && isPureExpr(ASE->getIdx());
  if (const auto *UO = dyn_cast<UnaryOperator>(E))
    return UO->getOpcode() == UO_Deref && isPureExpr(UO->getSubExpr());
  return false;
}

// 表达式所在的最内层"简单语句"：表达式语句（clang 里就是 Expr 本身，父为
// CompoundStmt）、DeclStmt（初始化器）、ReturnStmt。上溯途中先遇到其他语句
// （控制语句 / lambda 外的复合语句等）则返回 null——那种上下文里"语句后重新
// 求值"要么语义不对（循环头、条件），要么作用域已变（无花括号的分支体）。
const Stmt *innermostSimpleStmt(ASTContext &Ctx, const Expr *E) {
  const Expr *top = E;
  DynTypedNode cur = DynTypedNode::create(*E);
  for (int depth = 0; depth < 64; ++depth) {
    auto P = Ctx.getParents(cur);
    if (P.empty()) return nullptr;
    const DynTypedNode &p = P[0];
    const auto *S = p.get<Stmt>();
    if (!S) {
      cur = p;  // Decl（如 VarDecl 的初始化器）：继续上溯到 DeclStmt
      continue;
    }
    if (const auto *PE = dyn_cast<Expr>(S)) {
      top = PE;
      cur = p;
      continue;
    }
    if (isa<CompoundStmt>(S)) return top;  // 表达式语句：top 本身就是语句
    if (isa<DeclStmt>(S) || isa<ReturnStmt>(S)) return S;
    return nullptr;
  }
  return nullptr;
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
  // 位置模式：记录命中了可观测 AST 目标（变量 / 表达式）的位置。逐位置判断，
  // 命中的位置不再走整行兜底——包括随后因去重或"已观测"而跳过的情况，否则对
  // 已注入的文件重复调用会多出一行 "[obs] line N"，破坏幂等。多位置时未命中
  // 任何目标的位置仍各自走整行兜底（N6）。
  std::set<std::pair<int, int>> posHits;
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
      if (const auto *E = res.Nodes.getNodeAs<Expr>("target_expr")) {
        handleExpr(res, E);
        return;
      }
      handleInject(res);
    }
  }

  // 匹配结束后统一产出表达式级观测（此时 TU 内 operator<< 声明已收集完整）。
  void flush(ASTContext &Ctx) {
    for (auto &kv : exprCands_) emitExpr(Ctx, kv.second.node);
    exprCands_.clear();
  }

 private:
  const CliArgs &args_;
  Collector *col_;
  std::set<const VarDecl *>
      seen_;  // 已注入变量（canonical decl），position 模式去重
  // 已注入 friend 声明的类（canonical decl）：同一类多个变量只声明/定义一次，
  // 否则会生成重复函数定义（重定义错误）。
  std::set<const Decl *> friended_;
  std::set<unsigned>
      commentedLines_;  // 已注释行号（同一行多条日志只插一份 "// "）
  std::vector<const FunctionDecl *> shiftOps_;  // TU 内可见的 operator<< 声明
  // 表达式级观测（position 模式）的候选：每个位置保留范围最小（最内层）的一个；
  // 匹配结束后统一产出（flush），此时 TU 内 operator<< 声明已收集完整。
  struct ExprCand {
    const Expr *node = nullptr;
    unsigned len = 0;
  };
  std::map<std::pair<int, int>, ExprCand> exprCands_;
  std::set<std::pair<unsigned, std::string>>
      exprEmitted_;  // (插入点, marker)：同一表达式只插一次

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

  bool isStreamableViaOperator(const ASTContext &Ctx, QualType varType) const {
    QualType vt = varType.getNonReferenceType().getUnqualifiedType();
    for (const FunctionDecl *FD : shiftOps_) {
      if (FD->getNumParams() < 2) continue;
      if (!isOStreamType(Ctx, FD->getParamDecl(0)->getType())) continue;
      QualType p1 = FD->getParamDecl(1)
                        ->getType()
                        .getNonReferenceType()
                        .getUnqualifiedType();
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
  // 行尾带 `// [obs-friend]` 标记：--strip 据此整行移除（friend 注入可撤销）。
  static std::string friendDeclLine(const std::string &tname) {
    return "  friend std::ostream& operator<<(std::ostream& _os, const " +
           tname + "& _v); // [obs-friend]\n";
  }

  // 非 inline friend 函数**定义**（追加到主文件 .cpp 末尾），函数体读取并
  // 打印该对象的私有成员值：可流式成员直接取值；其余（容器/自定义不可流式
  // 类型）回退为地址 + 类型名，保证生成代码总能编译。
  // 两个健壮性要点：
  //   - 类可能位于命名空间（含嵌套）里：friend 声明声明的是类所在命名空间的
  //     operator<<，定义必须放回同一命名空间（否则 ADL 找不到、参数类型也
  //     写不出来），故按 DeclContext 链包上 `namespace ... { ... }`，参数
  //     类型用 getQualifiedNameAsString()；
  //   - 每行带 `// [obs-friend]` 标记，--strip 整行移除后字节级还原。
  std::string friendDefText(ASTContext &Ctx, const RecordDecl *RD) const {
    const std::string tname = RD->getNameAsString();
    const std::string qual = RD->getQualifiedNameAsString();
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
    std::string def = "std::ostream& operator<<(std::ostream& _os, const " +
                      qual + "& _v) { // [obs-friend]\n";
    def += "  _os << " + rhs + "; // [obs-friend]\n";
    def += "  return _os; // [obs-friend]\n";
    def += "} // [obs-friend]\n";
    // 包上类所在的命名空间（由内向外）；匿名命名空间用 `namespace {`（同 TU
    // 内重开仍是同一个匿名命名空间）。
    std::string open, close;
    for (const DeclContext *DC = RD->getDeclContext(); DC;
         DC = DC->getParent()) {
      const auto *NS = dyn_cast<NamespaceDecl>(DC);
      if (!NS) continue;
      const std::string n = NS->getNameAsString();
      if (n.empty()) {
        open = "namespace { // [obs-friend]\n" + open;
        close += "}  // namespace // [obs-friend]\n";
      } else {
        open = "namespace " + n + " { // [obs-friend]\n" + open;
        close += "}  // namespace " + n + " // [obs-friend]\n";
      }
    }
    return open + def + close;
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
    const VarDecl *VD = Ref ? llvm::dyn_cast<VarDecl>(Ref->getDecl()) : nullptr;
    if (!VD) VD = res.Nodes.getNodeAs<VarDecl>("target_var");
    if (!VD) return;
    // 主文件收敛：--file 之外的命中（头文件变量/形参、宏展开合成位置）一律
    // 跳过——其 (line,col) 属于别的文件，行号撞号会误过位置过滤，进入输出
    // 后 TextEdit 会指向主文件的错误位置（真实 monorepo 大头文件必炸）。
    SourceManager &SM = res.Context->getSourceManager();
    if (SM.getFileID(
            SM.getFileLoc(Ref ? Ref->getBeginLoc() : VD->getLocation())) !=
        SM.getMainFileID())
      return;
    // 位置模式：光标必须落在命中的节点（声明或引用）**名字 token** 上；多位置
    // （MCP positions[]）任一命中即可。声明取名字 token 而非整个 VarDecl 范围
    // （后者含初始化器：光标落在 `int s = o.arr[i] + 1;` 的初始化器里时，观测的
    // 应该是初始化器里的表达式，而不是被声明的 s——见表达式级观测）。
    // 顺序要求：先位置过滤再 seen_ 去重——varDecl 与 declRefExpr 两个 matcher
    // 对同一变量各回调一次，若先去重，"位置在引用处"的命中会被未过位置的声明
    // 命中提前占用 seen_ 而整体落空。
    std::vector<std::pair<int, int>> matchedPos;
    if (!args_.positions.empty()) {
      const SourceRange R =
          Ref ? Ref->getSourceRange()
              : SourceRange(VD->getLocation(), VD->getLocation());
      for (const auto &lc : args_.positions)
        if (locInRange(res, R, lc.first, lc.second)) matchedPos.push_back(lc);
      if (matchedPos.empty()) return;
    }
    // 多变量模式（MCP vars[]）：matcher 匹配全部声明，这里按名字集合过滤。
    if (args_.positions.empty() && !args_.vars.empty()) {
      const std::string name = VD->getNameAsString();
      bool in = false;
      for (const std::string &v : args_.vars)
        if (v == name) {
          in = true;
          break;
        }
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
    for (const auto &lc : matchedPos) col_->posHits.insert(lc);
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
      // 局部类（定义在函数体内的类）不能注入 friend：C++ 要求局部类的 friend
      // 函数在类内定义，而本方案把声明与定义拆开（声明进类、定义放文件末尾），
      // 注入会得到 "cannot define friend function in a local class definition"
      // 编译不过。跳过 friend，走成员级展开 / 地址兜底。
      const bool isLocalClass =
          RD && RD->getParentFunctionOrMethod() != nullptr;
      if (RD && !isLocalClass && RD->getBraceRange().isValid() &&
          RD->getIdentifier() && !isTemplatedRecord(RD) &&
          !recordHasStreamOperator(RD)) {
        SourceLocation be = RD->getBraceRange().getEnd();
        SourceManager &SM = res.Context->getSourceManager();
        if (!SM.isInSystemHeader(be) &&
            SM.getFileCharacteristic(be) == SrcMgr::C_User) {
          if (friended_.insert(RD->getCanonicalDecl()).second) {
            std::string indent = lineIndentAt(SM, be);
            // 插入点在类右花括号 `}` 之前。若 `}` 独占一行（其前只有空白），
            // 直接在 `}` 处插入 "  friend ...;\n" + indent —— 不产生多余空行，
            // --strip 整行删除后字节级还原；若 `}` 与类体代码同行（如单行类），
            // 退回 "\n" + indent + friend + indent 形式（仍合法）。
            bool onlyWs = true;
            {
              const unsigned off = SM.getFileOffset(be);
              const FileID fid = SM.getFileID(be);
              StringRef buf = SM.getBufferData(fid);
              size_t ls = off;
              while (ls > 0 && buf[ls - 1] != '\n') --ls;
              for (size_t k = ls; k < off; ++k) {
                if (buf[k] != ' ' && buf[k] != '\t' && buf[k] != '\r') {
                  onlyWs = false;
                  break;
                }
              }
            }
            std::string decl = friendDeclLine(RD->getNameAsString());
            col_->friendInserts.push_back(
                {be, onlyWs ? decl + indent : "\n" + indent + decl + indent});
            col_->friendDefs.push_back(friendDefText(*res.Context, RD));
          }
          fmt.streamable = true;
          fmt.expr =
              var;  // 与 operator<< 实查分支一致：观测行 << 表达式必须是变量
        }
      }
    }
    // 成员级展开（不改头文件、不注入 friend）：仍不可流式且为有完整定义的
    // class/struct 时，生成 IIFE 逐个打印 public 成员（见 type_format）。
    if (!fmt.streamable)
      memberExpansionForQualType(*res.Context, VD->getType(), var, &fmt);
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
          res, dyn_cast_or_null<FunctionDecl>(VD->getParentFunctionOrMethod()));
    } else {
      at = insertLocAtFunctionBodyStart(res,
                                        enclosingFunction(*res.Context, Ref));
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
        if (const auto *F = gp[0].get<ForStmt>()) body = F->getBody();
        else if (const auto *I = gp[0].get<IfStmt>()) body = I->getThen();
        else if (const auto *S = gp[0].get<SwitchStmt>()) body = S->getBody();
        else if (const auto *W = gp[0].get<WhileStmt>()) body = W->getBody();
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
  SourceLocation insertLocAtFunctionBodyStart(
      const MatchFinder::MatchResult &res, const FunctionDecl *FD) const {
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
  bool alreadyObserved(const MatchFinder::MatchResult &res, SourceLocation at,
                       const std::string &marker) const {
    if (!at.isValid() || marker.empty()) return false;
    SourceManager &SM = res.Context->getSourceManager();
    bool invalid = false;
    const char *data = SM.getCharacterData(at, &invalid);
    if (invalid || !data) return false;
    return textHasMarker(data, marker);
  }

  // ---- 表达式级观测（position 模式）：成员访问 / 内建下标 / 解引用 ----
  // 光标落在 obj.field、arr[i]、*p 这类**纯左值**表达式上时，在它所在的最内层
  // 简单语句之后插入观测行，打印表达式源码文本。约束：
  //   - 只接受可安全重复求值的表达式（无调用/赋值/自增自减/new/重载运算符），
  //     否则观测行会改变程序语义；
  //   - 位置落在变量 token 上时让位给变量路径（已有语义：解析到声明处）；
  //   - 同一位置多个候选取最内层（范围最小者）；跨位置按 (line,col) 排序产出；
  //   - 不做 friend 注入；不可流式时地址兜底，位域取不了地址则放弃。

  // 位置是否落在表达式内的某个变量 token（DeclRefExpr → VarDecl）上。
  bool positionOnVarToken(const MatchFinder::MatchResult &res, const Expr *E,
                          int line, int col) const {
    llvm::SmallVector<const Stmt *, 32> stack;
    stack.push_back(E);
    while (!stack.empty()) {
      const Stmt *cur = stack.pop_back_val();
      if (const auto *DRE = dyn_cast<DeclRefExpr>(cur)) {
        if (isa<VarDecl>(DRE->getDecl()) &&
            locInRange(res, DRE->getSourceRange(), line, col))
          return true;
      }
      for (const Stmt *ch : cur->children())
        if (ch) stack.push_back(ch);
    }
    return false;
  }

  // 候选收集：按位置过滤 + 取最内层；真正产出在 flush（emitExpr）。
  void handleExpr(const MatchFinder::MatchResult &res, const Expr *E) {
    if (args_.positions.empty()) return;  // 仅位置模式
    SourceManager &SM = res.Context->getSourceManager();
    SourceLocation b = SM.getSpellingLoc(E->getBeginLoc());
    SourceLocation e = SM.getSpellingLoc(E->getEndLoc());
    if (b.isInvalid() || e.isInvalid()) return;
    if (b.isMacroID() || e.isMacroID()) return;  // 宏展开内不处理
    if (SM.getFileID(b) != SM.getMainFileID() ||
        SM.getFileID(e) != SM.getMainFileID())
      return;
    if (!isPureLValueTarget(E)) return;
    if (E->getType()->isDependentType()) return;  // 模板里类型未知，放弃
    for (const auto &lc : args_.positions) {
      if (!locInRange(res, E->getSourceRange(), lc.first, lc.second)) continue;
      if (positionOnVarToken(res, E, lc.first, lc.second)) continue;
      unsigned len = SM.getFileOffset(e) - SM.getFileOffset(b);
      auto it = exprCands_.find(lc);
      if (it == exprCands_.end() || len < it->second.len)
        exprCands_[lc] = ExprCand{E, len};
      col_->posHits.insert(lc);
    }
  }

  // 产出单个表达式候选的观测行。
  void emitExpr(ASTContext &Ctx, const Expr *E) {
    SourceManager &SM = Ctx.getSourceManager();
    const LangOptions &LO = Ctx.getLangOpts();
    bool invalid = false;
    StringRef txt = Lexer::getSourceText(
        CharSourceRange::getTokenRange(E->getSourceRange()), SM, LO, &invalid);
    if (invalid || txt.empty()) return;
    // 跨行表达式不观测：strip 是按行约定，跨行观测语句删不干净
    if (txt.find('\n') != StringRef::npos || txt.find('\r') != StringRef::npos)
      return;
    const std::string expr = txt.str();
    const Stmt *inner = innermostSimpleStmt(Ctx, E);
    if (!inner) return;
    auto sp = Ctx.getParents(*inner);
    const Stmt *parent = sp.empty() ? nullptr : sp[0].get<Stmt>();
    if (!parent || !isa<CompoundStmt>(parent)) return;
    // 插入点 = 语句结尾的 ';' 之后。各类节点的结束位置口径不一：DeclStmt 的
    // end 就是 ';'；表达式语句（Expr）与 ReturnStmt 的 end 是表达式末 token，
    // 不含 ';'——直接用会把观测行插到 ';' 之前，strip 删行后原语句丢分号
    // （字节级还原与编译都破坏）。统一：末 token 是 ';' 就用它，否则跳到下一个
    // token 并要求它是 ';'。
    const SourceLocation endLoc = inner->getSourceRange().getEnd();
    Token endTok;
    SourceLocation at;
    // 注意：Lexer::getRawToken 返回 true 表示**失败**（"true if there was a
    // failure"），成功是 false。
    if (!Lexer::getRawToken(endLoc, endTok, SM, LO,
                            /*IgnoreWhiteSpace=*/true) &&
        endTok.getKind() == tok::semi) {
      at = Lexer::getLocForEndOfToken(endLoc, 0, SM, LO);
    } else {
      auto nx = Lexer::findNextToken(endLoc, SM, LO);
      if (!nx || nx->getKind() != tok::semi) return;
      at = Lexer::getLocForEndOfToken(nx->getLocation(), 0, SM, LO);
    }
    at = skipTrailingCommentAndSpace(SM, at);
    if (at.isInvalid()) return;
    const QualType qt = E->getType();
    const std::string type = qt.getAsString();
    AstFormat fmt = formatForQualType(Ctx, qt, expr);
    if (!fmt.streamable && isStreamableViaOperator(Ctx, qt)) {
      fmt.streamable = true;
      fmt.expr = expr;
      fmt.needsSstream = false;
    }
    // 成员级展开（不改头文件）：custom 类型逐个打印 public 成员
    if (!fmt.streamable) memberExpansionForQualType(Ctx, qt, expr, &fmt);
    if (!fmt.streamable) {
      // 位域取不了地址（&obj.bits 非法）→ 放弃该目标
      const auto *ME = dyn_cast<MemberExpr>(E->IgnoreParenImpCasts());
      const auto *FD = ME ? dyn_cast<FieldDecl>(ME->getMemberDecl()) : nullptr;
      if (FD && FD->isBitField()) return;
    }
    // 标签里的表达式文本要按字符串字面量转义（obj["k"] 这类含引号）
    const std::string label = cStringLiteralBody(expr);
    std::string line, marker;
    if (!args_.tmpl.empty()) {
      const std::string e =
          fmt.streamable ? fmt.expr : "(const void*)&(" + expr + ")";
      line = renderObsTemplate(args_.tmpl, expr, e, type, &marker);
      if (marker.empty()) marker = line;
    } else if (fmt.streamable) {
      line = "std::cout << \"[obs] " + label + "=\" << " + fmt.expr +
             " << std::endl;";
      marker = "\"[obs] " + label + "=\"";
    } else {
      line = "std::cout << \"[obs] " + label + " (ptr)=\" << (const void*)&(" +
             expr + ") << \" type=" + cStringLiteralBody(type) +
             "\" << std::endl;";
      marker = "\"[obs] " + label + " (ptr)=\"";
    }
    const char *data = SM.getCharacterData(at, &invalid);
    if (!invalid && data && textHasMarker(data, marker)) return;  // 幂等
    if (!exprEmitted_.insert({at.getRawEncoding(), marker}).second) return;
    const std::string indent = lineIndentAt(SM, at);
    col_->inserts.push_back({at, "\n" + indent + line});
    if (fmt.needsSstream) col_->needsSstream = true;
  }

  // 位置过滤：传入的 position (line,col) 必须落在范围上（含边界）。
  // 命中返回 true；未给 position 时不过滤（此时由 matcher 的 hasName 收敛）。
  bool locInRange(const MatchFinder::MatchResult &res, SourceRange R, int line,
                  int col) const {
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
    mf.addMatcher(callExpr(hasAnyArgument(stringLiteral().bind("func_log_str")))
                      .bind("log_call"),
                  &obs);
    mf.addMatcher(
        callExpr(callee(functionDecl(hasName("operator<<"))),
                 hasArgument(1, stringLiteral().bind("stream_log_str")),
                 hasArgument(0, declRefExpr(to(varDecl(
                                    hasAnyName("cout", "cerr", "clog"))))))
            .bind("log_stream"),
        &obs);
  } else if (args.action == Action::kInject) {
    // 预收集 TU 内可见的 operator<< 声明（inject 类型实查用）。
    // 收集回调在 run() 中先于 handleInject 处理（见 Observer::run）。
    mf.addMatcher(
        functionDecl(hasOverloadedOperatorName("<<")).bind("op_shift"), &obs);
    if (!args.positions.empty()) {
      // 有光标位置时以位置为准：匹配引用（使用处）与声明（定义处），回调里
      // 按 (line,col) 过滤。插件同时传 --var 与 --position，且 --var 可能是
      // 选区文本/整行文本——若按名字匹配，同名变量会被全文件注入、整行文本
      // 又匹配为空。位置过滤才是"选区映射到 AST 节点"的正确语义。
      mf.addMatcher(declRefExpr().bind("target_ref"), &obs);
      mf.addMatcher(varDecl().bind("target_var"), &obs);
      // 表达式级观测：成员访问 / 内建下标 / 解引用（回调里按位置、纯性、
      // 最内层过滤；产出在 flush）。
      mf.addMatcher(memberExpr().bind("target_expr"), &obs);
      mf.addMatcher(arraySubscriptExpr().bind("target_expr"), &obs);
      mf.addMatcher(unaryOperator(hasOperatorName("*")).bind("target_expr"),
                    &obs);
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
    observer_.flush(Ctx);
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

// 头文件 include edit：目标文件已含该 include 则跳过（幂等）；否则插到
// **文件头 include 块**的最后一条 #include 之后（头部无 include 时插到
// 文件开头）。真实工程回归（skia SkFontMgr_win_dw.cpp）：EOF 处还有一条
// #include（供内联定义用），若取全文件最后一条 include，自动补的
// <iostream> 会落在所有代码之后，apply 后编译不过、幂等检查也随之失败。
// 因此只统计第一条真实代码行之前的 include；注释/预处理行不算代码
// （带块注释与字符串字面量状态跟踪）。行尾列语义与观测插入一致
// （col = 行长+1，插在换行符之前）。
// fid/path：目标文件；主文件传 path 空（保持单文件输出协议），friend 注入
// 的类所在头文件传其路径（跨文件 edit，file 字段必填）。
void addHeaderIncludeForFile(SourceManager &SM, FileID fid,
                             const std::string &path, const std::string &header,
                             std::vector<TextEdit> *edits) {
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
  TextEdit e;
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
  if (fid != SM.getMainFileID()) e.file = path;
  edits->push_back(e);
}

void addHeaderInclude(SourceManager &SM, const std::string &header,
                      std::vector<TextEdit> *edits) {
  addHeaderIncludeForFile(SM, SM.getMainFileID(), "", header, edits);
}

// AST 匹配结果 → TextEdit 协议输出。CLI 的 EndSourceFileAction 与 MCP
// 缓存 AST 的重匹配共用：插入/friend/自动 include/整行兜底逻辑两条路径
// 完全一致，保证 CLI 与服务输出字节级一致。
void finalizeEdits(SourceManager &SM, const CliArgs &args, Collector &col,
                   std::vector<TextEdit> *edits, std::string *err) {
  for (auto &p : col.inserts) {
    // 协议不变量：非 friend edit 必须位于主文件（--file）。防御性兜底——
    // 头文件/宏合成位置即便漏过上游过滤，也不允许以主文件行号输出。
    if (SM.getFileID(SM.getFileLoc(p.first)) != SM.getMainFileID()) continue;
    TextEdit e;
    e.start.line = SM.getSpellingLineNumber(p.first);
    e.start.col = SM.getSpellingColumnNumber(p.first);
    e.end = e.start;
    e.text = p.second;
    edits->push_back(e);
  }
  // friend 注入：目标在类所在文件（通常为头文件，跨文件 TextEdit）。
  // 类定义在主文件（--file）时用 --file 路径，否则用 SourceManager 解析
  // 出的头文件路径。头文件缺 <ostream> 时补 `#include <ostream> // [obs-auto]`
  // （friend 声明用到 std::ostream；头文件被主文件先 include 时没有它编译不过）。
  std::set<std::string> ostreamAdded;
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
      if (!e.file.empty() && ostreamAdded.insert(e.file).second)
        addHeaderIncludeForFile(SM, fid, e.file, "ostream", edits);
    }
    edits->push_back(e);
  }
  // friend 函数定义：非 inline，追加到主文件末尾（规划 §4.1 拍板方案：声明进
  // 类定义、定义放 .cpp）。插入点取**最后一个内容行的行尾**（col = 行长+1）：
  // splitlines / 编辑器视图里文件以换行结尾时没有独立的 N+1 行，按 N+1 行
  // 插入会越界；文本以 "\n" 开头接在末行之后。不插空行——--strip 整行删除带
  // `// [obs-friend]` 标记的定义行后字节级还原（文件不以换行结尾时最后一行
  // 由 kEof 路径一起删掉，同样字节级还原）。
  if (!col.friendDefs.empty()) {
    const FileID fid = SM.getMainFileID();
    StringRef buf = SM.getBufferData(fid);
    const bool trailingNl = !buf.empty() && buf.back() == '\n';
    size_t contentEnd = buf.size();
    if (trailingNl) {
      --contentEnd;
      if (contentEnd > 0 && buf[contentEnd - 1] == '\r') --contentEnd;
    }
    size_t lineStart = 0;
    for (size_t i = contentEnd; i-- > 0;)
      if (buf[i] == '\n') {
        lineStart = i + 1;
        break;
      }
    int line = 1;
    for (size_t i = 0; i < lineStart; ++i)
      if (buf[i] == '\n') ++line;
    TextEdit e;
    e.start.line = line;
    e.start.col = static_cast<int>(contentEnd - lineStart) + 1;
    e.end = e.start;
    e.file = args.file;
    std::string body;
    for (const std::string &def : col.friendDefs) body += def;
    while (!body.empty() && body.back() == '\n') body.pop_back();
    e.text = "\n" + body;
    edits->push_back(e);
  }
  // 容器观测表达式用 std::ostringstream：主文件缺 <sstream> 时补 include。
  if (col.needsSstream) addHeaderInclude(SM, "sstream", edits);
  // 整行模式（产品方案 §3.4：选中整行插入该行前）：position 未落在任何
  // 变量 token / 可观测表达式上（无注入）时，在选中行行首插入一行位置标记
  // 日志，缩进跟随原行；空行 / 该行已注入过则跳过。多位置（MCP positions[]）
  // **逐位置**判断：命中过目标的位置跳过（含因幂等/去重而跳过的情况），未命中
  // 的位置各自走整行兜底、同行去重——同批其他位置命中不再让它们静默丢失（N6）。
  // 这里不再要求 var 为空——调用方可能把整行文本当 --var 传过来，按名字匹配
  // 必然为空；位置才是语义依据，整行应走兜底而不是报 "no matching target found"。
  if (args.action == Action::kInject && !args.positions.empty()) {
    std::set<unsigned> doneLines;
    for (const auto &lc : args.positions) {
      if (col.posHits.count(lc)) continue;  // 该位置命中过目标，不走整行兜底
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
      e.text = lineIndentAt(SM, ls) + "std::cout << \"[obs] line " +
               std::to_string(L) + "\" << std::endl;\n";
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
  if (edits->empty() && err) { *err = "no matching target found"; }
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
    finalizeEdits(getCompilerInstance().getSourceManager(), args_, col_, edits_,
                  err_);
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

}  // namespace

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

// 在（缓存的或新建的）AST 上跑 matcher 并产出 TextEdit。CLI 路径经
// EngineAction::EndSourceFileAction 走同一 finalizeEdits，输出字节级一致。
void matchAndFinalize(ASTContext &Ctx, SourceManager &SM, const CliArgs &args,
                      std::vector<TextEdit> *edits, std::string *err) {
  Collector col;
  Observer obs(args, &col);
  MatchFinder mf;
  setupMatchers(mf, obs, args);
  mf.matchAST(Ctx);
  obs.flush(Ctx);
  finalizeEdits(SM, args, col, edits, err);
}

}  // namespace logc
