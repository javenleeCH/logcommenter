#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""格式门禁：对 git 跟踪的 C/C++ 文件跑 `clang-format --dry-run --Werror`。

用法：
    python3 tools/check_format.py                      # 所有跟踪的 .c/.cc/.cpp/.h/.hpp
    python3 tools/check_format.py --files a.cpp b.h    # 只查指定文件
    python3 tools/check_format.py --clang-format /path/to/clang-format

clang-format 查找顺序（第一个可用的胜出）：
    1. --clang-format 命令行参数
    2. 环境变量 CLANG_FORMAT
    3. PATH 里的 clang-format
    4. Windows: C:\\Program Files\\LLVM\\bin\\clang-format.exe
    5. 仓库 .toolchain/bin/clang-format[.exe]（预编译 LLVM 工具链）
找不到 clang-format 时明确报错并以非零退出——绝不静默通过。

退出码：0 = 全部符合；1 = 有文件需要 clang-format；2 = 找不到/无法运行 clang-format。
"""
import argparse
import os
import shutil
import subprocess
import sys

CXX_SUFFIXES = (".c", ".cc", ".cpp", ".h", ".hpp")

# 手写样例 / E2E fixture 不参与格式门禁：它们的布局（行号、缩进、行尾注释
# 对齐）被 E2E 断言绑定（src/sample.cpp 被 ci.yml 冒烟的位置参数引用，
# tests/e2e/* 被 bgroup 的行号断言引用），重排会连带改断言。
EXCLUDED_FILES = ("src/sample.cpp",)
EXCLUDED_PREFIXES = ("tests/e2e/",)

WINDOWS_LLVM_CLANG_FORMAT = r"C:\Program Files\LLVM\bin\clang-format.exe"


def die(msg, code=2):
    sys.stderr.write("check_format: error: %s\n" % msg)
    sys.exit(code)


def repo_root():
    try:
        out = subprocess.run(
            ["git", "rev-parse", "--show-toplevel"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
    except OSError as exc:
        die("cannot run git: %s" % exc)
    if out.returncode != 0:
        die("not inside a git repository (git rev-parse --show-toplevel failed)")
    return out.stdout.decode("utf-8", "surrogateescape").strip()


def tracked_cxx_files(root):
    out = subprocess.run(
        ["git", "ls-files", "-z"],
        cwd=root,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if out.returncode != 0:
        die("git ls-files failed: %s" % out.stderr.decode("utf-8", "replace").strip())
    names = out.stdout.split(b"\0")
    files = []
    for raw in names:
        if not raw:
            continue
        name = raw.decode("utf-8", "surrogateescape")
        if not name.lower().endswith(CXX_SUFFIXES):
            continue
        if name in EXCLUDED_FILES or name.startswith(EXCLUDED_PREFIXES):
            continue
        files.append(name)
    return files


def candidate_binaries(root, explicit):
    if explicit:
        return [explicit]
    env = os.environ.get("CLANG_FORMAT")
    if env:
        return [env]
    cands = []
    which = shutil.which("clang-format")
    if which:
        cands.append(which)
    if os.name == "nt" and os.path.isfile(WINDOWS_LLVM_CLANG_FORMAT):
        cands.append(WINDOWS_LLVM_CLANG_FORMAT)
    for name in ("clang-format.exe", "clang-format"):
        p = os.path.join(root, ".toolchain", "bin", name)
        if os.path.isfile(p):
            cands.append(p)
    return cands


def pick_clang_format(root, explicit):
    cands = candidate_binaries(root, explicit)
    if not cands:
        die(
            "clang-format not found. Install it (Linux: "
            "`sudo apt-get install -y clang-format`; Windows: LLVM or the repo "
            "`.toolchain/bin`), or pass --clang-format / set CLANG_FORMAT."
        )
    # 显式给的相对路径先按当前目录解析，再按仓库根解析。
    expanded = []
    for cand in cands:
        expanded.append(cand)
        if not os.path.isabs(cand):
            alt = os.path.join(root, cand.replace("/", os.sep))
            if alt != cand:
                expanded.append(alt)
    for cand in expanded:
        try:
            out = subprocess.run(
                [cand, "--version"],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
        except OSError:
            continue
        if out.returncode == 0:
            version = out.stdout.decode("utf-8", "replace").strip()
            return cand, version
    die(
        "found clang-format candidate(s) but none could run: %s"
        % ", ".join(expanded)
    )


def main():
    parser = argparse.ArgumentParser(
        description="Run clang-format --dry-run --Werror over tracked C/C++ files."
    )
    parser.add_argument(
        "--files",
        nargs="+",
        metavar="PATH",
        help="only check these files (paths relative to the current directory)",
    )
    parser.add_argument(
        "--clang-format",
        metavar="PATH",
        help="clang-format executable to use (overrides CLANG_FORMAT and auto-detect)",
    )
    args = parser.parse_args()

    root = repo_root()

    if args.files:
        targets = []
        for given in args.files:
            abs_path = os.path.abspath(given)
            if not os.path.isfile(abs_path):
                die("not a file: %s" % given)
            targets.append(abs_path)
    else:
        targets = []
        missing = []
        for rel in tracked_cxx_files(root):
            path = os.path.join(root, rel.replace("/", os.sep))
            if os.path.isfile(path):
                targets.append(path)
            else:
                missing.append(rel)
        for rel in missing:
            sys.stderr.write("check_format: warning: tracked file missing: %s\n" % rel)

    binary, version = pick_clang_format(root, args.clang_format)
    print("check_format: using %s (%s)" % (binary, version))
    sys.stdout.flush()

    if not targets:
        print("check_format: OK - no C/C++ files to check")
        return 0

    bad = []
    for path in targets:
        try:
            proc = subprocess.run(
                [
                    binary,
                    "--style=file",
                    "--fallback-style=none",
                    "--dry-run",
                    "--Werror",
                    path,
                ],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
        except OSError as exc:
            die("cannot run %s: %s" % (binary, exc))
        if proc.returncode == 0:
            continue
        err = proc.stderr.decode("utf-8", "replace")
        lines = [ln for ln in err.splitlines() if ln.strip()]
        violations = [ln for ln in lines if "clang-format-violations" in ln]
        if not violations:
            # 不是格式问题（配置解析失败、文件读不了等）——按工具错误处理，别当成通过。
            sys.stderr.write("check_format: clang-format failed on %s:\n" % path)
            for ln in lines:
                sys.stderr.write("  %s\n" % ln)
            return 2
        bad.append((path, lines))

    if bad:
        sys.stderr.write(
            "check_format: %d file(s) need clang-format:\n" % len(bad)
        )
        for path, lines in bad:
            rel = os.path.relpath(path, root).replace(os.sep, "/")
            sys.stderr.write("  %s\n" % rel)
            for ln in lines:
                sys.stderr.write("    %s\n" % ln)
        sys.stderr.write(
            "fix: `clang-format -i <file>` (or `clang-format -i` on the repo) "
            "then re-run.\n"
        )
        return 1

    print("check_format: OK - %d file(s) checked" % len(targets))
    return 0


if __name__ == "__main__":
    sys.exit(main())
