#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""机械检查：vol_release(&v) 只许出现在 use_exit 内（统一出口）。--selftest 做变异自测。"""
import sys, pathlib

ROOT = pathlib.Path(__file__).resolve().parent.parent
TARGET = ROOT / "tools" / "stfs_use.c"

def scan(text):
    hits = []
    for i, line in enumerate(text.splitlines(), 1):
        if "vol_release(&v)" in line or "vol_release(&v);" in line:
            hits.append((i, line.strip()))
    return hits

def main():
    if not TARGET.is_file():
        print("找不到 " + str(TARGET)); return 2
    text = TARGET.read_text(encoding="utf-8", errors="replace")
    if "--selftest" in sys.argv:
        mut = text + "\nstatic void _mut(void){ vol_release(&v); }\n"
        hits = scan(mut)
        print("统一出口 --selftest：变异后命中 %d 处（必须 >=1）" % len(hits))
        return 0 if hits else 1
    hits = scan(text)
    for i, line in hits:
        print(f"{TARGET}:{i}: 绕过统一出口 use_exit 直接 vol_release ⇒ {line}")
    print(f"检查完成：use_exit 之外的 vol_release 调用 {len(hits)} 处（必须为 0）")
    return 1 if hits else 0

if __name__ == "__main__":
    sys.exit(main())
