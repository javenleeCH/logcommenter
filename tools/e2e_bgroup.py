#!/usr/bin/env python3
"""B 组系统测试（E2E）：operator<< 实查 / --friend 注入 / 跨文件协议 / 幂等 / 地址兜底。

覆盖场景（与 tests/e2e/friend_widget.h + friend_sample.cpp 一一对应）：
  A. --inject --var w   → operator<< 实查：单对象输出，观测 [obs] w= 流式（无 (ptr)）
  B. --inject --var g --friend → 跨文件数组：2 组（cpp 观测 + 头文件 friend 注入），
     观测 [obs] g= 流式；friend 文本含 "friend" 与 "operator<<"
  C. apply 后副本必须能再次编译（clang++ -fsyntax-only）
  D. 幂等：对已注入副本再跑 --var g --friend → 无任何新 edit
  E. --inject --var g（无 --friend）→ 不注入 friend，public 成员级展开
  G. 头文件噪声韧性（noise_sample.cpp + noise_helper.h）：--var 命中函数指针
     typedef 原型形参（无 FunctionDecl 父）曾崩溃；头文件同名局部与主文件
     行号撞号曾输出错位 edit——须只产出主文件目标变量 1 条 edit
  H. PCH 缓存（noise_sample.cpp）：同步构建（--logc-internal-pch）后，命中
     缓存的运行必须与裸解析产出完全一致的 JSON（等价性回归）
  J. 容器观测（container_sample.cpp）：vector/map/嵌套生成内容打印 IIFE +
     <sstream> include edit；apply 后副本可编译；重复注入幂等
  K. --marker 自定义标记：MYTAG 命中、默认 pengtest 不命中
  L. --comment 目录批量：AST + 文本降级混合、跨文件数组、--write、幂等
  M. --strip 闭环：注入→strip 字节级还原、无需 compile_commands、幂等、
     目录形态跨文件数组且干净文件不受影响
  N. --template 自定义模板：cerr 渲染、apply 后可编译、同模板幂等、strip 可移除
  O. 主文件无 <iostream>：自动补 include（[obs-auto] 标记）、apply 后可编译、
     幂等、strip 连自动 include 一起字节级还原
  P. 表达式级观测（expr_sample.cpp，position 模式）：成员访问 / 下标 / 解引用；
     纯左值约束（拒绝自增等不纯表达式）、最内层优先、变量 token 走变量路径；
     apply 后可编译、幂等、strip 字节级还原
  Q. 成员级展开（member_sample.cpp）：无 operator<< 的 struct 逐个打印 public
     成员（不改头文件）；无 public 成员的 class 仍走地址兜底；可编译/幂等/strip
  R. --friend 健壮性与撤销闭环（ns_friend_sample.cpp + local_friend_sample.cpp）：
     命名空间类（friend 定义包回命名空间 + 限定类型名）、头文件缺 <ostream> 自动
     补 include、局部类跳过 friend 回退成员展开；apply 可编译、幂等、strip 字节级还原

"""
import glob
import json
import os
import shutil
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from e2e_locate import find_text  # noqa: E402


def fail(msg):
    sys.exit("FAIL: " + msg)


def find_clangxx():
    """clang++ 解析：LOGC_CLANGXX > 仓库 .toolchain/bin > PATH。
    Windows 上仓库工具链优先于 PATH：runner 的 PATH 预装 LLVM（版本随镜像变，
    曾为 20），低于已装 MSVC STL 的最低 Clang 要求时 yvals_core.h 直接
    STL1000（expected Clang 22 or newer）编译失败；用与引擎同版本的工具链才稳。
    其余平台保持 PATH 优先（Linux CI 用系统 clang++）。"""
    cc = os.environ.get("LOGC_CLANGXX")
    if cc:
        return cc
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    cands = [os.path.join(root, ".toolchain", "bin", n)
             for n in ("clang++.exe", "clang++")]
    if os.name == "nt":
        for cand in cands:
            if os.path.exists(cand):
                return cand
    cc = shutil.which("clang++")
    if cc:
        return cc
    for cand in cands:
        if os.path.exists(cand):
            return cand
    return None


def run(exe, args):
    r = subprocess.run([exe] + args, capture_output=True, text=True, encoding="utf-8",
                       env=dict(os.environ, LOGC_DISABLE_PCH="1"))
    if r.returncode != 0:
        fail("%s\n%s" % (args, r.stderr))
    return json.loads(r.stdout)


def run_quiet(exe, args, **kw):
    """PCH 相关场景用：不注入 LOGC_DISABLE_PCH，且剥掉 LOGCOMMENTER_DEBUG——
    CI 的 E2E step export 了 LOGCOMMENTER_DEBUG=1，若不剥掉，engine 会向
    stderr 打 [logc] 资源探测信息，与"暖跑 stderr 必须干净"的断言冲突；
    同时 -v 会改 clang 行为。留 LOGC_DISABLE_PCH 未设（默认启用）。"""
    env = {k: v for k, v in os.environ.items()
           if k not in ("LOGCOMMENTER_DEBUG", "LOGC_DISABLE_PCH")}
    return subprocess.run([exe] + args, capture_output=True, text=True,
                          encoding="utf-8", env=env, **kw)


def apply_edits(path, edits):
    """按 (line,col) 从后往前应用 TextEdit（同文件多 edit 时行号不偏移）。
    newline="" 读写、插入文本按目标行行尾换行：与引擎 --write / 调用方 applyEdit
    的 CRLF 保持语义一致。默认文本模式会把 CRLF 归一成 LF，Windows runner 的
    checkout（core.autocrlf）把跟踪的 fixture 检出成 CRLF 时，O 场景的字节级
    还原比对必失败（strip 还原出 LF，与 CRLF 原件不等）。"""
    with open(path, encoding="utf-8", newline="") as f:
        lines = f.read().splitlines(keepends=True)
    ordered = sorted(edits, key=lambda e: (-e["range"]["start"]["line"],
                                           -e["range"]["start"]["col"]))
    for e in ordered:
        ln, col = e["range"]["start"]["line"], e["range"]["start"]["col"]
        line = lines[ln - 1]
        eol = "\r\n" if line.endswith("\r\n") else "\n"
        text = e["text"].replace("\r\n", "\n").replace("\n", eol)
        lines[ln - 1] = line[:col - 1] + text + line[col - 1:]
    return "".join(lines)


def clean(*paths):
    for p in paths:
        if os.path.exists(p):
            os.remove(p)
        if os.path.exists(p + ".logc-idx"):
            os.remove(p + ".logc-idx")
        if os.path.exists(p + ".logc-pch"):
            shutil.rmtree(p + ".logc-pch", ignore_errors=True)


