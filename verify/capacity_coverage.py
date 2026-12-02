#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""capacity_coverage.py — 容量上限“有没有被测到”的持续护栏（只读扫描）。

为什么需要（2026-11-09 真盘事故）：STFS_META_MAP_MAX_RUNS(128) 的段边界在全仓没有任何
>4 MiB 单文件用例 ⇒ 128 段之后的路径从未执行，直到真盘写 64 MB 第一次跑到就崩。
“以前没问题” = “从来没测到那个尺寸”。

本脚本把一次性的审计变成**每次都能看见**的事实：
  1. 扫出各包的容量/上限类常量（MAX / CAP / LIMIT / DEPTH / SEGS / RUNS / CHAIN / SLOTS …）；
  2. 看每个常量在**该包的测试源**里是否出现过（出现过只说明“被提及”，不等于“打到上限”，
     所以输出里分两列：测试提及 / 档位待人工确认）；
  3. 零引用的常量单独列「uncovered-candidate」——那就是从没被执行过的代码路径。

用法：
    python verify/capacity_coverage.py            # 只打印表格
    python verify/capacity_coverage.py --strict   # 有零引用就非零退出（未来接门禁用）
    python verify/capacity_coverage.py --md       # 输出 markdown 表
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
PKG_DIR_RE = re.compile(r"^([0-9]{2}|[A-Z]0)-")
CONST_RE = re.compile(
    r"#define\s+(STFS_[A-Z0-9_]*(?:MAX|CAP|LIMIT|DEPTH|SEGS|RUNS|CHAIN|BLOCKS|ENTRIES|SLOTS)[A-Z0-9_]*)\s+"
    r"\(?([0-9]+)u?\)?")


def packages():
    return sorted(p for p in REPO.iterdir() if p.is_dir() and PKG_DIR_RE.match(p.name))


def collect(pkg: Path):
    consts = {}
    for h in list(pkg.glob("*.h")) + list(pkg.glob("include/*.h")):
        try:
            text = h.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        for m in CONST_RE.finditer(text):
            consts.setdefault(m.group(1), (m.group(2), h.name))
    test_text = ""
    tdir = pkg / "test"
    if tdir.is_dir():
        for t in tdir.glob("*.c"):
            try:
                test_text += t.read_text(encoding="utf-8", errors="replace")
            except OSError:
                pass
    return consts, test_text


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--strict", action="store_true", help="有零引用常量则非零退出")
    ap.add_argument("--md", action="store_true", help="输出 markdown 表")
    a = ap.parse_args()

    rows, zero = [], []
    for pkg in packages():
        consts, ttext = collect(pkg)
        for name, (val, where) in sorted(consts.items()):
            n = ttext.count(name)
            rows.append((pkg.name, name, val, where, n))
            if n == 0:
                zero.append((pkg.name, name, val, where))

    if a.md:
        print("| 常量 | 包 | 值 | 头文件 | 测试提及次数 | 档位 |")
        print("|---|---|---|---|---|---|")
        for pkg, name, val, where, n in rows:
            print("| %s | %s | %s | %s | %d | %s |"
                  % (name, pkg, val, where, n, "**uncovered-candidate**" if n == 0 else "待人工确认"))
    else:
        print("容量上限常量扫描（测试提及次数 = 0 即从未被执行过的候选）")
        for pkg, name, val, where, n in rows:
            flag = "  <-- 零引用" if n == 0 else ""
            print("  %-22s %-38s = %-8s (%s) tests=%d%s" % (pkg, name, val, where, n, flag))

    print("\n合计 %d 个常量，其中零引用（uncovered-candidate）%d 个" % (len(rows), len(zero)))
    if zero:
        print("零引用清单：")
        for pkg, name, val, where in zero:
            print("  - %s / %s = %s（%s）" % (pkg, name, val, where))
    return (1 if (a.strict and zero) else 0)


if __name__ == "__main__":
    sys.exit(main())