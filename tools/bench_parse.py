#!/usr/bin/env python3
"""重 TU 解析耗时基准（规划 N8：重模板 TU 冷解析 2.9s 未达 1–2s NFR）。

生成可复现的合成重模板工程（N 个模板头 + 一个使用它们的 TU），用真实
logcommenter 二进制测量：
  - cold_ms         首次解析（无 PCH，后台同时开始构建 PCH）
  - pch_warm_ms     等后台 PCH 构建完成后第二次运行（命中 PCH）
  - mcp_parse_ms    MCP 会话首次 inject（PCH 暖解析，或裸解析若未命中）
  - mcp_cache_hit_ms 同一 MCP 会话第二次 inject（AST 缓存命中，只重跑 matcher）

用法: python3 tools/bench_parse.py <logcommenter> [headers=80] [per_header=12]
可选环境变量 LOGC_CLANGXX 指定驱动用 clang++（默认仓库 .toolchain/bin 或 PATH）。
输出一行 JSON（同时适合人读）。
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time


def find_clangxx():
    cc = os.environ.get("LOGC_CLANGXX")
    if cc:
        return cc
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    for n in ("clang++.exe", "clang++"):
        cand = os.path.join(root, ".toolchain", "bin", n)
        if os.path.exists(cand):
            return cand
    for n in ("clang++", "clang++.exe"):
        cand = shutil.which(n)
        if cand:
            return cand
    sys.exit("bench_parse: clang++ not found (set LOGC_CLANGXX)")


def generate(root, headers, per_header):
    for i in range(headers):
        lines = ["#pragma once", "#include <vector>", "#include <string>", ""]
        for j in range(per_header):
            lines += [
                "template <typename T> struct T_%d_%d {" % (i, j),
                "  T v;",
                "  T add(T x) const { return v + x; }",
                "  T mix(T x) const { return add(x) * 2 - v; }",
                "};",
            ]
        with open(os.path.join(root, "h_%03d.hpp" % i), "w", encoding="utf-8") as f:
            f.write("\n".join(lines) + "\n")
    src = os.path.join(root, "heavy_tu.cpp")
    lines = ["#include <iostream>"]
    for i in range(headers):
        lines.append('#include "h_%03d.hpp"' % i)
    lines += ["int main() {", "  int total = 0;"]
    for i in range(headers):
        for j in range(0, per_header, 3):
            lines.append("  T_%d_%d<int> a_%d_%d{1};" % (i, j, i, j))
            lines.append("  total += a_%d_%d.mix(%d);" % (i, j, j + 1))
    lines += ["  return total;", "}", ""]
    with open(src, "w", encoding="utf-8", newline="") as f:
        f.write("\n".join(lines))
    cc = os.path.join(root, "compile_commands.json")
    # 必须带 -I<root>：PCH 的 preamble.hpp 落在 <db>.logc-pch/<hash>/ 下，
    # 引号 include 相对 preamble.hpp 解析，没有 -I 会找不到合成头（真实工程
    # 的 compile_commands 总带 -I 搜索路径）。
    json.dump([{"file": src, "directory": root,
                "command": '"%s" -std=c++17 -fsyntax-only -I"%s" "%s"' %
                           (find_clangxx(), root, src)}],
              open(cc, "w", encoding="utf-8"))
    return src, cc


def total_ms(stderr):
    for line in stderr.splitlines():
        if line.startswith("[timing]") and "TOTAL" in line:
            try:
                return float(line.split()[-2])
            except (ValueError, IndexError):
                pass
    return None


def run_cli(exe, src, cc, extra_env=None):
    env = dict(os.environ, LOGC_TIMING="1", LOGC_DISABLE_PCH="0")
    if extra_env:
        env.update(extra_env)
    env.pop("LOGC_DISABLE_PCH", None)  # "0" 仍是存在；直接移除才启用 PCH
    t0 = time.perf_counter()
    r = subprocess.run([exe, "--inject", "--file", src, "--var", "total",
                        "--compile-commands", cc],
                       capture_output=True, text=True, encoding="utf-8", env=env)
    ms = (time.perf_counter() - t0) * 1000.0
    if r.returncode != 0:
        sys.exit("bench_parse: CLI run failed:\n%s\n%s" % (r.stdout, r.stderr))
    return ms, total_ms(r.stderr), r.stderr


def wait_pch(cc, timeout=300):
    root = cc + ".logc-pch"
    t0 = time.time()
    while time.time() - t0 < timeout:
        if os.path.isdir(root):
            for d in os.listdir(root):
                pch = os.path.join(root, d, "preamble.hpp.pch")
                err = os.path.join(root, d, "error")
                if os.path.exists(pch) and os.path.getsize(pch) > 1024:
                    return True, time.time() - t0
                if os.path.exists(err):
                    return False, time.time() - t0
        time.sleep(0.2)
    return False, time.time() - t0


def mcp_times(exe, src, cc):
    # 极简 MCP 客户端：initialize → tools/call inject ×2，第二次应命中 AST 缓存
    p = subprocess.Popen([exe, "--mcp"], stdin=subprocess.PIPE,
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                         text=True, encoding="utf-8",
                         env=dict(os.environ, LOGC_TIMING="1"))
    def send(o):
        p.stdin.write(json.dumps(o) + "\n")
        p.stdin.flush()
    send({"jsonrpc": "2.0", "id": 1, "method": "initialize",
          "params": {"protocolVersion": "2024-11-05", "capabilities": {},
                     "clientInfo": {"name": "bench_parse", "version": "0"}}})
    p.stdout.readline()
    send({"jsonrpc": "2.0", "method": "notifications/initialized"})
    call = {"name": "inject", "arguments": {"file": src, "compile_commands": cc,
                                            "var": "total"}}
    send({"jsonrpc": "2.0", "id": 2, "method": "tools/call", "params": call})
    t0 = time.perf_counter()
    p.stdout.readline()
    first = (time.perf_counter() - t0) * 1000.0
    send({"jsonrpc": "2.0", "id": 3, "method": "tools/call", "params": call})
    t0 = time.perf_counter()
    p.stdout.readline()
    second = (time.perf_counter() - t0) * 1000.0
    p.stdin.close()
    p.wait(timeout=60)
    return first, second


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    exe = os.path.abspath(sys.argv[1])
    headers = int(sys.argv[2]) if len(sys.argv) > 2 else 80
    per_header = int(sys.argv[3]) if len(sys.argv) > 3 else 12
    tmp = tempfile.mkdtemp(prefix="logc_parse_bench_")
    try:
        src, cc = generate(tmp, headers, per_header)
        cold_wall, cold_timing, _ = run_cli(exe, src, cc)
        pch_ok, pch_wait = wait_pch(cc)
        if not pch_ok:
            sys.exit("bench_parse: PCH background build failed (waited %.1fs)" %
                     pch_wait)
        warm_wall, warm_timing, _ = run_cli(exe, src, cc)
        mcp_first, mcp_second = mcp_times(exe, src, cc)
        # 公开 --prewarm 路径：移除 PCH 后同步预热，再跑实际注入（应命中 PCH）
        shutil.rmtree(cc + ".logc-pch", ignore_errors=True)
        t0 = time.perf_counter()
        rp = subprocess.run([exe, "--prewarm", "--file", src,
                             "--compile-commands", cc],
                            capture_output=True, text=True, encoding="utf-8")
        prewarm_ms = (time.perf_counter() - t0) * 1000.0
        if rp.returncode != 0:
            sys.exit("bench_parse: --prewarm failed:\n%s\n%s" %
                     (rp.stdout, rp.stderr))
        after_wall, after_timing, _ = run_cli(exe, src, cc)
        out = {
            "headers": headers, "per_header": per_header,
            "cold_ms": round(cold_timing if cold_timing is not None else cold_wall, 1),
            "pch_warm_ms": round(warm_timing if warm_timing is not None else warm_wall, 1),
            "pch_build_wait_s": round(pch_wait, 1),
            "mcp_parse_ms": round(mcp_first, 1),
            "mcp_cache_hit_ms": round(mcp_second, 1),
            "prewarm_ms": round(prewarm_ms, 1),
            "after_prewarm_inject_ms": round(
                after_timing if after_timing is not None else after_wall, 1),
        }
        print(json.dumps(out))
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
