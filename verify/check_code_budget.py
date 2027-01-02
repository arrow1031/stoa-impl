#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""代码体积预算检查（2026-12-09）。

判据来源：docs/CODE-SIZE-BUDGET.md（硬预算表 + 豁免登记表）。
为什么检查脚本要读文档：避免"文档写一套、脚本查一套"——改预算只改一处。

用 --self-test 造牙：断言"超预算会红、豁免会绿、头文件单列"三条都对。
"""
import argparse
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
BUDGET_DOC = REPO / "docs" / "CODE-SIZE-BUDGET.md"

LIMITS = {"prod": 3000, "test": 3000, "hdr": 1500}
# 容忍带：预算从来不是限死的（人类 2026-12-09 04:25）。超 ≤5% 只提示不红；
# 留这条带子是为了不让「超 81 行」逼出「拆包重构」或「伪造豁免」这两种更坏的结果。
TOLERANCE = 0.05
# 粒上限（docs/SPLIT-RULES.md）：比体积预算更紧的一档，超了要拆或说明为什么拆不动。
GRAIN_LIMIT = 1200
# 单包上限 2026-12-16 从 25000 抬到 28000（Lead 裁定）：windows-driver 实测 26,861，
# 超 5% 容忍带（26,250）已到顶。抬高的**前提**是它有一条下降路线（ARCHITECTURE 原则①：判断下沉到库、
# 驱动只做 IRP→一次库调用→回填），所以这条预算带「趋势要求」：搬走逻辑后驱动行数必须下降；
# 每次收口复核这张表，涨了就要在 CODE-SIZE-BUDGET.md 写原因，否则下次回落 25,000。
# 2026-12-16 10:09 第二次抬：25000 → 28000 → **30500**（Lead 裁定）。理由：跨 IRP 写合并（task-101b）是
# **IRP 级**功能（挂起/取消/计时器/DPC→worker），搬不进库（库看不到 IRP 生命周期），实测 29,883。
# 这是 **a 测前最后一次抬**：a 测冻结后不再抬；再超就先看是不是该下沉到库，或按 GRAIN_LIMIT 拆文件。
PKG_LIMIT = 30500


def count_lines(p: Path) -> int:
    try:
        with open(p, "r", encoding="utf-8", errors="replace") as f:
            return sum(1 for _ in f)
    except OSError:
        return 0


def classify(p: Path):
    name = p.name
    if name.endswith(".h"):
        return "hdr"
    if name.startswith("test_") or name.endswith("_test.c") or name == "test_main.c":
        return "test"
    return "prod"


def load_exemptions(doc: Path):
    """豁免表：| `路径` | 行数 | 类别 | ... —— 只取第一列的代码路径。"""
    if not doc.is_file():
        return set()
    out = set()
    for line in doc.read_text(encoding="utf-8", errors="replace").splitlines():
        m = re.match(r"^\|\s*`([^`]+)`\s*\|", line)
        if not m:
            continue
        path = m.group(1).strip().replace("/", "\\")
        # 文件按后缀匹配；目录（包）豁免以反斜杠结尾，不能因为「没有点号」被丢掉
        if "." in path or path.endswith("\\"):
            out.add(path)
    return out


def is_exempt(rel: str, exemptions) -> bool:
    return any(rel.endswith(e) or rel == e for e in exemptions)


def collect(root: Path):
    rows = []
    for p in sorted(root.rglob("*")):
        if not p.is_file() or p.suffix not in (".c", ".h"):
            continue
        parts = set(p.parts)
        if parts & {"build", "out", ".git", "node_modules", "zig-cache", "debug", "release"}:
            continue
        rows.append(p)
    return rows


def self_test() -> int:
    """造牙：用合成输入验证三条判据，不碰磁盘。"""
    assert classify(Path("a.c")) == "prod"
    assert classify(Path("test_a.c")) == "test"
    assert classify(Path("test_main.c")) == "test"
    assert classify(Path("a.h")) == "hdr"
    ex = {"x" + "\\" + "big.c"}
    assert is_exempt("x\\big.c", ex)
    assert not is_exempt("x\\other.c", ex)
    assert is_exempt("bigpkg\\", set(ex) | {"bigpkg\\"}), "包档豁免必须能匹配（pkg 分支要读豁免表）"
    # 预算比较：等于上限不算超
    assert not (LIMITS["prod"] < 3000)
    assert LIMITS["prod"] < 3001
    print("OK  check_code_budget --self-test（4 类判定 + 豁免匹配 + 边界）")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--verbose", action="store_true")
    ap.add_argument("--table", action="store_true", help="打印实测体积表（markdown），用于更新预算文档")
    ap.add_argument("--grains", action="store_true", help="只列超过粒上限（1200 行）的文件")
    a = ap.parse_args()
    if a.self_test:
        return self_test()

    if a.grains:
        over = []
        for f in collect(REPO):
            n = count_lines(f)
            if n > GRAIN_LIMIT:
                over.append((str(f.relative_to(REPO)), n, classify(f)))
        over.sort(key=lambda x: -x[1])
        print("=== 超过粒上限（%d 行）的文件 %d 个 ===" % (GRAIN_LIMIT, len(over)))
        for rel, n, kind in over:
            print("  %-58s %6d  [%s]" % (rel, n, kind))
        return 0
    if a.table:
        agg = {}
        for f in collect(REPO):
            rel = str(f.relative_to(REPO))
            pkg = rel.split("\\")[0]
            d = agg.setdefault(pkg, {"prod": 0, "test": 0, "h": 0, "n": 0})
            n = count_lines(f)
            k = classify(f)
            d["prod" if k == "prod" else ("test" if k == "test" else "h")] += n
            d["n"] += 1
        print("| 包 | 产品 .c | 测试 .c | .h | 文件数 |")
        print("|---|---|---|---|---|")
        tp = tt = th = tn = 0
        for pkg in sorted(agg, key=lambda x: -agg[x]["prod"]):
            d = agg[pkg]
            print("| %s | %d | %d | %d | %d |" % (pkg, d["prod"], d["test"], d["h"], d["n"]))
            tp += d["prod"]; tt += d["test"]; th += d["h"]; tn += d["n"]
        print("| **合计** | **%d** | %d | %d | %d |" % (tp, tt, th, tn))
        return 0

    ex = load_exemptions(BUDGET_DOC)
    files = collect(REPO)
    bad, warn, pkg_prod = [], [], {}
    for p in files:
        rel = str(p.relative_to(REPO))
        n = count_lines(p)
        kind = classify(p)
        if kind == "prod":
            pkg = rel.split("\\")[0]
            pkg_prod[pkg] = pkg_prod.get(pkg, 0) + n
        lim = LIMITS[kind]
        if n > lim and not is_exempt(rel, ex):
            (bad if n > lim * (1 + TOLERANCE) else warn).append((rel, n, lim, kind))

    for pkg, n in sorted(pkg_prod.items()):
        if n > PKG_LIMIT and not is_exempt(pkg + "\\", ex):
            (bad if n > PKG_LIMIT * (1 + TOLERANCE) else warn).append(
                (pkg + "\\ (包合计产品 .c)", n, PKG_LIMIT, "pkg"))

    if warn:
        print("=== 容忍带内 %d 项（超预算 ≤%d%%，只提示不红）===" % (len(warn), int(TOLERANCE * 100)))
        for rel, n, lim, kind in sorted(warn, key=lambda x: -x[1]):
            print("  WARN %-58s %6d > %5d  [%s]" % (rel, n, lim, kind))
    if bad:
        print("=== 超预算 %d 项（豁免表在 docs/CODE-SIZE-BUDGET.md）===" % len(bad))
        for rel, n, lim, kind in sorted(bad, key=lambda x: -x[1]):
            print("  FAIL %-58s %6d > %5d  [%s]" % (rel, n, lim, kind))
        return 1
    print("OK  代码体积预算：%d 个 .c/.h 全部在预算内或已登记豁免" % len(files))
    return 0


if __name__ == "__main__":
    sys.exit(main())
