#!/usr/bin/env python3
"""MCP 模式 E2E：stdio JSON-RPC 协议 + AST 缓存命中省时 + 多目标单趟解析
+ write/strip 闭环 + 错误协议。

覆盖场景：
  P1. initialize / notifications/initialized / ping / tools/list（三个 tool）
  P2. inject(var)：产出 TextEdit；同一文件第二次调用必须命中 AST 缓存
      （LOGC_TIMING 的 ast-cache-hit 标记），输出字节级一致且显著更快
  P3. inject(vars[])：多变量单趟解析（一次 parse+match 产出全部 edit）
  P4. inject(positions[])：多位置单趟解析
  P5. comment：sample.cpp 的 pengtest 日志被注释
  P6. write=true 闭环（临时副本）：inject 落盘 → 重复 inject 幂等（0 新 edit，
      文件 mtime 变化必须使缓存失效重 parse）→ strip 落盘字节级还原
  P7. 错误协议：缺参 -32602 / 未知 tool -32602 / 未知 method -32601 /
      畸形 JSON -32700；stdin EOF 退出码 0

用法: e2e_mcp.py <logcommenter> <source.cpp> <compile_commands.json>
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from e2e_locate import locate  # noqa: E402


def fail(msg):
    sys.exit("FAIL: " + msg)


class McpClient:
    def __init__(self, exe):
        self.proc = subprocess.Popen(
            [exe, "--mcp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE, text=True, encoding="utf-8",
            env=dict(os.environ, LOGC_DISABLE_PCH="1", LOGC_TIMING="1"))
        self.stderr_lines = []
        self.notifications = []  # 无 id 的服务端通知（进度等）
        self._t = threading.Thread(target=self._drain_stderr, daemon=True)
        self._t.start()
        self._id = 0

    def _drain_stderr(self):
        for line in self.proc.stderr:
            self.stderr_lines.append(line.rstrip("\n"))

    def send(self, obj):
        self.proc.stdin.write(json.dumps(obj) + "\n")
        self.proc.stdin.flush()

    def request(self, method, params=None):
        self._id += 1
        rid = self._id
        msg = {"jsonrpc": "2.0", "id": rid, "method": method}
        if params is not None:
            msg["params"] = params
        self.send(msg)
        while True:
            line = self.proc.stdout.readline()
            if not line:
                fail("server closed stdout while waiting for %s" % method)
            resp = json.loads(line)
            if "id" not in resp:
                self.notifications.append(resp)
                continue
            if resp.get("id") == rid:
                return resp

    def notify(self, method, params=None):
        msg = {"jsonrpc": "2.0", "method": method}
        if params is not None:
            msg["params"] = params
        self.send(msg)

    def call_tool(self, name, arguments, meta=None):
        params = {"name": name, "arguments": arguments}
        if meta is not None:
            params["_meta"] = meta
        return self.request("tools/call", params)

    def tool_json(self, resp):
        if "error" in resp:
            fail("tool error: %s" % resp["error"])
        r = resp["result"]
        if r.get("isError"):
            fail("tool isError: %s" % r["content"])
        return json.loads(r["content"][0]["text"])

    def close(self):
        self.proc.stdin.close()
        rc = self.proc.wait(timeout=30)
        self._t.join(timeout=5)
        return rc

    def wait_totals(self, n, timeout=15.0):
        """等 stderr 收集线程追上：每次引擎执行恰好打一行 [timing] TOTAL。
        服务端写 stderr 标记与写 stdout 响应几乎同时，主线程读到响应后立刻断言
        stderr_lines 会漏掉末尾标记（CI 上偶发 no ast-cache-hit / 趟数多算）。"""
        deadline = time.time() + timeout
        while time.time() < deadline:
            if sum(1 for l in self.stderr_lines
                   if "[timing] TOTAL" in l) >= n:
                return
            time.sleep(0.01)


def edits_of(d):
    # 单文件对象协议 {file, edits}；跨文件数组协议此处不出现
    if isinstance(d, list):
        return [e for g in d for e in g["edits"]]
    return d["edits"]


def main():
    exe, src, cc = (os.path.abspath(x) for x in sys.argv[1:4])
    c = McpClient(exe)

    # P1 握手与 tool 清单
    r = c.request("initialize", {"protocolVersion": "2024-11-05",
                                 "capabilities": {},
                                 "clientInfo": {"name": "e2e", "version": "0"}})
    res = r.get("result", {})
    if res.get("protocolVersion") != "2024-11-05":
        fail("initialize protocolVersion: %s" % res)
    if res.get("serverInfo", {}).get("name") != "logcommenter":
        fail("initialize serverInfo: %s" % res)
    c.notify("notifications/initialized")
    if "result" not in c.request("ping"):
        fail("ping after initialized notification")
    tools = c.request("tools/list")["result"]["tools"]
    names = {t["name"] for t in tools}
    if names != {"inject", "comment", "strip", "stats"}:
        fail("tools/list: %s" % names)
    for t in tools:
        if "inputSchema" not in t:
            fail("tool %s missing inputSchema" % t["name"])
    # 协议完整性：resources/prompts 探测应答空清单（不报 method not found）
    if c.request("resources/list")["result"].get("resources") != []:
        fail("resources/list should be empty array")
    if c.request("prompts/list")["result"].get("prompts") != []:
        fail("prompts/list should be empty array")
    print("P1 initialize/tools-list OK")

    # P2 AST 缓存：同文件同参数第二次调用必须命中且输出一致
    inj = {"file": src, "compile_commands": cc, "var": "total"}
    t0 = time.perf_counter()
    d1 = c.tool_json(c.call_tool("inject", inj))
    t1 = time.perf_counter() - t0
    c.wait_totals(1)
    if not edits_of(d1):
        fail("inject(var) produced no edits")
    t0 = time.perf_counter()
    resp2 = c.call_tool("inject", inj)
    t2 = time.perf_counter() - t0
    d2 = c.tool_json(resp2)
    if json.dumps(d1, sort_keys=True) != json.dumps(d2, sort_keys=True):
        fail("cache-hit output differs from first parse")
    c.wait_totals(2)
    hits = [l for l in c.stderr_lines if "ast-cache-hit" in l]
    if not hits:
        fail("no ast-cache-hit timing marker; stderr:\n" +
             "\n".join(c.stderr_lines))
    if t2 > t1 and t2 > 0.2:
        # 命中必须省时；<200ms 的绝对快路径容忍 CI 计时抖动（缓存命中证据
        # 以 ast-cache-hit 标记为准，上面已断言）
        fail("cache hit not faster: cold %.3fs vs hit %.3fs" % (t1, t2))
    print("P2 ast-cache-hit OK (cold %.3fs -> hit %.3fs)" % (t1, t2))

    # P2b 会话统计（stats 工具）：缓存占用/命中/解析次数可观测
    st = json.loads(c.call_tool("stats", {})["result"]["content"][0]["text"])
    for k in ("cacheEntries", "cacheCap", "usedBytes", "budgetBytes",
              "cacheHits", "cacheMisses", "evictions", "parses", "fallbacks",
              "indexes"):
        if k not in st:
            fail("stats missing %s: %s" % (k, st))
    if st["cacheEntries"] < 1 or st["cacheHits"] < 1 or st["parses"] < 1:
        fail("stats should reflect cached AST + hit + parse: %s" % st)
    if st["budgetBytes"] <= 0 or st["cacheCap"] < 1:
        fail("stats budget/cap unexpected: %s" % st)
    print("P2b stats OK (%s)" % json.dumps(st, sort_keys=True))

    # P3 多变量单趟：total/cfg/name 三个目标一次引擎执行全部产出
    # （复用 P2 的缓存 AST 时走 ast-cache-hit，同样只跑一趟 matcher）
    def passes():
        return sum(1 for l in c.stderr_lines
                   if "parse+match" in l or "ast-cache-hit" in l)
    before = passes()
    d3 = c.tool_json(c.call_tool(
        "inject", {"file": src, "compile_commands": cc,
                   "vars": ["total", "cfg", "name"]}))
    e3 = edits_of(d3)
    # cfg（无 operator<<、有 public 成员）走成员级展开，会多一条 <sstream> include
    # edit——只数观测 edit。
    obs3 = [e for e in e3 if "[obs] " in e["text"]]
    if len(obs3) != 3:
        fail("vars[] expected 3 observation edits, got %d: %s" % (len(obs3), e3))
    texts = " ".join(e["text"] for e in e3)
    for v in ("total", "cfg", "name"):
        if "[obs] %s=" % v not in texts:
            fail("vars[] edits missing target %s: %s" % (v, texts))
    c.wait_totals(3)
    after = passes()
    if after - before != 1:
        fail("vars[] should run one engine pass, got %d" % (after - before))
    print("P3 multi-vars single-pass OK")

    # P4 多位置单趟：total 声明 + cfg 声明两个不同变量的位置（按 token 定位，
    #    不写死行号）→ 各 1 条 edit
    p_total = "%d:%d" % locate(src, "total", "decl")
    p_cfg = "%d:%d" % locate(src, "cfg", "decl")
    d4 = c.tool_json(c.call_tool(
        "inject", {"file": src, "compile_commands": cc,
                   "positions": [p_total, p_cfg]}))
    e4 = edits_of(d4)
    # cfg 走成员级展开会多一条 <sstream> include edit——只数观测 edit。
    obs4 = [e for e in e4 if "[obs] " in e["text"]]
    if len(obs4) != 2:
        fail("positions[] expected 2 observation edits, got %d: %s" %
             (len(obs4), e4))
    t4 = " ".join(e["text"] for e in obs4)
    if "[obs] total=" not in t4 or "[obs] cfg=" not in t4:
        fail("positions[] edits missing targets: %s" % t4)
    print("P4 multi-positions OK")

    # P4b 多位置混合：一个位置命中变量、另一个位置未命中任何目标 → 未命中的
    #     位置走整行兜底（不能因为同批其他位置命中就静默丢失，N6）。
    p_ref_line = locate(src, "total", "ref")[0]
    d4b = c.tool_json(c.call_tool(
        "inject", {"file": src, "compile_commands": cc,
                   "positions": [p_total, "%d:1" % p_ref_line]}))
    e4b = edits_of(d4b)
    obs4b = [e for e in e4b if "[obs] " in e["text"]]
    if len(obs4b) != 2:
        fail("mixed positions[] expected 2 observation edits, got %d: %s" %
             (len(obs4b), e4b))
    t4b = " ".join(e["text"] for e in obs4b)
    if "[obs] total=" not in t4b or ("[obs] line %d" % p_ref_line) not in t4b:
        fail("mixed positions[] edits wrong: %s" % t4b)
    print("P4b mixed positions (hit + line fallback) OK")

    # P5 comment
    d5 = c.tool_json(c.call_tool("comment", {"file": src,
                                             "compile_commands": cc}))
    if not any(e["text"] == "// " for e in edits_of(d5)):
        fail("comment produced no '// ' edits: %s" % d5)
    print("P5 comment OK")

    # P6 write 闭环（临时副本，不动真实源码）。sample.cpp 的 total 声明行
    # 带行尾注释——插入点行尾收敛后注释留在原行，strip 字节级还原必须成立。
    tmp = tempfile.mkdtemp(prefix="logc_mcp_e2e_")
    try:
        copy = os.path.join(tmp, "mcp_sample.cpp")
        shutil.copyfile(src, copy)
        original = open(copy, "rb").read()
        cc_entries = json.load(open(cc, encoding="utf-8"))
        entry = next(e for e in cc_entries
                     if e["file"].replace("\\", "/").endswith("sample.cpp"))
        entry = dict(entry)
        entry["file"] = copy.replace("\\", "/")
        # command 里的源文件 token 必须整体换成副本路径（引擎按 basename
        # 保留 command 自带源 token，只换 basename 会指向不存在的文件）
        entry["command"] = entry["command"].replace(
            src, copy).replace(src.replace("\\", "/"), copy.replace("\\", "/"))
        cc_copy = os.path.join(tmp, "compile_commands.json")
        json.dump([entry], open(cc_copy, "w", encoding="utf-8"))

        w = c.tool_json(c.call_tool(
            "inject", {"file": copy, "compile_commands": cc_copy,
                       "var": "total", "write": True}))
        if not edits_of(w):
            fail("write inject produced no edits")
        if open(copy, "rb").read() == original:
            fail("write=true did not modify the file")
        # 幂等：文件已变（mtime/size 变化必须使 AST 缓存失效），重注入 0 新 edit
        w2 = c.tool_json(c.call_tool(
            "inject", {"file": copy, "compile_commands": cc_copy,
                       "var": "total", "write": True}))
        if edits_of(w2):
            fail("idempotency broken after write: %s" % w2)
        # strip 落盘 → 字节级还原
        s = c.tool_json(c.call_tool("strip", {"file": copy, "write": True}))
        if not edits_of(s):
            fail("strip produced no edits")
        if open(copy, "rb").read() != original:
            fail("strip did not restore original bytes")
        print("P6 write/idempotent/strip-restore OK")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    # P8 大文件（≥16KB，clang 走 mmap）+ 缓存 AST 的 write 回归：会话保活
    #     ASTUnit，mmap 会让 Windows 上截断重写失败（ERROR_USER_MAPPED_FILE），
    #     小样例（<16KB，不走 mmap）测不出来。UserFilesAreVolatile 修复后必须可写。
    big = tempfile.mkdtemp(prefix="logc_mcp_big_")
    try:
        big_src = os.path.join(big, "big_sample.cpp")
        with open(big_src, "w", encoding="utf-8", newline="") as f:
            f.write(open(src, encoding="utf-8").read())
            f.write(("// " + "x" * 100 + "\n") * 200)  # 垫到 > 16KB
        if os.path.getsize(big_src) < 17 * 1024:
            fail("big sample too small to exercise mmap: %d" % os.path.getsize(big_src))
        big_orig = open(big_src, "rb").read()
        big_entry = dict(next(e for e in json.load(open(cc, encoding="utf-8"))
                              if e["file"].replace("\\", "/").endswith("sample.cpp")))
        big_entry["file"] = big_src.replace("\\", "/")
        big_entry["command"] = big_entry["command"].replace(
            src, big_src).replace(src.replace("\\", "/"), big_src.replace("\\", "/"))
        big_cc = os.path.join(big, "compile_commands.json")
        json.dump([big_entry], open(big_cc, "w", encoding="utf-8"))
        # 第一次冷解析（缓存 AST），第二次命中缓存并 write —— 缺陷路径
        c.tool_json(c.call_tool("inject", {"file": big_src,
                                           "compile_commands": big_cc,
                                           "var": "total"}))
        bw = c.tool_json(c.call_tool("inject", {"file": big_src,
                                                "compile_commands": big_cc,
                                                "var": "total", "write": True}))
        if not edits_of(bw):
            fail("big-file write inject produced no edits")
        if open(big_src, "rb").read() == big_orig:
            fail("big-file write=true did not modify the file (mmap truncate?)")
        c.tool_json(c.call_tool("strip", {"file": big_src,
                                          "compile_commands": big_cc,
                                          "write": True}))
        if open(big_src, "rb").read() != big_orig:
            fail("big-file strip did not restore original bytes")
        print("P8 big-file cached-AST write OK")
    finally:
        shutil.rmtree(big, ignore_errors=True)

    # P9 进度通知：params._meta.progressToken 给了 token 时，执行期间发
    #     notifications/progress（立即一条，之后每秒一条）；没给则一条都不发
    c.notifications.clear()
    c.tool_json(c.call_tool("inject", {"file": src, "compile_commands": cc,
                                       "var": "total"}))
    if any(n.get("method") == "notifications/progress"
           for n in c.notifications):
        fail("progress notification without progressToken")
    c.notifications.clear()
    c.tool_json(c.call_tool("inject", {"file": src, "compile_commands": cc,
                                       "var": "total"},
                            meta={"progressToken": "p9"}))
    prog = [n for n in c.notifications
            if n.get("method") == "notifications/progress"]
    if not prog:
        fail("no progress notification with progressToken")
    if any(n.get("params", {}).get("progressToken") != "p9" for n in prog):
        fail("progress token mismatch: %s" % prog)
    print("P9 progress notifications OK (%d)" % len(prog))

    # P10 P5 降级：会话路径下 compile_commands 不可读 / 解析失败同样不报错，
    #     返回模板日志 + warning（与 CLI 同一降级语义）。
    bad_db_resp = c.call_tool("inject", {
        "file": src,
        "compile_commands": os.path.join(tempfile.gettempdir(),
                                         "logc_mcp_missing_cc.json"),
        "var": "total"})
    if bad_db_resp.get("result", {}).get("isError"):
        fail("unreadable db must degrade in MCP, got isError: %s" % bad_db_resp)
    contents = bad_db_resp["result"]["content"]
    warns = [x["text"] for x in contents if x["text"].startswith("warning: ")]
    if not warns or "降级" not in warns[0]:
        fail("unreadable db degrade missing warning: %s" % contents)
    dt = json.loads(contents[0]["text"])
    if "[obs] total" not in json.dumps(dt) or "(ptr)" not in json.dumps(dt):
        fail("unreadable db degraded edits wrong: %s" % dt)
    bad = tempfile.mkdtemp(prefix="logc_mcp_parsefail_")
    try:
        bad_src = os.path.join(bad, "parse_fail.cpp")
        with open(bad_src, "w", encoding="utf-8", newline="") as f:
            f.write("#include <iostream>\n"
                    "int main() {\n"
                    "  int total = 42;\n"
                    "  this is not valid c++ ;;;\n"
                    "  return total;\n"
                    "}\n")
        bad_cc = os.path.join(bad, "compile_commands.json")
        json.dump([{"file": bad_src, "directory": bad,
                    "command": "clang++ -std=c++17 -fsyntax-only %s" % bad_src}],
                  open(bad_cc, "w", encoding="utf-8"))
        resp = c.call_tool("inject", {"file": bad_src,
                                      "compile_commands": bad_cc,
                                      "var": "total"})
        if resp.get("result", {}).get("isError"):
            fail("parse failure must degrade in MCP, got isError: %s" % resp)
        contents = resp["result"]["content"]
        warns = [x["text"] for x in contents if x["text"].startswith("warning: ")]
        if not warns or "降级" not in warns[0]:
            fail("parse failure degrade missing warning: %s" % contents)
        dt = json.loads(contents[0]["text"])
        if "[obs] total" not in json.dumps(dt) or "(ptr)" not in json.dumps(dt):
            fail("parse failure degraded edits wrong: %s" % dt)
    finally:
        shutil.rmtree(bad, ignore_errors=True)
    print("P10 degrade (unreadable db / parse failure) OK")

    # P7 错误协议
    r = c.call_tool("inject", {"compile_commands": cc})
    if r.get("error", {}).get("code") != -32602:
        fail("missing file should be -32602: %s" % r)
    # inject 缺目标（既无 var/vars 也无 position/positions）→ -32602
    r = c.call_tool("inject", {"file": src, "compile_commands": cc})
    if r.get("error", {}).get("code") != -32602:
        fail("inject without target should be -32602: %s" % r)
    r = c.call_tool("nope", {"file": src})
    if r.get("error", {}).get("code") != -32602:
        fail("unknown tool should be -32602: %s" % r)
    r = c.request("no/such/method")
    if r.get("error", {}).get("code") != -32601:
        fail("unknown method should be -32601: %s" % r)
    c.send("{not json\n")
    line = c.proc.stdout.readline()
    r = json.loads(line)
    if r.get("error", {}).get("code") != -32700:
        fail("malformed JSON should be -32700: %s" % r)
    print("P7 error protocol OK")

    rc = c.close()
    if rc != 0:
        fail("server exit code %d on stdin EOF" % rc)
    print("E2E MCP (protocol/ast-cache/multi-target/write-strip) OK")


if __name__ == "__main__":
    main()