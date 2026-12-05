#!/usr/bin/env python3
"""生成合成大 compile_commands.json（CI 性能门禁用）。

条目为 MSVC 风格：command 以转义引号包裹的 cl.exe 绝对路径开头、反斜杠
路径、/Fo 输出参数——正是流式扫描状态机最容易翻车的形态（转义引号 + '\\'
配对）。文件命名约定与 tools/bench_index.cpp 强耦合：
  file = D:/work/src/mod_<i>/file_<i>.cpp

用法: gen_big_cc.py <out.json> [target_mb=300]
stdout 输出条目数（供 bench 校验）。
"""
import os
import sys

CL = ("\\\"C:\\\\Program Files\\\\Microsoft Visual Studio\\\\18\\\\BuildTools\\\\"
      "VC\\\\Tools\\\\MSVC\\\\14.51.36231\\\\bin\\\\Hostx64\\\\x64\\\\cl.exe\\\"")


def entry(i):
    flags = " ".join("/DDEF_%d_%d" % (i, j) for j in range(12))
    cmd = ("%s /nologo /TP /DWIN32 /D_WINDOWS /EHsc /O2 /DNDEBUG %s "
           "/I\\\"D:\\\\work\\\\src\\\\mod_%d\\\" "
           "/I\\\"D:\\\\work\\\\third_party\\\\include\\\" "
           "/FoCMakeFiles\\\\app.dir\\\\src\\\\mod_%d\\\\file_%d.cpp.obj "
           "/c D:\\\\work\\\\src\\\\mod_%d\\\\file_%d.cpp") % (
               CL, flags, i, i, i, i, i)
    return ('  {"directory": "D:\\\\work\\\\build", "command": "%s", '
            '"file": "D:/work/src/mod_%d/file_%d.cpp"}') % (cmd, i, i)


def generate(path, target_mb):
    target = target_mb * 1024 * 1024
    n = 0
    written = 0
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("[\n")
        written += 2
        while written < target:
            s = (",\n" if n else "") + entry(n)
            f.write(s)
            written += len(s)
            n += 1
        f.write("\n]\n")
    return n


if __name__ == "__main__":
    out = sys.argv[1]
    mb = int(sys.argv[2]) if len(sys.argv) > 2 else 300
    count = generate(out, mb)
    if not os.path.exists(out):
        sys.exit("generate failed")
    print(count)