#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""check_mock_types.py — 校验 verify/mock_win_types.h 里的产品镜像与 stfs_win.c 同构。

为什么需要它（2026-12-14 gate-sweep 定案）：
  切片 mock 以前在 4 个文件里各抄一份 STFS_WIN_FCB。产品加字段（fabc15b 的
  declared_*、d63faa0 的 subject.gen）时抄本不会自己跟 —— 于是"切片测的其实是一份
  过期的产品"。把抄本收成 mock_win_types.h 之后，"加字段只改一处"成立了，但**产品
  加字段时 mock 仍需要跟**。这层由两个东西守住：
    ① static_assert：钉住 sizeof 与关键偏移 —— 但产品改布局时它不会自己红（它只钉 mock
       自己的形状）；
    ② 本脚本：把产品 FCB 的**字段名/顺序/类型**与 mock 的逐条比对，产品多一个字段、
       改一个类型、调一次顺序 ⇒ 直接点名。
  用法：python verify/check_mock_types.py [--json]
  退出码：0 = 同构；1 = 漂移；2 = 解析失败（找不到结构）。
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
SRC = REPO / "windows-driver" / "stfs_win.c"
MOCK_TYPES = REPO / "verify" / "mock_win_types.h"

#: 必须与产品逐字段同构的镜像（名字 → 产品文件）
MIRRORED = ["STFS_WIN_FCB"]


def _fields(text: str, tag: str):
    """取 typedef struct <tag> { ... } <tag>; 的 (类型, 名字, 数组后缀) 序列。"""
    # 尾部可能还有别的声明子（`} STFS_WIN_FCB, *PSTFS_WIN_FCB;`）⇒ 允许 tag 之后跟任意声明子
    m = re.search(r"typedef\s+struct\s+" + re.escape(tag) + r"\s*\{(.*?)\}\s*"
                  + re.escape(tag) + r"\b[^;]*;", text, re.S)
    if not m:
        return None
    body = re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S)
    body = re.sub(r"//[^\n]*", "", body)
    out = []
    for decl in body.split(";"):
        decl = " ".join(decl.split())
        if not decl:
            continue
        mm = re.match(r"^(.*?[\s\*])([A-Za-z_]\w*)\s*(\[[^\]]*\])?$", decl)
        if not mm:
            out.append(("<unparsed>", decl, ""))
            continue
        out.append((mm.group(1).strip(), mm.group(2), (mm.group(3) or "").strip()))
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args()

    if not SRC.is_file() or not MOCK_TYPES.is_file():
        print("[FAIL] 缺文件：%s / %s" % (SRC, MOCK_TYPES))
        return 2
    src = SRC.read_text(encoding="utf-8", errors="replace")
    mock = MOCK_TYPES.read_text(encoding="utf-8", errors="replace")

    problems: list[str] = []
    checked = 0
    for tag in MIRRORED:
        real = _fields(src, tag)
        mine = _fields(mock, tag)
        if real is None:
            problems.append("%s：产品里找不到 typedef struct %s（结构被改名/删除？）" % (tag, tag))
            continue
        if mine is None:
            problems.append("%s：mock_win_types.h 里找不到镜像" % tag)
            continue
        checked += 1
        if len(real) != len(mine):
            problems.append("%s：字段数 产品=%d mock=%d（产品加/删字段后 mock 没跟）"
                            % (tag, len(real), len(mine)))
        for i in range(min(len(real), len(mine))):
            if real[i] != mine[i]:
                problems.append("%s：第 %d 个字段不一致 产品=%r mock=%r"
                                % (tag, i + 1, real[i], mine[i]))
                break

    # 漂移锚：静态断言必须真的存在（有人删掉断言就等于把 tripwire 关掉）
    if "_Static_assert(sizeof(STFS_WIN_FCB)" not in mock:
        problems.append("mock_win_types.h 缺 sizeof(STFS_WIN_FCB) 的 static_assert")

    ok = not problems
    for p in problems:
        print("[FAIL] " + p)
    print("SUMMARY mock_types verdict=%s structs=%d fields_checked=%s"
          % ("PASS" if ok else "FAIL", checked,
             sum(len(_fields(mock, t) or []) for t in MIRRORED)))
    if a.json:
        print(json.dumps({"verdict": "PASS" if ok else "FAIL",
                          "problems": problems}, ensure_ascii=False))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
