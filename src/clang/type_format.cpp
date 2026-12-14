#include "type_format.h"

#include <string>
#include <utility>
#include <vector>

#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/Type.h"

using namespace clang;

namespace logc {
namespace {

// 容器嵌套上限：元素再嵌套容器时继续展开，超过则该元素回退地址。
constexpr int kMaxContainerDepth = 2;

bool isStdRecord(const CXXRecordDecl *RD, llvm::StringRef name) {
  return RD && RD->isInStdNamespace() && RD->getName() == name;
}

// 取类模板特化的第 i 个类型实参（非类型实参返回空 QualType）。
QualType templateTypeArg(const ClassTemplateSpecializationDecl *CTSD,
                         unsigned i) {
  if (!CTSD) return QualType();
  const auto &args = CTSD->getTemplateArgs();
  if (i >= args.size()) return QualType();
  if (args[i].getKind() != TemplateArgument::Type) return QualType();
  return args[i].getAsType();
}

// char 系内建类型（可流式；char16/32 除外——其 operator<< 在 C++20 被删除）。
bool isNarrowChar(BuiltinType::Kind k) {
  return k == BuiltinType::Char_S || k == BuiltinType::Char_U ||
         k == BuiltinType::SChar || k == BuiltinType::UChar ||
         k == BuiltinType::WChar_S || k == BuiltinType::WChar_U;
}

// std::basic_string / basic_string_view<char|wchar_t>：可流式。
// char8/16/32 特化不可流式（回退地址）。
bool isStreamableStdString(const CXXRecordDecl *RD) {
  if (!isStdRecord(RD, "basic_string") && !isStdRecord(RD, "basic_string_view"))
    return false;
  const auto *CTSD = dyn_cast<ClassTemplateSpecializationDecl>(RD);
  QualType charTy = templateTypeArg(CTSD, 0);
  if (charTy.isNull()) return false;
  const auto *BT = charTy->getAs<BuiltinType>();
  return BT && isNarrowChar(BT->getKind());
}

// 元素表达式：可流式用生成表达式；否则地址打印（容器元素无位域，取地址合法）。
std::string elemExpr(const AstFormat &f, const std::string &access) {
  if (f.streamable) return f.expr;
  return "(const void*)&" + access;
}

// 序列容器（vector/deque/list/set/array...）：range-for 逐元素打印。
// map 系：打印 key: value 对。生成 IIFE（立即调用 lambda），名字带深度
// 后缀避免嵌套时遮蔽。
AstFormat containerFormat(ASTContext &Ctx, const CXXRecordDecl *RD,
                          const std::string &var, int depth) {
  AstFormat out;
  const auto *CTSD = dyn_cast<ClassTemplateSpecializationDecl>(RD);
  if (!CTSD) return out;
  const std::string name = RD->getNameAsString();
  const bool isMap = name == "map" || name == "multimap" ||
                     name == "unordered_map" || name == "unordered_multimap";
  const std::string sfx = std::to_string(depth);
  const std::string e = "_e" + sfx;
  const std::string os = "_os" + sfx;
  const std::string first = "_first" + sfx;

  std::string body;
  if (isMap) {
    QualType keyTy = templateTypeArg(CTSD, 0);
    QualType valTy = templateTypeArg(CTSD, 1);
    if (keyTy.isNull() || valTy.isNull()) return out;
    AstFormat kf = formatForQualType(Ctx, keyTy, e + ".first", depth + 1);
    AstFormat vf = formatForQualType(Ctx, valTy, e + ".second", depth + 1);
    body = os + " << " + elemExpr(kf, e + ".first") + " << \": \" << " +
           elemExpr(vf, e + ".second") + ";";
    out.needsSstream = kf.needsSstream || vf.needsSstream;
  } else {
    QualType elemTy = templateTypeArg(CTSD, 0);
    if (elemTy.isNull()) return out;
    AstFormat ef = formatForQualType(Ctx, elemTy, e, depth + 1);
    body = os + " << " + elemExpr(ef, e) + ";";
    out.needsSstream = ef.needsSstream;
  }
  out.streamable = true;
  out.needsSstream = true;
  out.expr = "[&]{ std::ostringstream " + os + "; " + os + " << \"[\"; bool " +
             first + " = true; for (const auto& " + e + " : " + var + ") { " +
             "if (!" + first + ") " + os + " << \", \"; " + first +
             " = false; " + body + " } " + os + " << \"]\"; return " + os +
             ".str(); }()";
  return out;
}

bool isStdContainer(const CXXRecordDecl *RD) {
  static const char *kContainers[] = {"vector",
                                      "deque",
                                      "list",
                                      "forward_list",
                                      "array",
                                      "set",
                                      "multiset",
                                      "unordered_set",
                                      "unordered_multiset",
                                      "map",
                                      "multimap",
                                      "unordered_map",
                                      "unordered_multimap"};
  if (!RD || !RD->isInStdNamespace()) return false;
  const std::string n = RD->getNameAsString();
  for (const char *c : kContainers)
    if (n == c) return true;
  return false;
}

}  // namespace

AstFormat formatForQualType(ASTContext &Ctx, QualType type,
                            const std::string &varExpr, int depth) {
  AstFormat f;
  type = type.getNonReferenceType().getUnqualifiedType();
  if (type.isNull()) return f;

  // ---- 内建类型 ----
  if (const auto *BT = type->getAs<BuiltinType>()) {
    switch (BT->getKind()) {
      case BuiltinType::Bool:
        f.streamable = true;
        f.expr = "(" + varExpr + " ? \"true\" : \"false\")";
        return f;
      case BuiltinType::Char8:
      case BuiltinType::Char16:
      case BuiltinType::Char32:
        // operator<< 对 char8/16/32_t 已删除（C++20）：按码元数值打印
        f.streamable = true;
        f.expr = "static_cast<unsigned>(" + varExpr + ")";
        return f;
      case BuiltinType::Char_S:
      case BuiltinType::Char_U:
      case BuiltinType::SChar:
      case BuiltinType::UChar:
      case BuiltinType::WChar_S:
      case BuiltinType::WChar_U:
      case BuiltinType::Short:
      case BuiltinType::UShort:
      case BuiltinType::Int:
      case BuiltinType::UInt:
      case BuiltinType::Long:
      case BuiltinType::ULong:
      case BuiltinType::LongLong:
      case BuiltinType::ULongLong:
      case BuiltinType::Float:
      case BuiltinType::Double:
      case BuiltinType::LongDouble:
      case BuiltinType::NullPtr:
        f.streamable = true;
        f.expr = varExpr;
        return f;
      default:
        // __int128 / half / float128 等无 operator<<：交调用方兜底
        return f;
    }
  }

  // ---- 枚举 ----
  if (const auto *ET = type->getAs<EnumType>()) {
    const EnumDecl *ED = ET->getDecl();
    f.streamable = true;
    if (ED->isScoped()) {
      // scoped enum 无隐式转换：按底层类型显式 cast
      QualType under = ED->getIntegerType();
      std::string tn = under.isNull()
                           ? "long long"
                           : under.getUnqualifiedType().getAsString();
      f.expr = "static_cast<" + tn + ">(" + varExpr + ")";
    } else {
      f.expr = varExpr;  // unscoped：隐式整型提升
    }
    return f;
  }

  // ---- 指针 ----
  if (const auto *PT = type->getAs<PointerType>()) {
    QualType pointee = PT->getPointeeType().getUnqualifiedType();
    if (pointee->isFunctionType()) {
      // 函数指针 << 会走 bool 隐式转换打印 1：显式转 const void* 打印目标地址
      //（reinterpret_cast 函数指针→void* 为条件支持，主流平台均可用）
      f.streamable = true;
      f.expr = "(const void*)" + varExpr;
      return f;
    }
    if (const auto *PBT = pointee->getAs<BuiltinType>()) {
      BuiltinType::Kind k = PBT->getKind();
      if (isNarrowChar(k)) {
        f.streamable = true;  // C 字符串 / 宽字符串
        f.expr = varExpr;
        return f;
      }
      if (k == BuiltinType::Char8 || k == BuiltinType::Char16 ||
          k == BuiltinType::Char32) {
        f.streamable = true;  // 不可流式的字符串指针：打印指针值
        f.expr = "(const void*)" + varExpr;
        return f;
      }
    }
    // 其余对象指针 / void*：隐式转 const void* 打印地址
    f.streamable = true;
    f.expr = varExpr;
    return f;
  }
  if (type->isMemberPointerType()) return f;  // 成员指针：交调用方地址兜底

  // ---- Record：std::string 系 / STL 容器 / 其他 ----
  if (const auto *RT = type->getAs<RecordType>()) {
    const auto *RD = dyn_cast<CXXRecordDecl>(RT->getDecl()->getDefinition());
    if (!RD) RD = dyn_cast<CXXRecordDecl>(RT->getDecl());
    if (RD) {
      if (isStreamableStdString(RD)) {
        f.streamable = true;
        f.expr = varExpr;
        return f;
      }
      if (depth < kMaxContainerDepth && isStdContainer(RD))
        return containerFormat(Ctx, RD, varExpr, depth);
    }
  }
  return f;  // 其他类型：调用方走 operator<< 实查 / friend / 成员展开 / 地址兜底
}

bool memberExpansionForQualType(ASTContext &Ctx, QualType type,
                                const std::string &expr, AstFormat *out) {
  type = type.getNonReferenceType().getUnqualifiedType();
  if (type.isNull() || !out) return false;
  const auto *RT = type->getAs<RecordType>();
  if (!RT) return false;
  const RecordDecl *RD = RT->getDecl()->getDefinition();
  if (!RD || RD->isUnion() || RD->isDependentType()) return false;
  constexpr size_t kMaxMembers = 16;
  std::vector<std::pair<std::string, std::string>>
      pieces;  // (成员名, 打印表达式)
  for (const FieldDecl *FD : RD->fields()) {
    if (FD->getAccess() != AS_public) continue;  // 注入点不一定在类作用域内
    if (FD->isAnonymousStructOrUnion() || !FD->getIdentifier()) continue;
    const QualType ft = FD->getType();
    if (ft->isDependentType() || ft->isIncompleteType()) continue;
    if (ft.isVolatileQualified()) continue;  // 取地址会丢 volatile（非法）
    const std::string name = FD->getNameAsString();
    const std::string access = "_mo." + name;
    AstFormat mf = formatForQualType(Ctx, ft, access, /*depth=*/0);
    std::string e;
    if (mf.streamable) {
      e = mf.expr;
    } else if (FD->isBitField()) {
      continue;  // 位域取不了地址
    } else if (ft->isArrayType()) {
      e = "(const void*)" + access;  // 数组：首元素地址
    } else {
      e = "(const void*)&" + access;
    }
    pieces.emplace_back(name, e);
    if (pieces.size() > kMaxMembers) return false;  // 太多成员：回退地址
  }
  if (pieces.empty()) return false;
  std::string body;
  for (size_t i = 0; i < pieces.size(); ++i) {
    body += (i ? " << \", " : "_mos << \"{");
    body += pieces[i].first + ": \" << " + pieces[i].second;
  }
  body += " << \"}\";";
  out->streamable = true;
  out->needsSstream = true;
  out->expr = "[&]{ const auto& _mo = " + expr + "; std::ostringstream _mos; " +
              body + " return _mos.str(); }()";
  return true;
}

}  // namespace logc