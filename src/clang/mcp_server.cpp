#include "mcp_server.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "../logengine/args.h"
#include "../logengine/discover.h"
#include "../logengine/file_apply.h"
#include "../logengine/json.h"
#include "../logengine/text_edit.h"
#include "engine_clang.h"
#include "ops.h"

namespace logc {
namespace {

constexpr const char *kProtocolVersion = "2024-11-05";
// 服务端版本来自 CMake project(VERSION)（LOGCOMMENTER_VERSION），发版时只改
// CMakeLists.txt 一处；脱离 CMake 的裸编译退化为 0.0.0。
#ifndef LOGCOMMENTER_VERSION
#define LOGCOMMENTER_VERSION "0.0.0"
#endif
constexpr const char *kServerVersion = LOGCOMMENTER_VERSION;

JsonValue toolSchema(const char *name, const char *desc,
                     std::vector<std::pair<std::string, JsonValue>> props,
                     std::vector<std::string> required) {
  JsonValue schema = JsonValue::object();
  schema.set("type", JsonValue::of("object"));
  JsonValue pj = JsonValue::object();
  for (auto &kv : props) pj.set(kv.first, std::move(kv.second));
  schema.set("properties", std::move(pj));
  JsonValue req = JsonValue::array();
  for (auto &r : required) req.push(JsonValue::of(r));
  schema.set("required", std::move(req));
  JsonValue t = JsonValue::object();
  t.set("name", JsonValue::of(name));
  t.set("description", JsonValue::of(desc));
  t.set("inputSchema", std::move(schema));
  return t;
}

JsonValue strProp(const char *desc) {
  JsonValue p = JsonValue::object();
  p.set("type", JsonValue::of("string"));
  p.set("description", JsonValue::of(desc));
  return p;
}
JsonValue boolProp(const char *desc) {
  JsonValue p = JsonValue::object();
  p.set("type", JsonValue::of("boolean"));
  p.set("description", JsonValue::of(desc));
  return p;
}
JsonValue strArrayProp(const char *desc) {
  JsonValue p = JsonValue::object();
  p.set("type", JsonValue::of("array"));
  JsonValue items = JsonValue::object();
  items.set("type", JsonValue::of("string"));
  p.set("items", std::move(items));
  p.set("description", JsonValue::of(desc));
  return p;
}

JsonValue toolsList() {
  JsonValue tools = JsonValue::array();
  tools.push(toolSchema(
      "inject",
      "向 C++ 源文件注入类型感知观测日志（返回 1-based TextEdit JSON；"
      "write=true 直接落盘）。vars 多变量单趟解析；positions 优先于 vars。",
      {{"file", strProp("源文件绝对路径")},
       {"compile_commands",
        strProp(
            "compile_commands.json 路径（省略则自 file 所在目录向上探测）")},
       {"vars", strArrayProp("变量名列表（多目标单趟解析）")},
       {"var", strProp("单变量名（vars 的便捷形式）")},
       {"positions", strArrayProp("光标位置 \"line:col\" 列表（1-based）")},
       {"position", strProp("单位置 \"line:col\"（positions 的便捷形式）")},
       {"template", strProp("观测模板，{var}/{expr}/{type} 占位符")},
       {"friend", boolProp("对象不可流式时注入 friend operator<<（改头文件）")},
       {"write", boolProp("edit 直接写入目标文件")}},
      {"file"}));
  tools.push(toolSchema(
      "comment",
      "注释含标记的日志语句（file 可为目录批量；返回 TextEdit JSON）。",
      {{"file", strProp("源文件或目录绝对路径")},
       {"compile_commands",
        strProp(
            "compile_commands.json 路径（省略则自 file 所在目录向上探测）")},
       {"marker", strProp("日志标记（默认 pengtest）")},
       {"write", boolProp("edit 直接写入目标文件")}},
      {"file"}));
  tools.push(toolSchema(
      "strip",
      "整行移除观测日志（纯文本，无需 compile_commands；file 可为目录）。",
      {{"file", strProp("源文件或目录绝对路径")},
       {"write", boolProp("edit 直接写入目标文件")}},
      {"file"}));
  tools.push(toolSchema(
      "stats",
      "会话运行统计（调优/诊断）：AST 缓存条数/上限/成本估算/预算、命中与未命中、"
      "逐出、成功 parse、降级、常驻索引数。无需参数。",
      {}, {}));
  JsonValue r = JsonValue::object();
  r.set("tools", std::move(tools));
  return r;
}

// tool 执行结果：json 为协议输出文本；code!=0 时 isError，text 承载错误。
struct ToolOut {
  int code = 0;
  std::string text;
  std::string warn;
};

ToolOut toolInject(const CliArgs &a, const std::string &exePath,
                   EngineSession *session) {
  ToolOut o;
  std::vector<TextEdit> edits;
  std::string err, warn;
  if (!runClangEngine(a, a.compileJson, exePath, &edits, &err, &warn,
                      session)) {
    o.code = 1;
    o.text = "error: " + err;
    return o;
  }
  o.warn = warn;
  if (a.write) {
    WriteResult wr = applyEditsToFiles(a.file, edits);
    if (!wr.ok) {
      o.code = 1;
      o.text = "error: --write: " + wr.error;
      return o;
    }
  }
  o.text = editsToJson(a.file, edits);
  return o;
}

ToolOut dispatchTool(const std::string &name, const JsonValue &args,
                     const std::string &exePath, EngineSession *session,
                     std::string *paramErr) {
  ToolOut o;
  CliArgs a;
  if (name == "stats") {
    // 会话可观测性：缓存命中率/内存预算/降级次数等，便于重模板工程调优。
    EngineSessionStats st = engineSessionStats(session);
    JsonValue j = JsonValue::object();
    j.set("cacheEntries", JsonValue::of(static_cast<double>(st.cacheEntries)));
    j.set("cacheCap", JsonValue::of(static_cast<double>(st.cacheCap)));
    j.set("usedBytes", JsonValue::of(static_cast<double>(st.usedBytes)));
    j.set("budgetBytes", JsonValue::of(static_cast<double>(st.budgetBytes)));
    j.set("cacheHits", JsonValue::of(static_cast<double>(st.cacheHits)));
    j.set("cacheMisses", JsonValue::of(static_cast<double>(st.cacheMisses)));
    j.set("evictions", JsonValue::of(static_cast<double>(st.evictions)));
    j.set("parses", JsonValue::of(static_cast<double>(st.parses)));
    j.set("fallbacks", JsonValue::of(static_cast<double>(st.fallbacks)));
    j.set("indexes", JsonValue::of(static_cast<double>(st.indexes)));
    o.text = j.dump();
    return o;
  }
  const JsonValue *file = args.find("file");
  if (!file || !file->isString() || file->str.empty()) {
    *paramErr = "file (non-empty string) is required";
    return o;
  }
  a.file = file->str;
  if (const JsonValue *w = args.find("write"); w && w->isBool())
    a.write = w->boolean;
  if (const JsonValue *m = args.find("marker");
      m && m->isString() && !m->str.empty())
    a.marker = m->str;

  if (name == "strip") {
    a.action = Action::kStrip;
    OpsResult r = runStripOps(a);
    o.code = r.code;
    o.text = r.code == 0 ? r.json : r.stderrMsg;
    if (r.code == 0) o.warn = r.stderrMsg;
    return o;
  }
  const JsonValue *cc = args.find("compile_commands");
  if (cc && cc->isString() && !cc->str.empty()) {
    a.compileJson = cc->str;
  } else {
    // 省略 compile_commands：自 file 所在目录逐级向上探测（与 CLI 一致）
    a.compileJson = discoverCompileCommands(a.file);
    if (a.compileJson.empty()) {
      *paramErr = "compile_commands not given and none found from " + a.file +
                  " upward";
      return o;
    }
  }
  if (name == "comment") {
    a.action = Action::kComment;
    OpsResult r = runCommentOps(a, exePath, session);
    o.code = r.code;
    o.text = r.code == 0 ? r.json : r.stderrMsg;
    if (r.code == 0) o.warn = r.stderrMsg;
    return o;
  }
  if (name == "inject") {
    a.action = Action::kInject;
    if (const JsonValue *t = args.find("template");
        t && t->isString() && !t->str.empty())
      a.tmpl = t->str;
    if (const JsonValue *f = args.find("friend"); f && f->isBool())
      a.friend_ = f->boolean;
    // vars[]（去重、保序）；兼容单 var。
    auto addVar = [&](const std::string &v) {
      if (v.empty()) return;
      for (const auto &x : a.vars)
        if (x == v) return;
      a.vars.push_back(v);
    };
    if (const JsonValue *vs = args.find("vars"); vs && vs->isArray())
      for (const auto &v : vs->arr)
        if (v.isString()) addVar(v.str);
    if (const JsonValue *v = args.find("var"); v && v->isString())
      addVar(v->str);
    // positions[]（"line:col"）；兼容单 position。
    auto addPos = [&](const std::string &s) {
      int l = -1, c = -1;
      if (!parsePosition(s, &l, &c)) return;
      for (const auto &p : a.positions)
        if (p.first == l && p.second == c) return;
      a.positions.emplace_back(l, c);
    };
    if (const JsonValue *ps = args.find("positions"); ps && ps->isArray())
      for (const auto &p : ps->arr)
        if (p.isString()) addPos(p.str);
    if (const JsonValue *p = args.find("position"); p && p->isString())
      addPos(p->str);
    // 降级路径镜像（templateFallback 用 var/line/col）。
    if (!a.vars.empty()) a.var = a.vars[0];
    if (!a.positions.empty()) {
      a.line = a.positions[0].first;
      a.col = a.positions[0].second;
    }
    // 缺目标：既无 var/vars 也无 position/positions 时没有可观测对象，
    // 静默返回空 edits 容易让调用方误以为"已注入但无输出"，直接报参数错。
    if (a.vars.empty() && a.positions.empty()) {
      *paramErr = "inject: need var/vars or position/positions";
      return o;
    }
    return toolInject(a, exePath, session);
  }
  *paramErr = "unknown tool: " + name;
  return o;
}

void sendMsg(const JsonValue &msg) {
  std::cout << msg.dump() << "\n" << std::flush;
}

void sendResult(const JsonValue &id, JsonValue result) {
  JsonValue r = JsonValue::object();
  r.set("jsonrpc", JsonValue::of("2.0"));
  r.set("id", id);
  r.set("result", std::move(result));
  sendMsg(r);
}

void sendError(const JsonValue &id, int code, const std::string &msg) {
  JsonValue e = JsonValue::object();
  e.set("code", JsonValue::of(static_cast<double>(code)));
  e.set("message", JsonValue::of(msg));
  JsonValue r = JsonValue::object();
  r.set("jsonrpc", JsonValue::of("2.0"));
  r.set("id", id);
  r.set("error", std::move(e));
  sendMsg(r);
}

}  // namespace

int runMcpServer(const std::string &exePath) {
  EngineSession *session = createEngineSession();
  std::string line;
  while (std::getline(std::cin, line)) {
    if (line.empty()) continue;
    JsonValue req;
    std::string perr;
    if (!jsonParse(line, &req, &perr) || !req.isObject()) {
      sendError(JsonValue(), -32700, "parse error: " + perr);
      continue;
    }
    const JsonValue *method = req.find("method");
    if (!method || !method->isString()) {
      sendError(JsonValue(), -32600, "invalid request: missing method");
      continue;
    }
    const std::string m = method->str;
    const JsonValue *idp = req.find("id");
    JsonValue id = idp ? *idp : JsonValue();
    const bool isNotification = (idp == nullptr);
    const JsonValue *params = req.find("params");
    JsonValue emptyObj = JsonValue::object();
    const JsonValue &p = (params && params->isObject()) ? *params : emptyObj;

    if (m == "initialize") {
      JsonValue r = JsonValue::object();
      std::string ver = kProtocolVersion;
      if (const JsonValue *pv = p.find("protocolVersion"); pv && pv->isString())
        ver = pv->str;  // 回显客户端版本（stdio 传输兼容多版本）
      r.set("protocolVersion", JsonValue::of(ver));
      JsonValue caps = JsonValue::object();
      caps.set("tools", JsonValue::object());
      r.set("capabilities", std::move(caps));
      JsonValue info = JsonValue::object();
      info.set("name", JsonValue::of("logcommenter"));
      info.set("version", JsonValue::of(kServerVersion));
      r.set("serverInfo", std::move(info));
      r.set(
          "instructions",
          JsonValue::of(
              "C++ 观测日志工具：inject 注入类型感知日志（返回 1-based TextEdit "
              "JSON，write=true 落盘），comment 注释标记日志，strip 整行移除观测，"
              "stats 查询会话缓存/命中/预算统计。"
              "inject/comment 需要 compile_commands.json（省略则自 file 所在"
              "目录向上探测）；同一文件未修改时重复调用命中 AST 缓存（毫秒级）。"
              "多目标用 vars[]/positions[] 单趟产出。"));
      sendResult(id, std::move(r));
    } else if (m == "notifications/initialized" ||
               m == "notifications/cancelled") {
      // 通知：无响应。
    } else if (m == "ping") {
      sendResult(id, JsonValue::object());
    } else if (m == "tools/list") {
      sendResult(id, toolsList());
    } else if (m == "resources/list") {
      // 无资源能力：空清单应答（部分客户端会探测，避免 method not found）
      JsonValue r = JsonValue::object();
      r.set("resources", JsonValue::array());
      sendResult(id, std::move(r));
    } else if (m == "prompts/list") {
      JsonValue r = JsonValue::object();
      r.set("prompts", JsonValue::array());
      sendResult(id, std::move(r));
    } else if (m == "tools/call") {
      const JsonValue *name = p.find("name");
      if (!name || !name->isString()) {
        sendError(id, -32602, "tools/call: name (string) required");
        continue;
      }
      const JsonValue *args = p.find("arguments");
      JsonValue emptyArgs = JsonValue::object();
      const JsonValue &aj = (args && args->isObject()) ? *args : emptyArgs;
      std::string paramErr;
      // 进度通知（可选）：客户端在 params._meta.progressToken 给了 token 时，
      // 引擎执行期间发 notifications/progress（立即一条，之后每秒一条；重 TU
      // 冷解析可达数秒，客户端据此显示"仍在解析"）。服务端单线程：ticker 只在
      // dispatchTool 期间写 stdout，join 之后才发结果，不存在并发写。
      const JsonValue *meta = p.find("_meta");
      const JsonValue *ptok =
          (meta && meta->isObject()) ? meta->find("progressToken") : nullptr;
      std::atomic<bool> stop{false};
      std::thread ticker;
      if (ptok && (ptok->isString() || ptok->isNumber())) {
        const JsonValue token = *ptok;
        ticker = std::thread([&stop, token]() {
          const auto t0 = std::chrono::steady_clock::now();
          for (;;) {
            const double sec = std::chrono::duration<double>(
                                   std::chrono::steady_clock::now() - t0)
                                   .count();
            JsonValue pp = JsonValue::object();
            pp.set("progressToken", token);
            pp.set("progress", JsonValue::of(sec));
            pp.set("total", JsonValue::of(0.0));
            pp.set("message", JsonValue::of("parsing (elapsed seconds)"));
            JsonValue n = JsonValue::object();
            n.set("jsonrpc", JsonValue::of("2.0"));
            n.set("method", JsonValue::of("notifications/progress"));
            n.set("params", std::move(pp));
            sendMsg(n);
            for (int i = 0; i < 100 && !stop.load(); ++i)
              std::this_thread::sleep_for(std::chrono::milliseconds(10));
            if (stop.load()) break;
          }
        });
      }
      ToolOut o = dispatchTool(name->str, aj, exePath, session, &paramErr);
      if (ticker.joinable()) {
        stop.store(true);
        ticker.join();
      }
      if (!paramErr.empty()) {
        sendError(id, -32602, paramErr);
        continue;
      }
      JsonValue content = JsonValue::array();
      JsonValue c0 = JsonValue::object();
      c0.set("type", JsonValue::of("text"));
      c0.set("text", JsonValue::of(o.text));
      content.push(std::move(c0));
      if (!o.warn.empty()) {
        JsonValue c1 = JsonValue::object();
        c1.set("type", JsonValue::of("text"));
        c1.set("text", JsonValue::of("warning: " + o.warn));
        content.push(std::move(c1));
      }
      JsonValue r = JsonValue::object();
      r.set("content", std::move(content));
      if (o.code != 0) r.set("isError", JsonValue::of(true));
      sendResult(id, std::move(r));
    } else {
      if (!isNotification) sendError(id, -32601, "method not found: " + m);
    }
  }
  destroyEngineSession(session);
  return 0;
}

}  // namespace logc