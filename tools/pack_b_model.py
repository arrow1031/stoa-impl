#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""pack_b_model.py — **只读分析用**：由实测单价合成 A / B / 批量收纳三种形态的写与空间。

这不是模拟器（不重放 pack 结构、不实现并入）：它是**纯算术**——
  · 单价来自 tools/pack_cost_probe.py 的实测（probe.jsonl）；
  · 几何/语义常量来自代码（40-元数据引擎/meta.h、file.c 的行号写在 docs 的常量表里）；
  · 合成公式见 docs/PACK-B-COST-2026-12-09.md §2。
脚本先**核对**实测锚点（对不上就大声失败），再打印模型表 —— 数字可逐条复核。

用法：
    python tools/pack_cost_probe.py --work .tmpbuild/packcost
    python tools/pack_b_model.py --probe .tmpbuild/packcost/probe.jsonl
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

# ---- 代码常量（可复核：行号见 docs 常量表）----
C_PACK = 32        # meta.h:1173 STFS_META_PACK_CLUSTERS
ROW_BYTES = 48     # meta.h:1183
ROW_CAP = 82       # meta.h:1188-1192（4 KiB 簇）
SPACE = 32 * 4088  # meta.h:1177-1181（4 KiB 簇 = 130,816 B）
SLOT_AREA = SPACE - 4088                     # 槽区自第 1 簇起
MEMBER_SLOT = 16 + 4000                      # 块头 16 B + 数据 4000 B（gap=0）
MEMBERS_FIT = SLOT_AREA // (MEMBER_SLOT - 1)  # 占位，下面用整除精确算
MEMBERS_FIT = SLOT_AREA // MEMBER_SLOT       # 4000 B 成员一包能装几个

# ---- 实测单价（probe.jsonl 覆盖）----
W_FILE = 13        # 单个 4000 B 文件的普通 close 写次数（10 次里 22/30 步为此值）
C_TXN2 = 5         # 两主体事务（目录块 + 成员档）= 吸收一个成员的换版成本
FIXED = 20         # format 后 16 + mkdir 后 4
DIR_GROWTH_30 = 15 # 30 个条目时目录块链增长出的簇数（125 − 20 − 90）
S_FREE = 3         # 一个自由 4000 B 文件占的簇（数据 1 + 映射 1 + 成员档 1）
S_MEMBER = 1       # 进包后只剩成员档 1 簇（数据 + 映射被释放 ⇒ 每个成员让出 2 簇）


def load(path: Path) -> dict:
    recs = [json.loads(l) for l in path.read_text(encoding="utf-8").splitlines() if l.strip()]
    tot = {r["tag"]: r for r in recs if r.get("op") == "total"}
    one = {r["tag"]: r for r in recs if r.get("op") == "absorb_all"}
    ev = [r for r in recs if r.get("op") == "rebuild" and r["tag"] == "evict"]
    hot = [r for r in recs if r.get("op") == "rebuild" and r["tag"] == "evict_hot"]
    return dict(tot=tot, one=one, ev=ev, hot=hot, recs=recs)


def check(m: dict, key: str, field: str, want: int) -> None:
    got = m["tot"][key][field]
    if got != want:
        raise SystemExit("实测锚点漂了：%s.%s=%s，期望 %s —— 先查探针口径，再信模型" % (key, field, got, want))


def fit_slope(ev: list[dict]) -> tuple[float, float]:
    xs = [r["live"] for r in ev]
    ys = [r["writes"] for r in ev]
    n = len(xs)
    mx, my = sum(xs) / n, sum(ys) / n
    k = sum((x - mx) * (y - my) for x, y in zip(xs, ys)) / sum((x - mx) ** 2 for x in xs)
    return k, my - k * mx


def wr_b(m: int, c1: float) -> int:
    """B：逐个 close 并入已有包（每次整包 CoW 重写 + 所有成员换头）。"""
    w = W_FILE                                  # 第 1 个文件：无候选，普通写
    w += W_FILE + C_PACK + 2 * C_TXN2           # 第 2 个：建包（2 个成员）
    for k in range(3, m + 1):
        w += W_FILE + C_PACK + (k - 1) * c1 + C_TXN2
    return round(w)


