#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""EA-DEFRAG-BOUNDARY —— 整理执行面「只判不执行」的边界判据（唯一执行点：build.py）。

为什么需要它（2026-11-13 裁定：整理执行面 = 独立批次 E3）：
  `ea_defrag()` 现在**只判**"要不要整理"（碎片率低于阈值 ⇒ OK），执行半**如实 NOT_SUPPORTED**。
  有人若为了让它"看起来执行了"去调 `stfs_defrag_block_footprinted()` / `_cooled()`，
  会得到 `NOT_WIRED`（探针/落地面没接线）—— 调用方会以为"是我没接线"，而真相是
  "这一层根本没有搬迁能力" ⇒ **错误码指向了错的地方**，比 NOT_SUPPORTED 更坏。

判据（三条，都是源码事实，剥注释后判）：
  1. `ea_defrag` 函数体里**有** `STFS_ERR_NOT_SUPPORTED`（如实降级存在，不是恒 OK）；
  2. 函数体里**没有** `stfs_defrag_block_footprinted` / `stfs_defrag_block_cooled`（不许假装执行）；
  3. 函数体里**没有** `stfs_ea_footprint_wiring_init`（没接 sink 就不会误报 NOT_WIRED）。

诚实边界：本包没有可挂载的卷 ⇒ 行为级用例造不出"碎片率高"那条分支（`ea_arm_collect` 需要
容量/簇状态通道）。所以这条判据**只判源码形态**；等 E3 有了真卷夹具，行为级用例补在这里。

  --selftest  变异自测：把入口注入进去 ⇒ 必须红；干净源码 ⇒ 必须绿。
"""
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "assembly.c"
FORBIDDEN = ["stfs_defrag_block_footprinted", "stfs_defrag_block_cooled",
             "stfs_ea_footprint_wiring_init"]
REQUIRED = ["STFS_ERR_NOT_SUPPORTED"]


def strip_comments_and_strings(s):
    out = []
    i, n = 0, len(s)
    while i < n:
        c = s[i]
        if c == "/" and i + 1 < n and s[i + 1] == "*":
            j = s.find("*/", i + 2)
            i = n if j < 0 else j + 2
            out.append(" ")
        elif c == "/" and i + 1 < n and s[i + 1] == "/":
            j = s.find(chr(10), i + 2)
            i = n if j < 0 else j
            out.append(" ")
        elif c == chr(34) or c == chr(39):
            q = c
            i += 1
            while i < n:
                if s[i] == chr(92):
                    i += 2
                    continue
                if s[i] == q:
                    i += 1
                    break
                i += 1
            out.append(" ")
        else:
            out.append(c)
            i += 1
    return "".join(out)


def match_brace(text, start):
    depth = 0
    for i in range(start, len(text)):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return i
    return -1


def find_body(clean, name):
    """按"行首定义 + 名字后紧跟 ( ... ) {"定位函数体（本仓定义都从第 0 列开始）。"""
    idx = 0
    while True:
        p = clean.find(name + "(", idx)
        if p < 0:
            return None
        line_start = clean.rfind(chr(10), 0, p) + 1
        i = p + len(name) + 1
        depth = 1
        while i < len(clean) and depth > 0:
            if clean[i] == "(":
                depth += 1
            elif clean[i] == ")":
                depth -= 1
            i += 1
        while i < len(clean) and clean[i].isspace():
            i += 1
        if i < len(clean) and clean[i] == "{":
            end = match_brace(clean, i)
            if end > i:
                return clean[i:end + 1]
        idx = p + len(name)


def judge(body):
    fails = []
    for req in REQUIRED:
        if req not in body:
            fails.append("缺少如实降级标记 " + req)
    for bad in FORBIDDEN:
        if bad in body:
            fails.append("函数体里出现了 " + bad + "（整理执行面属 E3，本批不许假装执行）")
    return fails


def selftest():
    clean = ("static stfs_status_t ea_defrag(void)" + chr(10) + "{" + chr(10) +
             "    return STFS_ERR_NOT_SUPPORTED;" + chr(10) + "}" + chr(10))
    dirty = clean.replace("return STFS_ERR_NOT_SUPPORTED;",
                          "return stfs_defrag_block_footprinted(0, 0, 0, 0);")
    ok_clean = judge(clean) == []
    ok_dirty = len(judge(dirty)) > 0
    print("--selftest：干净源码 %s / 注入后 %s => %s"
          % ("绿" if ok_clean else "红", "红" if ok_dirty else "绿",
             "PASS" if (ok_clean and ok_dirty) else "FAIL"))
    return 0 if (ok_clean and ok_dirty) else 1


def main():
    if "--selftest" in sys.argv:
        return selftest()
    if not SRC.is_file():
        print("找不到 " + str(SRC))
        return 2
    clean = strip_comments_and_strings(SRC.read_text(encoding="utf-8", errors="replace"))
    body = find_body(clean, "ea_defrag")
    if body is None:
        print("FAIL  EA-DEFRAG-BOUNDARY：找不到 ea_defrag 的函数体（判据失效，先修判据）")
        return 1
    fails = judge(body)
    if fails:
        for f in fails:
            print("  FAIL  " + f)
        print("FAIL  EA-DEFRAG-BOUNDARY（%d 条）" % len(fails))
        return 1
    print("  OK    ea_defrag 只判不执行：有 NOT_SUPPORTED、无 _footprinted/_cooled/_wiring_init")
    print("PASS  EA-DEFRAG-BOUNDARY（如实降级：整理执行面未实现，E3 批次）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
