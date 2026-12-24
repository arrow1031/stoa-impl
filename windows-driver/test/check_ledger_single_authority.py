#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""check_ledger_single_authority.py —— 「总账解析只有一处权威」的静态判据（task-189）。

为什么需要它：认领闸门第三段曾被驱动**手解**一遍（`StfsWinLayoutResolve`：按字节偏移读 104 B
总账记录 + 自带一套 `valid` 与一个独立否决）。它的偏移今天是对的 —— 所以**没有任何编译期
信号**会在布局演进时提醒你：20 侧改 `stfs_disk_layout.h`（新增字段 ⇒ struct_size 112、
簇大小加一档、format_minor 加第 3 个值）时，包 20 会编译期红，驱动只会**静默拒卷**。
这条判据把那次下沉变成机械可查：驱动里再长出「总账字段手解」就红。

判定分两半，缺一不可（只有「禁止」那一半会被「删干净」骗过）：
  · 禁：驱动代码里不许出现总账魔数、不许出现驱动自己的总账布局结构/解析函数、
        不许出现 `104`（B7 之后的记录尺寸）这类「本版写下的值」的等值检查；
  · 要：两层调用必须在位 —— 挂载段 `d->ktbl.ledger_parse(`、闸门段 `kt.ledger_parse(`，
        且闸门否决必须是 `if (lrc != STFS_OK)`（判据来自库返回码，不是驱动自己拼的 valid）。

用法：
    python windows-driver/test/check_ledger_single_authority.py             # 判据（绿/红）
    python windows-driver/test/check_ledger_single_authority.py --explain   # 逐条打印
    python windows-driver/test/check_ledger_single_authority.py --self-test # 先证明判据有牙