def wr_a(m: int) -> int:
    """A（今天）：每 close 只从自由成员组新包 ⇒ 稳定成对 ⇒ 每包 2 个成员。"""
    packs = (m + 1) // 2
    return m * W_FILE + packs * (C_PACK + 2 * C_TXN2)


def sp_a(sp_base: int, m: int) -> int:
    packs = (m + 1) // 2
    return sp_base - 2 * m + packs * C_PACK


def sp_b(m: int, dg: int) -> int:
    return FIXED + dg + m * S_MEMBER + C_PACK


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--probe", default=".tmpbuild/packcost/probe.jsonl")
    a = ap.parse_args()
    m = load(Path(a.probe).resolve())

    # ① 锚点核对（任一漂了就停）
    check(m, "n30_base", "putpat_writes", 435)
    check(m, "n30_base", "used", 125)
    check(m, "n30_packon", "putpat_writes", 1067)
    check(m, "n30_packon", "used", 545)
    check(m, "n4_base", "putpat_writes", 52)
    check(m, "n4_packon", "putpat_writes", 136)
    c1, b0 = fit_slope(m["ev"])
    if abs(c1 - 3.0) > 0.05:
        raise SystemExit("重建斜率漂了：%.3f 写/成员（期望 3.0）" % c1)
    hot = m["hot"][0]

    one30, one4 = m["one"]["oneshot30"], m["one"]["oneshot4"]
    base29 = 435 - W_FILE                     # 29 个文件的基线写（末步恰好 13）
    batch30 = base29 + one30["writes"]        # 先普通写 29 个，再一次性收 30 个
    print("== 实测锚点（probe.jsonl）==")
    print("  30×4000B 基线      : writes=%d used=%d" % (435, 125))
    print("  30×4000B --pack on : writes=%d used=%d" % (1067, 545))
    print("  一次性收纳 30 成员  : op_writes=%d used=%d（+ 其前 29 个基线写 %d ⇒ 合计 %d）"
          % (one30["writes"], one30["used"], base29, batch30))
    print("  一次性收纳 4 成员   : op_writes=%d used=%d" % (one4["writes"], one4["used"]))
    print("  整包重建（5-γ）    : writes = %.0f + %.1f×j（j=活成员数；实测 j=5..30）" % (b0, c1))
    print("  冷却不通过（hot）  : calls=%d cooled=%d hot=%d freed=%d（一个簇都不放）"
          % (hot["pack"]["calls"], hot["pack"]["cooled"], hot["pack"]["hot"], hot["pack"]["freed"]))
    print("  几何：一包 %d 簇 / 载荷 %d B / 槽区 %d B / 4000 B 成员上限 %d 个"
          % (C_PACK, SPACE, SLOT_AREA, MEMBERS_FIT))

    # ② 三种形态
    for m_ in (4, 30):
        dg = DIR_GROWTH_30 if m_ == 30 else 0
        print()
        print("== %d × 4000 B ==" % m_)
        print("  形态 A（今天，成对）: 写 %d / 空间 %d 簇" % (wr_a(m_), sp_a(FIXED + dg + m_ * S_FREE, m_)))
        print("  形态 B（逐 close 并入）: 写 %d / 空间 %d 簇（死包被回收时）" % (wr_b(m_, c1), sp_b(m_, dg)))
        if m_ == 30:
            print("  批量收纳（写后一次收）: 写 %d / 空间 %d 簇" % (batch30, one30["used"]))
            print("  ——B 若死包不归还（hot）: 空间 %d + %d×%d = %d 簇"
                  % (sp_b(30, dg), m_ - 2, C_PACK, sp_b(30, dg) + (m_ - 2) * C_PACK))
        else:
            print("  批量收纳（写后一次收）: 写 %d / 空间 %d 簇" % (4 * W_FILE + one4["writes"] - W_FILE, one4["used"]))
    print()
    print("口径：writes = 设备写次数（每次 1 簇 = 4096 B）；空间 = alloc info 的 used 簇数。")
    print("A 公式：m×W_FILE + ceil(m/2)×(32 + 2×C_TXN2)；B 公式：W_FILE + (2 成员建包) + Σ_{k=3..m}[W_FILE+32+(k−1)×3+5]。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
