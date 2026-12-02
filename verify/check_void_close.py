#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""机械检查：close/收尾提交的返回值不许被 (void) 吞掉（tools/stfs_use.c）。--selftest 做变异自测。"""
import re, sys, pathlib

ROOT = pathlib.Path(__file__).resolve().parent.parent
TARGET = ROOT / "tools" / "stfs_use.c"
PAT = re.compile(r"\(void\)\s*(stfs_meta_file_close|stfs_meta_volume_close|stfs_sp_offset_detach)\s*\(")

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
        mut = text + "\nstatic void _mut(void){ (void)stfs_meta_file_close(0); }\n"
        hits = scan(mut)
        print("close 返回值 --selftest：变异后命中 %d 处（必须 >=1）" % len(hits))
        return 0 if hits else 1
    hits = scan(text)
    for i, line in hits:
        print(f"{TARGET}:{i}: close 返回值被 (void) 吞掉 ⇒ {line}")
    print(f"检查完成：{len(hits)} 处")
    return 1 if hits else 0

if __name__ == "__main__":
    sys.exit(main())