有牙证明（--self-test）：三段人造源码 —— 「手解回来了」必须红、「库调用被删了」必须红、
「现在的形状」必须绿。变异自证（把真代码改回去）见
docs/LEDGER-SINGLE-AUTHORITY-2026-12-16.md §4。
"""

import argparse
import pathlib
import re
import sys

SRC = pathlib.Path(__file__).resolve().parents[1] / "stfs_win.c"

# 总账魔数（STFS_LEDGER_MAGIC）。拆开拼，免得本判据自己变成「仓库里还有一处字面量」。
LEDGER_MAGIC = "0x" + "3147444C53465453"

# 禁止出现（只看代码；注释不算 —— 注释里写历史是好事，写「现在的偏移表」才是骗人）
FORBIDDEN = [
    ("ledger-magic", re.compile(LEDGER_MAGIC, re.I),
     "驱动代码里出现总账魔数 ⇒ 又有第二处按魔数判总账"),
    ("layout-type", re.compile(r"\bSTFS_WIN_LAYOUT\b"),
     "驱动自己的总账布局结构（盘上记录的镜像）不允许存在"),
    ("layout-fn", re.compile(r"\bStfsWinLayoutResolve\b"),
     "驱动自己的总账解析函数不允许存在（唯一实现在 20 的 stfs_sp_ledger_from_sector）"),
    ("record-size", re.compile(r"(==\s*104u?\b)|(\bstruct_size\s*==\s*104)"),
     "按 104 判「这是本版写下的记录」 ⇒ B7 之后布局一加字段就静默拒卷"),
]

# 必须出现（正面要求：光靠删是过不了的）
REQUIRED = [
    ("mount-call", re.compile(r"d->ktbl\.ledger_parse\s*\("),
     "挂载段的卷识别必须仍由库的 ledger_parse 给结论"),
    ("claim-call", re.compile(r"kt\.ledger_parse\s*\(\s*&desc"),
     "闸门第三段必须经内核表的 ledger_parse（一次库调用），而不是驱动自己解"),
    ("claim-fn", re.compile(r"StfsWinClaimLedgerParse\s*\("),
     "闸门必须走那个唯一的包装函数"),
    ("claim-veto-by-rc", re.compile(r"if\s*\(\s*lrc\s*!=\s*STFS_OK\s*\)"),
     "闸门的否决必须由**库返回码**决定（不是驱动自己算的 valid）"),
]


def code_lines(text):
    """逐行产出 (行号, 去掉注释后的行)。

    口径与 windows-driver/abi_baseline.py 一致：整行注释（`/*`、`*`、`//` 开头）不算代码；
    这里多做一步 —— 行内成对 `/* ... */` 也抹掉，免得「先写代码再挂个注释」躲过判据。
    """
    for no, line in enumerate(text.split("\n"), 1):
        s = line.strip()
        if s.startswith("*") or s.startswith("/*") or s.startswith("//"):
            continue
        yield no, re.sub(r"/\*.*?\*/", "", line)


def check(text):
    """返回 (violations, missing)，元素都是 (id, 行号或 0, 说明)。"""
    violations = []
    missing = []
    body = list(code_lines(text))
    joined = "\n".join(l for _no, l in body)

    for rid, pat, why in FORBIDDEN:
        for no, line in body:
            if pat.search(line):
                violations.append((rid, no, why))
                break
    for rid, pat, why in REQUIRED:
        if not pat.search(joined):
            missing.append((rid, 0, why))
    return violations, missing


def _example_old():
    """人造「手解回来了」：只取当年那两行的形状。"""
    return "\n".join([
        "typedef struct {",
        "    ULONG valid;",
        "} STFS_WIN_LAYOUT;",
        "static ULONG64 StfsWinLayoutResolve(PDEVICE_OBJECT phys, STFS_WIN_LAYOUT *out)",
        "{",
        "    out->valid = (*(ULONG64 *)sec == " + LEDGER_MAGIC + "ull) ? 1u : 0u;",
        "    return out->secondary_lba;",
        "}",
    ])


def _example_crippled():
    """人造「库调用被删了」：没有任何违禁字面量，但正面要求全缺。"""
    return "\n".join([
        "static stfs_status_t StfsWinClaimLedgerParse(PDEVICE_OBJECT phys)",
        "{",
        "    return STFS_OK;",
        "}",
    ])


def _example_good():
    """人造「现在的形状」（与真源码同形的最小骨架）。"""
    return "\n".join([
        "static stfs_status_t StfsWinClaimLedgerParse(PDEVICE_OBJECT phys, stfs_kernel_ledger_t *out)",
        "{",
        "    return kt.ledger_parse(&desc, out);",
        "}",
        "static ULONG StfsWinClaimGate(PDEVICE_OBJECT phys)",
        "{",
        "    stfs_status_t lrc = StfsWinClaimLedgerParse(phys, &led);",
        "    if (lrc != STFS_OK) { return 3u; }",
        "    rc = d->ktbl.ledger_parse(&desc, &led);",
        "    return 0u;",
        "}",
    ])


def self_test():
    bad = []
    v, _m = check(_example_old())
    ids = {x[0] for x in v}
    ok_old = {"ledger-magic", "layout-type", "layout-fn"} <= ids
    print("[selftest] 手解回来了 ⇒ 判红：%s（命中 %s）" % ("OK" if ok_old else "FAIL", sorted(ids)))
    if not ok_old:
        bad.append("old")
    _v2, m2 = check(_example_crippled())
    ids2 = {x[0] for x in m2}
    ok_crip = {"claim-call", "claim-veto-by-rc", "mount-call"} <= ids2
    print("[selftest] 库调用被删 ⇒ 判红：%s（缺 %s）" % ("OK" if ok_crip else "FAIL", sorted(ids2)))
    if not ok_crip:
        bad.append("crippled")
    v3, m3 = check(_example_good())
    ok_good = (not v3 and not m3)
    print("[selftest] 现在的形状 ⇒ 判绿：%s（违禁 %s / 缺失 %s）"
          % ("OK" if ok_good else "FAIL", [x[0] for x in v3], [x[0] for x in m3]))
    if not ok_good:
        bad.append("good")
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser(description="总账解析单一权威的静态判据")
    ap.add_argument("--explain", action="store_true")
    ap.add_argument("--self-test", dest="selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return self_test()
    if not SRC.exists():
        print("FAIL 找不到 %s" % SRC)
        return 2
    text = SRC.read_text(encoding="utf-8", errors="replace")
    v, m = check(text)
    if a.explain:
        for rid, no, why in v:
            print("  违禁 %-14s :%-6d %s" % (rid, no, why))
        for rid, _no, why in m:
            print("  缺失 %-14s         %s" % (rid, why))
    if v or m:
        print("FAIL 总账解析不是单一权威：违禁 %d 处 / 正面要求缺 %d 条（见 --explain）" % (len(v), len(m)))
        return 1
    print("PASS 总账解析单一权威：驱动零手解（4 条违禁规则全净、4 条正面要求全在位）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
