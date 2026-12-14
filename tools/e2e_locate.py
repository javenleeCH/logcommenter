#!/usr/bin/env python3
"""按标识符定位 "line:col"（1-based，col 为 UTF-8 字节列），供 E2E 脚本使用。

E2E 原本把 sample.cpp / fixture 的位置写死（如 --position 10:8），改样例布局就
连带红门禁。这里按 token 定位，不依赖具体行号：

  decl  声明处：标识符前的 token 不是关键字、紧邻字符是标识符字符或 > * &
        （类型结尾），且后跟 = ; , [ { ) : 之一
  ref   引用处：其余出现（return x; / f(x) / a + x / cout << x 等）

注释与字符串字面量先被掩码成空格（保持列位置不变），块注释状态跨行跟踪。

用法: python3 tools/e2e_locate.py <file> <ident> <decl|ref>
      python3 tools/e2e_locate.py <file> <text> find [nth] [offset]
"""
import re
import sys

_KEYWORDS = {
    "return", "if", "else", "while", "for", "switch", "case", "sizeof", "throw",
    "co_return", "delete", "do", "goto", "default", "new", "static_cast",
    "reinterpret_cast", "const_cast", "dynamic_cast", "typeid", "noexcept",
    "and", "or", "not",
}
_DECL_NEXT = ("=", ";", ",", "[", "{", ")", ":")
_DECL_PREV_CHARS = set("abcdefghijklmnopqrstuvwxyz"
                       "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_>*&")


def _mask(text, in_block):
    """把注释与字符串字面量替换成空格（长度不变）；返回 (掩码后文本, 是否仍在块注释内)。"""
    out = []
    i, n = 0, len(text)
    while i < n:
        if in_block:
            j = text.find("*/", i)
            if j < 0:
                return "".join(out) + " " * (n - i), True
            out.append(" " * (j + 2 - i))
            i = j + 2
            in_block = False
            continue
        c = text[i]
        if c == '"' or c == "'":
            j = i + 1
            while j < n:
                if text[j] == "\\":
                    j += 2
                    continue
                if text[j] == c:
                    j += 1
                    break
                j += 1
            out.append(" " * (j - i))
            i = j
            continue
        if text.startswith("//", i):
            out.append(" " * (n - i))
            break
        if text.startswith("/*", i):
            out.append("  ")
            i += 2
            in_block = True
            continue
        out.append(c)
        i += 1
    return "".join(out), in_block


def locate(path, ident, kind="decl"):
    """返回 (line, col)，均为 1-based，col 按 UTF-8 字节计。找不到抛 LookupError。"""
    if kind not in ("decl", "ref"):
        raise ValueError("kind must be 'decl' or 'ref'")
    pat = re.compile(r"\b%s\b" % re.escape(ident))
    in_block = False
    with open(path, encoding="utf-8", newline="") as f:
        for lineno, raw in enumerate(f, 1):
            text, in_block = _mask(raw.rstrip("\r\n"), in_block)
            for m in pat.finditer(text):
                before, after = text[:m.start()], text[m.end():]
                prev_tokens = re.findall(r"[A-Za-z_]\w*", before)
                prev_tok = prev_tokens[-1] if prev_tokens else ""
                prev_char = before.rstrip()[-1:] or ""
                nxt = after.lstrip()[:1]
                is_decl = (prev_tok not in _KEYWORDS and prev_tok != ""
                           and prev_char in _DECL_PREV_CHARS and nxt in _DECL_NEXT)
                if (kind == "decl") == is_decl:
                    col = len(raw[:m.start()].encode("utf-8")) + 1
                    return lineno, col
    raise LookupError("%s: no %s occurrence of %r" % (path, kind, ident))


def find_text(path, text, nth=1, offset=0):
    """第 nth 次出现 text 的位置（1-based）；列再偏移 offset 字节（用于落在表达式
    内的某个 token 上，如成员名 / '[' / '*'）。注释与字符串字面量已掩码。"""
    if nth < 1:
        raise ValueError("nth must be >= 1")
    seen = 0
    in_block = False
    with open(path, encoding="utf-8", newline="") as f:
        for lineno, raw in enumerate(f, 1):
            masked, in_block = _mask(raw.rstrip("\r\n"), in_block)
            start = 0
            while True:
                i = masked.find(text, start)
                if i < 0:
                    break
                seen += 1
                if seen == nth:
                    col = len(raw[:i + offset].encode("utf-8")) + 1
                    return lineno, col
                start = i + 1
    raise LookupError("%s: %r occurrence #%d not found" % (path, text, nth))


def main(argv):
    if len(argv) >= 4 and argv[3] == "find":
        nth = int(argv[4]) if len(argv) > 4 else 1
        offset = int(argv[5]) if len(argv) > 5 else 0
        line, col = find_text(argv[1], argv[2], nth, offset)
    elif len(argv) == 4 and argv[3] in ("decl", "ref"):
        line, col = locate(argv[1], argv[2], argv[3])
    else:
        sys.exit(__doc__)
    print("%d:%d" % (line, col))


if __name__ == "__main__":
    main(sys.argv)