def main():
    exe = os.path.abspath(sys.argv[1])
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    e2e_dir = os.path.join(root, "tests", "e2e")
    src = os.path.join(e2e_dir, "friend_sample.cpp")
    hdr = os.path.join(e2e_dir, "friend_widget.h")

    # 0) 自造单条 compile_commands（绝对路径，目录为 e2e 目录）
    cc_path = os.path.join(e2e_dir, "cc_bgroup.json")
    command = "clang++ -std=c++17 -fsyntax-only -I%s %s" % (e2e_dir, src)
    with open(cc_path, "w", encoding="utf-8") as f:
        json.dump([{"file": src, "directory": e2e_dir, "command": command}], f)

    # A) operator<< 实查：Widget 有重载 → 流式，不落 (ptr)
    d = run(exe, ["--inject", "--file", src, "--var", "w",
                  "--compile-commands", cc_path])
    if isinstance(d, list):
        fail("var w (streamable) should stay single-file output: %s" % d)
    t = json.dumps(d)
    if "[obs] w=" not in t or "(ptr)" in t:
        fail("operator<< lookup failed for w: %s" % t)

    # B) --friend：Gadget 无重载 → 跨文件数组（cpp 观测 + 头文件 friend）
    d = run(exe, ["--inject", "--file", src, "--var", "g", "--friend",
                  "--compile-commands", cc_path])
    if not isinstance(d, list):
        fail("friend inject should emit multi-file array: %s" % json.dumps(d))
    if len(d) != 2:
        fail("expected 2 file groups (cpp obs + h friend): %s" % json.dumps(d))
    obs_edits = None
    fr_edits = None
    for g in d:
        f = g["file"].replace("\\", "/")
        if f.endswith("friend_sample.cpp"):
            obs_edits = g["edits"]
        elif f.endswith("friend_widget.h"):
            fr_edits = g["edits"]
    if obs_edits is None or fr_edits is None:
        fail("missing cpp/header group: %s" % json.dumps(d))
    ot = json.dumps(obs_edits)
    ft = json.dumps(fr_edits)
    if "[obs] g=" not in ot or "(ptr)" in ot:
        fail("friend obs not streamable: %s" % ot)
    if "operator<<" not in ft or "friend" not in ft:
        fail("friend text missing: %s" % ft)
    # 拍板方案：头文件只放 friend **声明**（无函数体、非 inline）；函数定义
    # 非 inline、放主文件 .cpp，且函数体读取并打印私有成员值（_v.level）。
    ftxt = " ".join(e["text"] for e in fr_edits)
    if "friend std::ostream& operator<<(std::ostream& _os, const Gadget& _v);" not in ftxt:
        fail("friend decl shape wrong (expect declaration ending ';'): %s" % ftxt)
    if "{" in ftxt or "inline" in ftxt:
        fail("friend decl must not be an inline definition: %s" % ftxt)
    otxt = " ".join(e["text"] for e in obs_edits)
    if "_v.level" not in otxt or "inline" in otxt:
        fail("friend definition should be non-inline and read private member: %s" % otxt)

    # C) apply（头文件副本换名 + cpp 副本改 include）→ 编译验证
    hdr_e2e = os.path.join(e2e_dir, "friend_widget_e2e.h")
    applied = os.path.join(e2e_dir, "e2e_applied_friend_sample.cpp")
    with open(hdr_e2e, "w", encoding="utf-8", newline="") as f:
        f.write(apply_edits(hdr, fr_edits))
    content = apply_edits(src, obs_edits)
    content = content.replace('"friend_widget.h"', '"friend_widget_e2e.h"')
    with open(applied, "w", encoding="utf-8", newline="") as f:
        f.write(content)
    cc = find_clangxx()
    if not cc:
        fail("clang++ not found (LOGC_CLANGXX / .toolchain/bin / PATH); "
             "cannot verify applied copy compiles")
    r = subprocess.run([cc, "-std=c++17", "-fsyntax-only", "-I", e2e_dir,
                        applied], capture_output=True, text=True, encoding="utf-8")
    if r.returncode != 0:
        fail("applied copy does not compile:\n%s\n%s" % (r.stdout, r.stderr))

    # D) 幂等：对副本再跑 --var g --friend → 无新 edit（marker + 已有 friend）
    applied_cc = os.path.join(e2e_dir, "cc_applied.json")
    with open(applied_cc, "w", encoding="utf-8") as f:
        json.dump([{"file": applied, "directory": e2e_dir,
                    "command": "clang++ -std=c++17 -fsyntax-only -I%s %s" %
                    (e2e_dir, applied)}], f)
    d2 = run(exe, ["--inject", "--file", applied, "--var", "g", "--friend",
                   "--compile-commands", applied_cc])
    n = len(d2) if isinstance(d2, list) else len(d2["edits"])
    if n != 0:
        fail("friend/idempotency broken: %s" % json.dumps(d2))

    # E) 无 --friend → 不注入 friend，public 成员级展开（Gadget 只有 public 的
    #    level）；地址兜底由 Q 组的无 public 成员 class 覆盖
    d = run(exe, ["--inject", "--file", src, "--var", "g",
                  "--compile-commands", cc_path])
    t = json.dumps(d)
    et = json.dumps(d.get("edits", [])) if isinstance(d, dict) else t
    if isinstance(d, list) or "friend" in et or "_mo.level" not in et:
        fail("expected member expansion without --friend: %s" % t)

    # F) 模板类 + --friend → 跳过 friend 注入（单文件），public 成员级展开
    d = run(exe, ["--inject", "--file", src, "--var", "bx", "--friend",
                  "--compile-commands", cc_path])
    t = json.dumps(d)
    et = json.dumps(d.get("edits", [])) if isinstance(d, dict) else t
    if isinstance(d, list):
        fail("template class must skip friend (single-file): %s" % t)
    if "friend" in et or "_mo.v" not in et:
        fail("template class should expand public members: %s" % t)

    # G) 头文件噪声韧性：--var 命中 typedef 原型形参（曾崩溃）+ 头文件同名
    #    局部行号撞号（曾误过位置过滤输出错位行号）时，必须只产出主文件
    #    目标变量自身的 1 条 edit，退出码 0。
    noise_src = os.path.join(e2e_dir, "noise_sample.cpp")
    cc_noise = os.path.join(e2e_dir, "cc_noise.json")
    with open(cc_noise, "w", encoding="utf-8") as f:
        json.dump([{"file": noise_src, "directory": e2e_dir,
                    "command": "clang++ -std=c++17 -fsyntax-only -I%s %s" %
                    (e2e_dir, noise_src)}], f)
    d_var = run(exe, ["--inject", "--file", noise_src, "--var", "imageCount",
                      "--compile-commands", cc_noise])
    if isinstance(d_var, list) or len(d_var["edits"]) != 1:
        fail("noise: --var should yield exactly 1 edit: %s" % json.dumps(d_var))
    # 位置按 token 定位（不写死行号）：主文件 main 内的 imageCount 声明 token
    decl_line, decl_col = find_text(noise_src, "uint32_t imageCount = 42", 1,
                                    len("uint32_t "))
    if d_var["edits"][0]["range"]["start"]["line"] != decl_line:
        fail("noise: edit should be at main-file decl line %d: %s" %
             (decl_line, json.dumps(d_var)))
    # position 落在主文件 imageCount 声明 token；头文件同名局部行号撞号不得混入。
    pos_str = "%d:%d" % (decl_line, decl_col)
    d_pos = run(exe, ["--inject", "--file", noise_src, "--position", pos_str,
                      "--compile-commands", cc_noise])
    if isinstance(d_pos, list) or len(d_pos["edits"]) != 1:
        fail("noise: --position should yield exactly 1 edit: %s" %
             json.dumps(d_pos))
    # 调用方可能同时传 --var + --position：位置必须优先于名字（否则同名声明会被
    # 全文件注入；头文件里的 imageCount 行号与主文件撞号）。
    d_pos_var = run(exe, ["--inject", "--file", noise_src, "--var",
                          "imageCount", "--position", pos_str,
                          "--compile-commands", cc_noise])
    if isinstance(d_pos_var, list) or len(d_pos_var["edits"]) != 1:
        fail("position must win over --var: %s" % json.dumps(d_pos_var))

    # 整行选区（--var 是整行文本 / 非标识符时匹配为空）：走整行兜底而非报错。
    gadget_line, _ = find_text(src, "Gadget g;", 1)
    d_line = run(exe, ["--inject", "--file", src, "--var", "  Gadget g;",
                       "--position", "%d:1" % gadget_line,
                       "--compile-commands", cc_path])
    if isinstance(d_line, list) or ("[obs] line %d" % gadget_line) not in json.dumps(d_line):
        fail("whole-line selection should fall back to line marker on line %d: %s" %
             (gadget_line, json.dumps(d_line)))

    # H) PCH 缓存：同步构建（--logc-internal-pch）→ 命中缓存的运行必须与
    #    裸解析产出完全一致的 JSON（等价性），且缓存目录只留当前哈希。
    r = subprocess.run([exe, "--logc-internal-pch", "--file", noise_src,
                        "--compile-commands", cc_noise],
                       capture_output=True, text=True, encoding="utf-8")
    if r.returncode != 0:
        fail("pch build failed: %s" % r.stderr)
    pch_root = cc_noise + ".logc-pch"
    pchs = [p for p in glob.glob(os.path.join(pch_root, "*", "preamble.hpp.pch"))
            if os.path.getsize(p) > 1024]
    if not pchs:
        fail("pch: cache not built: %s" % os.listdir(pch_root) if
             os.path.isdir(pch_root) else "no pch dir")
    rw = run_quiet(exe, ["--inject", "--file", noise_src, "--var",
                         "imageCount", "--compile-commands", cc_noise])
    if rw.returncode != 0:
        fail("pch warm run failed: %s" % rw.stderr)
    d_warm = json.loads(rw.stdout)
    if rw.stderr.strip():
        fail("pch warm run must be silent, got: %s" % rw.stderr)
    if json.dumps(d_warm) != json.dumps(d_var):
        fail("pch: warm output differs from bare parse: %s vs %s" %
             (json.dumps(d_warm), json.dumps(d_var)))
    # H2) 相对 --compile-commands：缓存命中路径不得因 cwd 相对而失配。
    #     曾把相对 -include-pch 按 fdebug-compilation-dir 二次拼接成
    #     <db_dir>/build/…，PCH 永远命中不了（加速失效但功能不坏）。
    #     暖跑 stderr 必须干净，且输出与裸解析完全一致。
    rel_cc = os.path.relpath(cc_noise, os.getcwd())
    hashes_before = set(os.listdir(pch_root)) if os.path.isdir(pch_root) else set()
    r2 = run_quiet(exe, ["--inject", "--file", noise_src, "--var",
                         "imageCount", "--compile-commands", rel_cc])
    if r2.returncode != 0:
        fail("rel-path warm run failed: %s" % r2.stderr)
    if r2.stderr.strip():
        fail("rel-path warm run must be silent, got: %s" % r2.stderr)
    if json.dumps(json.loads(r2.stdout)) != json.dumps(d_var):
        fail("rel-path warm output differs from bare parse")
    # 必须命中同一个缓存目录：相对拼写不得另立 root（哈希目录集合不变，
    # 也不得出现 miss 后台重建留下的 tmp 构建残留）。
    hashes_after = set(os.listdir(pch_root)) if os.path.isdir(pch_root) else set()
    if hashes_after != hashes_before:
        fail("rel-path run must reuse the same pch hash dir: %s -> %s" %
             (sorted(hashes_before), sorted(hashes_after)))
    for name in hashes_after:
        if ".tmp" in name:
            fail("rel-path run left a build-in-flight tmp: %s" % name)
    clean(cc_noise)

    # I) 编译参数缺失降级（规划 §6.1）：查不到条目不得报错退出；仍产出模板
    #    日志（无 AST，地址形式保证可编译）并在 stderr 给出提示。
    cc_missing = os.path.join(e2e_dir, "cc_missing.json")
    with open(cc_missing, "w", encoding="utf-8") as f:
        json.dump([{"file": hdr, "directory": e2e_dir,
                    "command": "clang++ -std=c++17 -fsyntax-only %s" % hdr}], f)
    r = subprocess.run([exe, "--inject", "--file", src, "--var", "g",
                        "--compile-commands", cc_missing],
                       capture_output=True, text=True, encoding="utf-8",
                       env=dict(os.environ, LOGC_DISABLE_PCH="1"))
    if r.returncode != 0:
        fail("missing compile entry must degrade, not fail: %s" % r.stderr)
    if "降级" not in r.stderr:
        fail("missing compile entry must warn: %s" % r.stderr)
    dt = json.dumps(json.loads(r.stdout))
    if "[obs] g" not in dt or "(ptr)" not in dt:
        fail("degraded template log missing: %s" % dt)
    clean(cc_missing)

    # I2) P5：compile_commands 不可读 / 不存在同样不中断（不再退出 1）——
    #     降级为地址形式的模板日志并在 stderr 提示。
    missing_db = os.path.join(e2e_dir, "no_such_compile_commands.json")
    r = subprocess.run([exe, "--inject", "--file", src, "--var", "g",
                        "--compile-commands", missing_db],
                       capture_output=True, text=True, encoding="utf-8",
                       env=dict(os.environ, LOGC_DISABLE_PCH="1"))
    if r.returncode != 0:
        fail("unreadable compile_commands must degrade, not fail: %s" % r.stderr)
    if "降级" not in r.stderr:
        fail("unreadable compile_commands must warn: %s" % r.stderr)
    dt = json.dumps(json.loads(r.stdout))
    if "[obs] g" not in dt or "(ptr)" not in dt:
        fail("unreadable db degraded template log missing: %s" % dt)
    clean(missing_db)

    # I3) P5：条目存在但解析失败（源码语法错误 / 过期参数）→ 不中断，降级模板
    #     日志；stderr 保留降级原因与提示。
    bad_src = os.path.join(e2e_dir, "parse_fail_sample.cpp")
    with open(bad_src, "w", encoding="utf-8", newline="") as f:
        f.write("#include <iostream>\n"
                "int main() {\n"
                "  int total = 42;\n"
                "  this is not valid c++ ;;;\n"
                "  return total;\n"
                "}\n")
    cc_bad = os.path.join(e2e_dir, "cc_parse_fail.json")
    with open(cc_bad, "w", encoding="utf-8") as f:
        json.dump([{"file": bad_src, "directory": e2e_dir,
                    "command": "clang++ -std=c++17 -fsyntax-only %s" % bad_src}], f)
    r = subprocess.run([exe, "--inject", "--file", bad_src, "--var", "total",
                        "--compile-commands", cc_bad],
                       capture_output=True, text=True, encoding="utf-8",
                       env=dict(os.environ, LOGC_DISABLE_PCH="1"))
    if r.returncode != 0:
        fail("parse failure must degrade, not fail: %s" % r.stderr)
    if "降级" not in r.stderr:
        fail("parse failure must warn about degradation: %s" % r.stderr)
    try:
        dt = json.dumps(json.loads(r.stdout))
    except ValueError:
        fail("parse failure degrade did not emit JSON edits: %r" % r.stdout)
    if "[obs] total" not in dt or "(ptr)" not in dt:
        fail("parse failure degraded template log missing: %s" % dt)
    clean(bad_src, cc_bad)

    # J) 容器观测（AST 格式表）：vector/map/嵌套容器生成内容打印 IIFE，
    #    首次注入附带 <sstream> include edit；逐个注入到副本后必须能编译；
    #    全部注入过的副本再注入必须幂等（无新 edit，含 include）。
    csrc = os.path.join(e2e_dir, "container_sample.cpp")
    cc_cont = os.path.join(e2e_dir, "cc_container.json")
    with open(cc_cont, "w", encoding="utf-8") as f:
        json.dump([{"file": csrc, "directory": e2e_dir,
                    "command": "clang++ -std=c++17 -fsyntax-only -I%s %s" %
                    (e2e_dir, csrc)}], f)
    for var, needle in (("nums", "_e0"), ("ages", ".first"), ("grid", "_e1")):
        d = run(exe, ["--inject", "--file", csrc, "--var", var,
                      "--compile-commands", cc_cont])
        t = json.dumps(d)
        if "(ptr)" in t or needle not in t:
            fail("container %s should print contents: %s" % (var, t))
        if "#include <sstream>" not in t:
            fail("container %s missing sstream include edit: %s" % (var, t))
    applied_c = os.path.join(e2e_dir, "e2e_applied_container_sample.cpp")
    shutil.copyfile(csrc, applied_c)
    cc_cont_applied = os.path.join(e2e_dir, "cc_container_applied.json")
    with open(cc_cont_applied, "w", encoding="utf-8") as f:
        json.dump([{"file": applied_c, "directory": e2e_dir,
                    "command": "clang++ -std=c++17 -fsyntax-only -I%s %s" %
                    (e2e_dir, applied_c)}], f)
    for var in ("nums", "ages", "grid"):
        d = run(exe, ["--inject", "--file", applied_c, "--var", var,
                      "--compile-commands", cc_cont_applied])
        edits = d["edits"] if isinstance(d, dict) else \
            [e for g in d for e in g["edits"]]
        if not edits:
            fail("container %s inject on copy produced nothing" % var)
        # 先读改再写回：open(w) 会先截断文件，不能在 apply_edits 读取前打开
        content = apply_edits(applied_c, edits)
        with open(applied_c, "w", encoding="utf-8", newline="") as f:
            f.write(content)
    r = subprocess.run([cc, "-std=c++17", "-fsyntax-only", "-I", e2e_dir,
                        applied_c], capture_output=True, text=True, encoding="utf-8")
    if r.returncode != 0:
        fail("container applied copy does not compile:\n%s\n%s" %
             (r.stdout, r.stderr))
    for var in ("nums", "ages", "grid"):
        d = run(exe, ["--inject", "--file", applied_c, "--var", var,
                      "--compile-commands", cc_cont_applied])
        n = len(d["edits"]) if isinstance(d, dict) else \
            sum(len(g["edits"]) for g in d)
        if n != 0:
            fail("container idempotency broken for %s: %s" %
                 (var, json.dumps(d)))
    os.remove(applied_c)
    clean(cc_cont, cc_cont_applied)

    # K) --marker 自定义标记：MYTAG 日志被注释；默认 pengtest 匹配为空。
    msrc = os.path.join(e2e_dir, "marker_sample.cpp")
    with open(msrc, "w", encoding="utf-8") as f:
        f.write("#include <iostream>\n"
                "int main() {\n"
                "  std::cout << \"log: MYTAG running\" << std::endl;\n"
                "  return 0;\n"
                "}\n")
    cc_m = os.path.join(e2e_dir, "cc_marker.json")
    with open(cc_m, "w", encoding="utf-8") as f:
        json.dump([{"file": msrc, "directory": e2e_dir,
                    "command": "clang++ -std=c++17 -fsyntax-only %s" % msrc}], f)
    d = run(exe, ["--comment", "--file", msrc, "--marker", "MYTAG",
                  "--compile-commands", cc_m])
    if '"// "' not in json.dumps(d):
        fail("custom marker comment produced no edits: %s" % json.dumps(d))
    d = run(exe, ["--comment", "--file", msrc, "--compile-commands", cc_m])
    if d["edits"]:
        fail("default marker must not match MYTAG: %s" % json.dumps(d))
    os.remove(msrc)
    clean(cc_m)

    # L) --comment 目录批量：递归处理源/头文件；有条目走 AST、无条目走文本
    #    降级；输出跨文件数组；--write 落盘后重跑幂等（输出 []）。
    batch_dir = os.path.join(e2e_dir, "batch_tmp")
    os.makedirs(batch_dir, exist_ok=True)
    b1 = os.path.join(batch_dir, "a.cpp")
    b2 = os.path.join(batch_dir, "b.hpp")
    with open(b1, "w", encoding="utf-8") as f:
        f.write("#include <iostream>\n"
                "int f() { std::cout << \"x pengtest\" << std::endl; return 0; }\n")
    with open(b2, "w", encoding="utf-8") as f:
        f.write("// header\n"
                "inline void g() { std::cout << \"h pengtest\" << std::endl; }\n")
    cc_b = os.path.join(e2e_dir, "cc_batch.json")
    with open(cc_b, "w", encoding="utf-8") as f:
        json.dump([{"file": b1, "directory": batch_dir,
                    "command": "clang++ -std=c++17 -fsyntax-only %s" % b1}], f)
    d = run(exe, ["--comment", "--file", batch_dir,
                  "--compile-commands", cc_b])
    if not isinstance(d, list) or len(d) != 2:
        fail("batch comment should emit 2 file groups: %s" % json.dumps(d))
    names = {g["file"].replace("\\", "/").rsplit("/", 1)[-1] for g in d}
    if names != {"a.cpp", "b.hpp"}:
        fail("batch comment missing files: %s" % names)
    run(exe, ["--comment", "--file", batch_dir, "--write",
              "--compile-commands", cc_b])
    for p in (b1, b2):
        if "// " not in open(p, encoding="utf-8").read():
            fail("batch --write did not comment %s" % p)
    d = run(exe, ["--comment", "--file", batch_dir,
                  "--compile-commands", cc_b])
    if d != []:
        fail("batch comment not idempotent: %s" % json.dumps(d))
    shutil.rmtree(batch_dir, ignore_errors=True)
    clean(cc_b)

    # M) --strip 闭环：注入 → strip 后字节级还原原文件；无需 compile_commands；
    #    重复 strip 幂等；目录形态输出跨文件数组且干净文件不受影响。
    ssrc = os.path.join(e2e_dir, "strip_sample.cpp")
    # total 行带行尾注释：插入点必须行尾收敛（注释留在原行）；
    # pair/keep 同行声明：注入 pair 后观测行带走 keep 声明，strip 必须
    # 连接删除（代码拼回原行）——两者都服务于字节级还原
    orig_bytes = ("#include <iostream>\n"
                  "int main() {\n"
                  "  int total = 42;  // keep-me\n"
                  "  double rate = 0.5;\n"
                  "  int pair = 7; int keep = 8;\n"
                  "  return 0;\n"
                  "}\n").encode("utf-8")
    with open(ssrc, "wb") as f:
        f.write(orig_bytes)
    cc_s = os.path.join(e2e_dir, "cc_strip.json")
    with open(cc_s, "w", encoding="utf-8") as f:
        json.dump([{"file": ssrc, "directory": e2e_dir,
                    "command": "clang++ -std=c++17 -fsyntax-only %s" % ssrc}], f)
    sapplied = os.path.join(e2e_dir, "strip_applied.cpp")
    shutil.copyfile(ssrc, sapplied)
    cc_sa = os.path.join(e2e_dir, "cc_strip_applied.json")
    with open(cc_sa, "w", encoding="utf-8") as f:
        json.dump([{"file": sapplied, "directory": e2e_dir,
                    "command": "clang++ -std=c++17 -fsyntax-only %s" % sapplied}], f)
    for var in ("total", "rate", "pair"):
        run(exe, ["--inject", "--file", sapplied, "--var", var, "--write",
                  "--compile-commands", cc_sa])
    if b"[obs]" not in open(sapplied, "rb").read():
        fail("strip setup: inject --write produced no obs lines")
    d = run(exe, ["--strip", "--file", sapplied])  # 故意不带 compile-commands
    if not isinstance(d, dict) or not d["edits"]:
        fail("strip should emit deletion edits: %s" % json.dumps(d))
    for e in d["edits"]:
        if e["text"] != "" or e["range"]["end"] == e["range"]["start"]:
            fail("strip edit must be a whole-line deletion: %s" % e)
    run(exe, ["--strip", "--file", sapplied, "--write"])
    if open(sapplied, "rb").read() != orig_bytes:
        fail("strip did not restore original bytes")
    d = run(exe, ["--strip", "--file", sapplied])
    if d["edits"]:
        fail("strip not idempotent: %s" % json.dumps(d))
    # 还原后可再次注入（闭环）
    d = run(exe, ["--inject", "--file", sapplied, "--var", "total",
                  "--compile-commands", cc_sa])
    if not d["edits"]:
        fail("re-inject after strip produced nothing")
    # 目录形态：注入文件 + 干净文件；strip 目录输出跨文件数组，干净文件不动
    sdir = os.path.join(e2e_dir, "strip_tmp")
    os.makedirs(sdir, exist_ok=True)
    s1 = os.path.join(sdir, "a.cpp")
    s2 = os.path.join(sdir, "clean.cpp")
    shutil.copyfile(ssrc, s1)
    shutil.copyfile(ssrc, s2)
    cc_sd = os.path.join(e2e_dir, "cc_strip_dir.json")
    with open(cc_sd, "w", encoding="utf-8") as f:
        json.dump([{"file": s1, "directory": sdir,
                    "command": "clang++ -std=c++17 -fsyntax-only %s" % s1}], f)
    run(exe, ["--inject", "--file", s1, "--var", "total", "--write",
              "--compile-commands", cc_sd])
    d = run(exe, ["--strip", "--file", sdir])
    if not isinstance(d, list) or len(d) != 1:
        fail("dir strip should emit 1 file group (clean file untouched): %s"
             % json.dumps(d))
    run(exe, ["--strip", "--file", sdir, "--write"])
    if open(s1, "rb").read() != orig_bytes:
        fail("dir strip did not restore injected file")
    if open(s2, "rb").read() != orig_bytes:
        fail("dir strip touched clean file")
    shutil.rmtree(sdir, ignore_errors=True)
    os.remove(sapplied)
    os.remove(ssrc)
    clean(cc_s, cc_sa, cc_sd)

    # N) --template 自定义观测模板：cerr 形式渲染 {var}/{expr}；apply 后可编译；
    #    同模板重复注入幂等；strip 可按 "[obs] 约定移除还原。
    tmpl = 'std::cerr << "[obs] {var}=" << {expr} << std::endl;'
    nsrc = os.path.join(e2e_dir, "tmpl_sample.cpp")
    with open(nsrc, "wb") as f:
        f.write(orig_bytes)
    cc_n = os.path.join(e2e_dir, "cc_tmpl.json")
    with open(cc_n, "w", encoding="utf-8") as f:
        json.dump([{"file": nsrc, "directory": e2e_dir,
                    "command": "clang++ -std=c++17 -fsyntax-only %s" % nsrc}], f)
    d = run(exe, ["--inject", "--file", nsrc, "--var", "total",
                  "--template", tmpl, "--compile-commands", cc_n])
    t = json.dumps(d)
    if "std::cerr" not in t or "[obs] total=" not in t or "std::cout" in t:
        fail("template render wrong: %s" % t)
    napplied = os.path.join(e2e_dir, "tmpl_applied.cpp")
    shutil.copyfile(nsrc, napplied)
    cc_na = os.path.join(e2e_dir, "cc_tmpl_applied.json")
    with open(cc_na, "w", encoding="utf-8") as f:
        json.dump([{"file": napplied, "directory": e2e_dir,
                    "command": "clang++ -std=c++17 -fsyntax-only %s" %
                    napplied}], f)
    run(exe, ["--inject", "--file", napplied, "--var", "total",
              "--template", tmpl, "--write", "--compile-commands", cc_na])
    r = subprocess.run([cc, "-std=c++17", "-fsyntax-only", napplied],
                       capture_output=True, text=True, encoding="utf-8")
    if r.returncode != 0:
        fail("template applied copy does not compile:\n%s" % r.stderr)
    d = run(exe, ["--inject", "--file", napplied, "--var", "total",
                  "--template", tmpl, "--compile-commands", cc_na])
    if d["edits"]:
        fail("template inject not idempotent: %s" % json.dumps(d))
    run(exe, ["--strip", "--file", napplied, "--write"])
    if open(napplied, "rb").read() != orig_bytes:
        fail("strip did not remove template obs lines")
    os.remove(nsrc)
    os.remove(napplied)
    clean(cc_n, cc_na)

    # O) 主文件无 <iostream>（skia 真实工程坑）：注入必须自动补
    #    #include <iostream> // [obs-auto]；apply 后可编译；幂等；
    #    strip 连自动 include 一起移除，字节级还原。
    osrc = os.path.join(e2e_dir, "noiostream_sample.cpp")
    cc_o = os.path.join(e2e_dir, "cc_noiostream.json")
    with open(cc_o, "w", encoding="utf-8") as f:
        json.dump([{"file": osrc, "directory": e2e_dir,
                    "command": "clang++ -std=c++17 -fsyntax-only %s" % osrc}], f)
    d = run(exe, ["--inject", "--file", osrc, "--var", "sum",
                  "--compile-commands", cc_o])
    t = json.dumps(d)
    if "#include <iostream> // [obs-auto]" not in t or "[obs] sum=" not in t:
        fail("missing auto iostream include or obs line: %s" % t)
    oapplied = os.path.join(e2e_dir, "noiostream_applied.cpp")
    shutil.copyfile(osrc, oapplied)
    edits = d["edits"] if isinstance(d, dict) else \
        [e for g in d for e in g["edits"]]
    content = apply_edits(oapplied, edits)
    # newline=""：Windows 下 open(w) 默认把 \n 转 \r\n，会破坏字节级还原比对
    with open(oapplied, "w", encoding="utf-8", newline="") as f:
        f.write(content)
    r = subprocess.run([cc, "-std=c++17", "-fsyntax-only", oapplied],
                       capture_output=True, text=True, encoding="utf-8")
    if r.returncode != 0:
        fail("noiostream applied copy does not compile:\n%s" % r.stderr)
    cc_oa = os.path.join(e2e_dir, "cc_noiostream_applied.json")
    with open(cc_oa, "w", encoding="utf-8") as f:
        json.dump([{"file": oapplied, "directory": e2e_dir,
                    "command": "clang++ -std=c++17 -fsyntax-only %s" %
                    oapplied}], f)
    d = run(exe, ["--inject", "--file", oapplied, "--var", "sum",
                  "--compile-commands", cc_oa])
    n = len(d["edits"]) if isinstance(d, dict) else \
        sum(len(g["edits"]) for g in d)
    if n:
        fail("noiostream inject not idempotent: %s" % json.dumps(d))
    run(exe, ["--strip", "--file", oapplied, "--write"])
    if open(oapplied, "rb").read() != open(osrc, "rb").read():
        fail("strip did not restore bytes (auto include left behind?)")
    os.remove(oapplied)
    clean(cc_o, cc_oa)

    # P) 表达式级观测（position 模式）：成员访问 / 下标 / 解引用。约束：只观测
    #    可安全重复求值的纯左值；位置落在变量 token 上走变量路径；同位置取最内层；
    #    观测行插在所在最内层简单语句之后。
    esrc = os.path.join(e2e_dir, "expr_sample.cpp")
    cc_e = os.path.join(e2e_dir, "cc_expr.json")
    with open(cc_e, "w", encoding="utf-8") as f:
        json.dump([{"file": esrc, "directory": e2e_dir,
                    "command": "clang++ -std=c++17 -fsyntax-only -I%s %s" %
                    (e2e_dir, esrc)}], f)

    def expr_pos(needle, offset=0, path=esrc):
        return "%d:%d" % find_text(path, needle, 1, offset)

    def expr_edits(pos, path=esrc, cc=cc_e):
        d = run(exe, ["--inject", "--file", path, "--position", pos,
                      "--compile-commands", cc])
        if isinstance(d, list):
            fail("expr inject should stay single-file: %s" % json.dumps(d))
        return d["edits"]

    def expect_one(edits, text, label):
        if len(edits) != 1 or edits[0]["text"] != text:
            fail("expr %s: expected 1 edit %r, got %s" %
                 (label, text, json.dumps(edits)))

    # 成员名 value → 最内层 o.inner.value（int 流式）
    expect_one(expr_edits(expr_pos("o.inner.value", len("o.inner."))),
               "\n  std::cout << \"[obs] o.inner.value=\" << o.inner.value << "
               "std::endl;", "member value")
    # 成员名 inner → 最内层 o.inner（Inner 无 operator<< → 成员级展开 IIFE +
    # <sstream> include edit，不再是地址兜底）
    e = expr_edits(expr_pos("o.inner.value", len("o.")))
    obs = [x for x in e if "[obs] o.inner=" in x["text"]]
    if len(obs) != 1 or obs[0]["text"] != (
            "\n  std::cout << \"[obs] o.inner=\" << [&]{ const auto& _mo = "
            "o.inner; std::ostringstream _mos; _mos << \"{value: \" << "
            "_mo.value << \", name: \" << _mo.name << \"}\"; return "
            "_mos.str(); }() << std::endl;"):
        fail("expr member inner: expected member expansion, got %s" %
             json.dumps(e))
    if not any("#include <sstream>" in x["text"] for x in e):
        fail("member expansion missing <sstream> include edit: %s" %
             json.dumps(e))
    # 数组成员 arr → int[3] 不可流式 → 地址兜底
    expect_one(expr_edits(expr_pos("o.arr[i]", len("o."))),
               "\n  std::cout << \"[obs] o.arr (ptr)=\" << "
               "(const void*)&(o.arr) << \" type=int[3]\" << std::endl;",
               "array member")
    # 下标 '[' → o.arr[i]（元素 int 流式）
    expect_one(expr_edits(expr_pos("o.arr[i]", len("o.arr"))),
               "\n  std::cout << \"[obs] o.arr[i]=\" << o.arr[i] << "
               "std::endl;", "subscript")
    # 解引用 '*' → *p
    expect_one(expr_edits(expr_pos("= *p", len("= "))),
               "\n  std::cout << \"[obs] *p=\" << *p << std::endl;", "deref")
    # 不纯表达式 v[idx++]（自增）→ 不观测；无其他命中 → 整行兜底
    e = expr_edits(expr_pos("v[idx++]", len("v")))
    if len(e) != 1 or "[obs] line " not in e[0]["text"]:
        fail("impure expr must not be observed: %s" % json.dumps(e))
    # 位置落在变量 token 上（o.arr[i] 的 i）→ 变量路径：观测 i 的声明处
    e = expr_edits(expr_pos("o.arr[i]", len("o.arr[")))
    if len(e) != 1 or "[obs] i=" not in e[0]["text"]:
        fail("position on var token must use var path: %s" % json.dumps(e))
    # 容器成员 o.nums → 内容打印 IIFE + <sstream> include edit
    d = run(exe, ["--inject", "--file", esrc, "--position",
                  expr_pos("o.nums.size()", len("o.")),
                  "--compile-commands", cc_e])
    t = json.dumps(d)
    if "o.nums" not in t or "_e0" not in t or "#include <sstream>" not in t:
        fail("container member observation wrong: %s" % t)

    # 逐个形态注入到副本 → 可编译；重复注入幂等；strip 字节级还原
    eapplied = os.path.join(e2e_dir, "expr_applied.cpp")
    shutil.copyfile(esrc, eapplied)
    cc_ea = os.path.join(e2e_dir, "cc_expr_applied.json")
    with open(cc_ea, "w", encoding="utf-8") as f:
        json.dump([{"file": eapplied, "directory": e2e_dir,
                    "command": "clang++ -std=c++17 -fsyntax-only -I%s %s" %
                    (e2e_dir, eapplied)}], f)
    expr_forms = (("o.inner.value", len("o.inner.")),
                  ("o.arr[i]", len("o.arr")),
                  ("= *p", len("= ")),
                  ("o.nums.size()", len("o.")))
    for needle, off in expr_forms:
        pos = expr_pos(needle, off, eapplied)
        edits = expr_edits(pos, eapplied, cc_ea)
        if not edits:
            fail("expr inject on copy produced nothing: %s" % needle)
        content = apply_edits(eapplied, edits)
        with open(eapplied, "w", encoding="utf-8", newline="") as f:
            f.write(content)
    r = subprocess.run([cc, "-std=c++17", "-fsyntax-only", "-I", e2e_dir,
                        eapplied], capture_output=True, text=True,
                       encoding="utf-8")
    if r.returncode != 0:
        fail("expr applied copy does not compile:\n%s\n%s" % (r.stdout, r.stderr))
    for needle, off in expr_forms:
        pos = expr_pos(needle, off, eapplied)
        if expr_edits(pos, eapplied, cc_ea):
            fail("expr inject not idempotent: %s" % needle)
    # 变量 token 位置（o.arr[i] 的 i）在位置模式下同样幂等：已观测过不得再走
    # 整行兜底（否则重复调用会多出 "[obs] line N"）
    pos_i = expr_pos("o.arr[i]", len("o.arr["), eapplied)
    run(exe, ["--inject", "--file", eapplied, "--position", pos_i,
              "--compile-commands", cc_ea, "--write"])
    # 写入后行号后移，重新定位再验证幂等
    if expr_edits(expr_pos("o.arr[i]", len("o.arr["), eapplied), eapplied, cc_ea):
        fail("position-mode var inject not idempotent")
    run(exe, ["--strip", "--file", eapplied, "--write"])
    if open(eapplied, "rb").read() != open(esrc, "rb").read():
        fail("expr strip did not restore bytes")
    os.remove(eapplied)
    clean(cc_e, cc_ea)

    # Q) 成员级展开（不改头文件）：无 operator<< 的 struct 逐个打印 public 成员
    #    （容器成员展开为内容打印、数组打地址、位域直接读）；无 public 成员的
    #    class 仍走地址兜底。apply 后可编译、幂等、strip 字节级还原。
    msrc = os.path.join(e2e_dir, "member_sample.cpp")
    cc_q = os.path.join(e2e_dir, "cc_member.json")
    with open(cc_q, "w", encoding="utf-8") as f:
        json.dump([{"file": msrc, "directory": e2e_dir,
                    "command": "clang++ -std=c++17 -fsyntax-only -I%s %s" %
                    (e2e_dir, msrc)}], f)
    d = run(exe, ["--inject", "--file", msrc, "--var", "pt",
                  "--compile-commands", cc_q])
    t = json.dumps(d)
    for frag in ("[obs] pt=", "_mo.x", "_mo.y", "_mo.tag", "_mo.path",
                 "(const void*)_mo.arr", "_mo.bits", "#include <sstream>"):
        if frag not in t:
            fail("member expansion missing %r: %s" % (frag, t))
    if "(ptr)" in t:
        fail("member expansion fell back to address: %s" % t)
    d = run(exe, ["--inject", "--file", msrc, "--var", "h",
                  "--compile-commands", cc_q])
    if "[obs] h (ptr)=" not in json.dumps(d):
        fail("class without public members should fall back to address: %s" %
             json.dumps(d))
    mapplied = os.path.join(e2e_dir, "member_applied.cpp")
    shutil.copyfile(msrc, mapplied)
    cc_qa = os.path.join(e2e_dir, "cc_member_applied.json")
    with open(cc_qa, "w", encoding="utf-8") as f:
        json.dump([{"file": mapplied, "directory": e2e_dir,
                    "command": "clang++ -std=c++17 -fsyntax-only -I%s %s" %
                    (e2e_dir, mapplied)}], f)
    d = run(exe, ["--inject", "--file", mapplied, "--var", "pt",
                  "--compile-commands", cc_qa])
    content = apply_edits(mapplied, d["edits"])
    with open(mapplied, "w", encoding="utf-8", newline="") as f:
        f.write(content)
    r = subprocess.run([cc, "-std=c++17", "-fsyntax-only", "-I", e2e_dir,
                        mapplied], capture_output=True, text=True,
                       encoding="utf-8")
    if r.returncode != 0:
        fail("member expansion applied copy does not compile:\n%s\n%s" %
             (r.stdout, r.stderr))
    d = run(exe, ["--inject", "--file", mapplied, "--var", "pt",
                  "--compile-commands", cc_qa])
    if d["edits"]:
        fail("member expansion not idempotent: %s" % json.dumps(d))
    run(exe, ["--strip", "--file", mapplied, "--write"])
    if open(mapplied, "rb").read() != open(msrc, "rb").read():
        fail("member strip did not restore bytes")
    os.remove(mapplied)
    clean(cc_q, cc_qa)

    # R) --friend 健壮性与撤销闭环：命名空间类 + 头文件缺 <ostream> +
    #    局部类跳过 + --strip 撤销（字节级还原）。
    ns_src = os.path.join(e2e_dir, "ns_friend_sample.cpp")
    ns_hdr = os.path.join(e2e_dir, "ns_friend_widget.h")
    cc_r = os.path.join(e2e_dir, "cc_nsfriend.json")
    with open(cc_r, "w", encoding="utf-8") as f:
        json.dump([{"file": ns_src, "directory": e2e_dir,
                    "command": "clang++ -std=c++17 -fsyntax-only -I%s %s" %
                    (e2e_dir, ns_src)}], f)
    d = run(exe, ["--inject", "--file", ns_src, "--var", "g", "--friend",
                  "--compile-commands", cc_r])
    if not isinstance(d, list) or len(d) != 2:
        fail("ns friend inject should emit 2 file groups: %s" % json.dumps(d))
    ns_main_edits = ns_hdr_edits = None
    for g in d:
        f = g["file"].replace("\\", "/")
        if f.endswith("ns_friend_sample.cpp"):
            ns_main_edits = g["edits"]
        elif f.endswith("ns_friend_widget.h"):
            ns_hdr_edits = g["edits"]
    if ns_main_edits is None or ns_hdr_edits is None:
        fail("ns friend missing cpp/header group: %s" % json.dumps(d))
    mt = " ".join(e["text"] for e in ns_main_edits)
    ht = " ".join(e["text"] for e in ns_hdr_edits)
    for frag in ("namespace app { // [obs-friend]",
                 "namespace detail { // [obs-friend]",
                 "const app::detail::Gadget& _v)", "// [obs-friend]"):
        if frag not in mt:
            fail("ns friend definition missing %r: %s" % (frag, mt))
    for frag in ("friend std::ostream& operator<<(std::ostream& _os, "
                 "const Gadget& _v); // [obs-friend]",
                 "#include <ostream> // [obs-auto]"):
        if frag not in ht:
            fail("ns friend header edit missing %r: %s" % (frag, ht))
    # 应用到副本 → 可编译 → 再注入幂等 → strip 两文件字节级还原
    ns_main_applied = os.path.join(e2e_dir, "ns_friend_applied.cpp")
    ns_hdr_applied = os.path.join(e2e_dir, "ns_friend_widget_e2e.h")
    with open(ns_hdr_applied, "w", encoding="utf-8", newline="") as f:
        f.write(apply_edits(ns_hdr, ns_hdr_edits))
    content = apply_edits(ns_src, ns_main_edits)
    content = content.replace('"ns_friend_widget.h"',
                              '"ns_friend_widget_e2e.h"')
    with open(ns_main_applied, "w", encoding="utf-8", newline="") as f:
        f.write(content)
    r = subprocess.run([cc, "-std=c++17", "-fsyntax-only", "-I", e2e_dir,
                        ns_main_applied], capture_output=True, text=True,
                       encoding="utf-8")
    if r.returncode != 0:
        fail("ns friend applied copy does not compile:\n%s\n%s" %
             (r.stdout, r.stderr))
    cc_ra = os.path.join(e2e_dir, "cc_nsfriend_applied.json")
    with open(cc_ra, "w", encoding="utf-8") as f:
        json.dump([{"file": ns_main_applied, "directory": e2e_dir,
                    "command": "clang++ -std=c++17 -fsyntax-only -I%s %s" %
                    (e2e_dir, ns_main_applied)}], f)
    d = run(exe, ["--inject", "--file", ns_main_applied, "--var", "g",
                  "--friend", "--compile-commands", cc_ra])
    n = len(d) if isinstance(d, list) else len(d["edits"])
    if n != 0:
        fail("ns friend not idempotent: %s" % json.dumps(d))
    # strip 撤销：主文件（含替换过的 include 名）与头文件都应字节级还原
    run(exe, ["--strip", "--file", ns_main_applied, "--write"])
    run(exe, ["--strip", "--file", ns_hdr_applied, "--write"])
    expected_main = open(ns_src, "rb").read().replace(
        b'"ns_friend_widget.h"', b'"ns_friend_widget_e2e.h"')
    if open(ns_main_applied, "rb").read() != expected_main:
        fail("ns friend strip did not restore main bytes")
    if open(ns_hdr_applied, "rb").read() != open(ns_hdr, "rb").read():
        fail("ns friend strip did not restore header bytes")
    os.remove(ns_main_applied)
    os.remove(ns_hdr_applied)

    # 局部类：--friend 应跳过（C++ 不允许把局部类的 friend 定义拆到类外），
    # 回退成员级展开，且 apply 后可编译。
    lsrc = os.path.join(e2e_dir, "local_friend_sample.cpp")
    cc_l = os.path.join(e2e_dir, "cc_localfriend.json")
    with open(cc_l, "w", encoding="utf-8") as f:
        json.dump([{"file": lsrc, "directory": e2e_dir,
                    "command": "clang++ -std=c++17 -fsyntax-only -I%s %s" %
                    (e2e_dir, lsrc)}], f)
    d = run(exe, ["--inject", "--file", lsrc, "--var", "l", "--friend",
                  "--compile-commands", cc_l])
    t = json.dumps(d)
    et = json.dumps(d.get("edits", [])) if isinstance(d, dict) else t
    if isinstance(d, list) or "friend" in et or "operator<<" in et:
        fail("local class must skip friend injection: %s" % t)
    if "_mo.level" not in et:
        fail("local class should fall back to member expansion: %s" % t)
    lapplied = os.path.join(e2e_dir, "local_friend_applied.cpp")
    shutil.copyfile(lsrc, lapplied)
    cc_la = os.path.join(e2e_dir, "cc_localfriend_applied.json")
    with open(cc_la, "w", encoding="utf-8") as f:
        json.dump([{"file": lapplied, "directory": e2e_dir,
                    "command": "clang++ -std=c++17 -fsyntax-only -I%s %s" %
                    (e2e_dir, lapplied)}], f)
    d = run(exe, ["--inject", "--file", lapplied, "--var", "l", "--friend",
                  "--compile-commands", cc_la])
    content = apply_edits(lapplied, d["edits"])
    with open(lapplied, "w", encoding="utf-8", newline="") as f:
        f.write(content)
    r = subprocess.run([cc, "-std=c++17", "-fsyntax-only", "-I", e2e_dir,
                        lapplied], capture_output=True, text=True,
                       encoding="utf-8")
    if r.returncode != 0:
        fail("local class applied copy does not compile:\n%s\n%s" %
             (r.stdout, r.stderr))
    os.remove(lapplied)
    clean(cc_r, cc_ra, cc_l, cc_la)

    clean(hdr_e2e, applied, cc_path, applied_cc)
    print("E2E B-group (lookup/friend/multi-file/idempotent/fallback) OK")


if __name__ == "__main__":
    main()
