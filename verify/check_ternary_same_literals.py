#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""机械检查：三元表达式两支是同一字面量（x ? 1u : 1u）⇒ 红。--selftest 做变异自测。"""
import re, sys, pathlib

ROOT = pathlib.Path(__file__).resolve().parent.parent
TARGET = ROOT / "tools" / "stfs_use.c"
PAT = re.compile(r"\?\s*(0u?|1u?|true|false|nullptr|NULL)\s*:\s*\1\b")

def scan(text):
    hits = []
    for i, line in enumerate(text.splitlines(), 1):
        s = line.lstrip()
        if s.startswith("*") or s.startswith("//"):
            continue
        if PAT.search(line):
            hits.append((i, line.strip()))
    return hits

def main():
    if not TARGET.is_file():
        print("找不到 " + str(TARGET)); return 2
    text = TARGET.read_text(encoding="utf-8", errors="replace")
    if "--selftest" in sys.argv:
        mut = text.replace("(recursive ? 1u : 0u) : 0u", "(recursive ? 1u : 1u) : 0u")
        if mut == text:
            print("变异自测失败：找不到 rm 递归三元（判据锚点漂移）"); return 2
        hits = scan(mut)
        print("三元同值 --selftest：变异后命中 %d 处（必须 >=1）" % len(hits))
        return 0 if hits else 1
    hits = scan(text)
    for i, line in hits:
        print(f"{TARGET}:{i}: 三元两支同值 ⇒ {line}")
    print(f"检查完成：{len(hits)} 处")
    return 1 if hits else 0

if __name__ == "__main__":
    sys.exit(main())
