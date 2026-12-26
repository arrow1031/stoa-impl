#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""引用口径判据（B4）：叙述性引用里不许出现裸 file:line。

为什么要有它：`01-铁则.md` 定「引用一律符号名 + 时刻，不写裸行号」——一夜漂过 +196 已复发三次。
但**贴命令输出里的行号要保留**（那是原文，改了就失真）⇒ 本脚本只扫**围栏代码块之外**的正文。

用法：
  python3 verify/refs_check.py ../handoff-2026-11-11/blocks/drv-linux.md
  python3 verify/refs_check.py <file> --list     # 列出每个裸引用及所在行
退出码：0 = 正文 0 处裸引用；1 = 还有；2 = 用法错/文件不存在。
"""
import re
import sys

REF = re.compile(r"[A-Za-z_][A-Za-z0-9_]*\.(?:c|h|md):\d+(?:[-\u2013,\u3001]\d+)*")
FENCE = "```"


def scan(path):
    with open(path, encoding='utf-8') as f:
        lines = f.read().split('\n')
    fence = False
    prose = []
    in_code = 0
    for i, ln in enumerate(lines, 1):
        if ln.lstrip().startswith(FENCE):
            fence = not fence
            continue
        hits = REF.findall(ln)
        if not hits:
            continue
        if fence:
            in_code += len(hits)
        else:
            prose.append((i, hits, ln))
    return prose, in_code


def main(argv):
    if not argv:
        print("用法：refs_check.py <markdown> [--list]")
        return 2
    path = argv[0]
    show = "--list" in argv
    try:
        prose, in_code = scan(path)
    except OSError as e:
        print("读不到 %s：%s" % (path, e))
        return 2
    n = sum(len(h) for _, h, _ in prose)
    print("正文裸引用 = %d 处（涉及 %d 行）｜代码块内保留 = %d 处（原文，不改）" % (n, len(prose), in_code))
    # 弱锚指标：`xxx.h` 只到文件级（没有节号/成员名）。硬判据不管它，但要让它**可见**——
    # 上一轮把它当 0 就等于把「口径已正确」当成结论（见报告 §14 的教训）。
    weak = len(re.findall(r'`[A-Za-z0-9_.\-]+\.h`', chr(10).join(l for l in open(path, encoding='utf-8').read().split(chr(10)) if not l.lstrip().startswith(FENCE))))
    print("弱锚（.h 仅文件级）= %d 处%s" % (weak, "" if not weak else "  ← 可读性弱，但不是假精度"))
    if "--strict-h" in argv and weak:
        print("FAIL（--strict-h）：.h 引用必须带节号或成员名")
        return 1
    if show:
        for ln, hits, text in prose:
            print("  L%-5d %s" % (ln, ", ".join(hits)))
    if n:
        print("FAIL：叙述里还有裸 file:line；应改成「符号名 + 时刻/提交」")
        return 1
    print("PASS：正文 0 处裸引用")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))