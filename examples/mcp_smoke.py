#!/usr/bin/env python3
"""最小 MCP stdio 客户端示例（仅 Python 标准库）：握手 → stats → inject ×2 → stats。

用法: python3 examples/mcp_smoke.py <logcommenter> <source.cpp> <compile_commands.json>

第二次 inject 未修改文件，应命中会话 AST 缓存（只重跑 matcher），耗时显著低于首次。
输出为 JSON 摘要（stdout），错误退出非 0。协议细节见 docs/MCP_CLIENTS.md。
"""
import json
import os
import subprocess
import sys
import threading
import time


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    exe, src, cc = (os.path.abspath(x) for x in sys.argv[1:4])
    proc = subprocess.Popen(
        [exe, "--mcp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE, text=True, encoding="utf-8",
        env=dict(os.environ, LOGC_TIMING="1"))
    timing = []
    t = threading.Thread(target=lambda: [timing.append(l) for l in proc.stderr],
                         daemon=True)
    t.start()
    next_id = [0]

    def send(obj):
        proc.stdin.write(json.dumps(obj) + "\n")
        proc.stdin.flush()

    def request(method, params=None):
        next_id[0] += 1
        rid = next_id[0]
        msg = {"jsonrpc": "2.0", "id": rid, "method": method}
        if params is not None:
            msg["params"] = params
        send(msg)
        while True:
            line = proc.stdout.readline()
            if not line:
                sys.exit("mcp_smoke: server closed stdout (see stderr)")
            resp = json.loads(line)
            if resp.get("id") == rid:
                return resp

    def call(name, arguments):
        resp = request("tools/call", {"name": name, "arguments": arguments})
        if "error" in resp:
            sys.exit("mcp_smoke: rpc error: %s" % resp["error"])
        r = resp["result"]
        if r.get("isError"):
            sys.exit("mcp_smoke: tool error: %s" % r["content"])
        return r

    request("initialize", {"protocolVersion": "2024-11-05", "capabilities": {},
                           "clientInfo": {"name": "mcp_smoke", "version": "0"}})
    send({"jsonrpc": "2.0", "method": "notifications/initialized"})
    tools = [t["name"] for t in request("tools/list")["result"]["tools"]]
    stats_before = json.loads(call("stats", {})["content"][0]["text"])
    inj = {"file": src, "compile_commands": cc, "var": "total"}
    t0 = time.perf_counter()
    r1 = call("inject", inj)
    first_ms = (time.perf_counter() - t0) * 1000.0
    t0 = time.perf_counter()
    r2 = call("inject", inj)
    second_ms = (time.perf_counter() - t0) * 1000.0
    stats_after = json.loads(call("stats", {})["content"][0]["text"])
    proc.stdin.close()
    rc = proc.wait(timeout=30)
    t.join(timeout=5)
    print(json.dumps({
        "tools": tools,
        "first_inject_ms": round(first_ms, 1),
        "second_inject_ms": round(second_ms, 1),
        "same_output": r1["content"][0]["text"] == r2["content"][0]["text"],
        "stats_before": stats_before,
        "stats_after": stats_after,
        "server_exit": rc,
        "timing_lines": [l for l in timing if "ast-cache-hit" in l
                         or "parse+match" in l],
    }, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
