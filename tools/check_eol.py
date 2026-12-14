#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""行尾门禁：git 跟踪的文本文件必须是 LF（CRLF 允许清单除外）。

用法：
    python3 tools/check_eol.py                 # 检查工作区文件（默认）
    python3 tools/check_eol.py --index         # 检查索引（git add 后会被提交的内容）
    python3 tools/check_eol.py --files a.md b.sh

规则：
  * 用 `git ls-files -z` 列出跟踪文件（-z 避免特殊字符路径被拆行/转义）。
  * 含 NUL 字节的文件视为二进制，跳过。
  * CRLF 允许清单（与 .editorconfig 的 end_of_line=crlf 段一致）：
        *.bat  *.ps1  *.sln  *.vcxproj  *.vcxproj.filters
  * 其余文件只要出现 CRLF 就逐个报告，全部检查完后以非零退出。

退出码：0 = 通过；1 = 发现 CRLF；2 = 用法/环境错误（不在 git 仓库里等）。
"""
import argparse
import os
import subprocess
import sys

# 与 .editorconfig 保持一致：这些是"允许 CRLF"，不是"必须是 CRLF"。
CRLF_ALLOWED_SUFFIXES = (
    ".bat",
    ".ps1",
    ".sln",
    ".vcxproj",
    ".vcxproj.filters",
)


def die(msg, code=2):
    sys.stderr.write("check_eol: error: %s\n" % msg)
    sys.exit(code)


def repo_root():
    try:
        out = subprocess.run(
            ["git", "rev-parse", "--show-toplevel"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
    except OSError as exc:  # 没有 git
        die("cannot run git: %s" % exc)
    if out.returncode != 0:
        die("not inside a git repository (git rev-parse --show-toplevel failed)")
    return out.stdout.decode("utf-8", "surrogateescape").strip()


def tracked_files(root):
    out = subprocess.run(
        ["git", "ls-files", "-z"],
        cwd=root,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if out.returncode != 0:
        die("git ls-files failed: %s" % out.stderr.decode("utf-8", "replace").strip())
    names = out.stdout.split(b"\0")
    return [n.decode("utf-8", "surrogateescape") for n in names if n]


def index_blob(root, relpath):
    """索引里该路径的 blob 内容；不在索引里（已 staged 删除等）返回 None。"""
    out = subprocess.run(
        ["git", "cat-file", "blob", ":" + relpath],
        cwd=root,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if out.returncode != 0:
        return None
    return out.stdout


def read_worktree(root, relpath):
    path = os.path.join(root, relpath.replace("/", os.sep))
    try:
        with open(path, "rb") as fh:
            return fh.read()
    except FileNotFoundError:
        return None


def is_crlf_allowed(relpath):
    name = relpath.lower()
    return any(name.endswith(suffix) for suffix in CRLF_ALLOWED_SUFFIXES)


def main():
    parser = argparse.ArgumentParser(
        description="Fail if any tracked text file contains CRLF line endings."
    )
    parser.add_argument(
        "--index",
        action="store_true",
        help="check the index (what would be committed) instead of the working tree",
    )
    parser.add_argument(
        "--files",
        nargs="+",
        metavar="PATH",
        help="only check these files (paths relative to the current directory)",
    )
    args = parser.parse_args()

    root = repo_root()

    if args.files:
        paths = []
        for given in args.files:
            abs_path = os.path.abspath(given)
            if not os.path.isfile(abs_path):
                die("not a file: %s" % given)
            rel = os.path.relpath(abs_path, root).replace(os.sep, "/")
            paths.append(rel)
    else:
        paths = tracked_files(root)

    checked = 0
    skipped_binary = 0
    skipped_allowed = 0
    skipped_missing = 0
    bad = []

    for rel in paths:
        if is_crlf_allowed(rel):
            skipped_allowed += 1
            continue
        data = index_blob(root, rel) if args.index else read_worktree(root, rel)
        if data is None:
            skipped_missing += 1
            continue
        if b"\x00" in data:
            skipped_binary += 1
            continue
        checked += 1
        crlf = data.count(b"\r\n")
        if crlf:
            bad.append((rel, crlf))

    scope = "index" if args.index else "working tree"
    if bad:
        sys.stderr.write(
            "check_eol: %d tracked file(s) contain CRLF (%s):\n" % (len(bad), scope)
        )
        for rel, crlf in bad:
            sys.stderr.write("  %s  (%d CRLF line ending(s))\n" % (rel, crlf))
        sys.stderr.write(
            "fix: rewrite the listed file(s) with LF endings "
            "(see .editorconfig: end_of_line=lf), then re-run.\n"
        )
        return 1

    print(
        "check_eol: OK (%s) - %d text file(s) checked, %d binary skipped, "
        "%d CRLF-allowed skipped, %d missing skipped"
        % (scope, checked, skipped_binary, skipped_allowed, skipped_missing)
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
