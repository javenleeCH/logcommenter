#!/usr/bin/env python3
"""性能门禁：合成大 compile_commands → logcommenter_bench → 断言耗时/内存。

验证产品核心主张（规划 §2.2/§3.2）：
  - 流式扫描：峰值 RSS 与文件大小解耦（数百 MB db 不得整载进内存）；
  - 缓存往返：save/load 秒级；
  - 单条定位：readEntry 平均毫秒级（O(log n)，不得线性归一扫描）。
阈值给 CI runner 波动留了宽裕余量；本地跑同样可用。

用法: bench_big_cc.py <logcommenter_bench> [target_mb=300]
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gen_big_cc


def main():
    exe = os.path.abspath(sys.argv[1])
    mb = int(sys.argv[2]) if len(sys.argv) > 2 else 300
    tmp = tempfile.mkdtemp(prefix="logc_bench_")
    db = os.path.join(tmp, "compile_commands.json")
    try:
        n = gen_big_cc.generate(db, mb)
        size_mb = os.path.getsize(db) / (1024 * 1024)
        r = subprocess.run([exe, db, str(n), "1000"],
                           capture_output=True, text=True)
        if r.returncode != 0:
            sys.exit("bench failed:\n%s\n%s" % (r.stdout, r.stderr))
        d = json.loads(r.stdout)
        print("db=%.0fMB entries=%d %s" % (size_mb, n, json.dumps(d)))
        checks = [
            ("build_ms", 60000),      # 冷扫数百 MB：流式状态机上限
            ("save_ms", 15000),
            ("load_ms", 15000),
            ("lookup_avg_ms", 5.0),   # 单条定位必须毫秒级
            ("peak_rss_mb", 512),     # 流式证明：不得与 db 同量级
        ]
        bad = [(k, d[k], lim) for k, lim in checks if d.get(k, 1e18) > lim]
        if bad:
            sys.exit("PERF GATE FAILED: %s" % bad)
        print("PERF GATE OK")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()