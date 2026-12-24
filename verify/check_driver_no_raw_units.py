#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""check_driver_no_raw_units.py —— 「几何与单位算术归库」的机器判据（驱动侧）。

为什么需要它（2026-12-16 人类裁定）
============================================================================
「事实归库，算数也尽可能归库」—— 因为**运算最容易各处不同**：win 不假思索的 /512、
linux 的 >>9、EFI 的扇区常量、tools 里的 4096，四处都能跑、四处都可能不同；而它们
产生的偏差不会立刻报错，只在很远的边界（跨页/跨簇/末块）以「差一簇」出现。
事实（常量）抄错通常一眼能看出来；**算术抄错要在边界上才暴露**，所以算术也必须收。

判据（两类行，都算）
--------------------
① **单位字面量**（512 / 4096 / 16384 / 65536 / 0xFFFFFFFF）参与算术 ⇒ 红；
   线格式 / OS 形状确实需要写死的地方，**同一行**写
   /＊ unit-literal: <类别> <理由> ＊/ 豁免；类别必须是 os-nav / line-format /
   buffer / policy / diag 之一（一行一理由，便于审）。
② **作用在我们语义字段上的算术** ⇒ 必须 = 0，豁免**不适用**：
   这些标识符一旦与 + - * / % & | ^ << >> 同现，就是在自己算我们的数
   （cluster_size / nclusters / cluster_sectors / payload / spc /
   part_off_lba / max_clusters / sectors）。
   比较符（< > == !=）不计：它们不产生新数值，只用于循环边界与 OS 结构定位；
   与**字面量**的上界比较已经被①覆盖（字面量就在行内）。

口径与边界（诚实写清，免得判据被当成「全绿工具」）
--------------------------------------------------
· 先**剥注释**：注释不是代码；但豁免标记本身写在注释里，故豁免在剥注释前的原文上判。
· 「参与算术」= 字面量左右邻（跳过空格）出现 * / % + - < > = & | ^ 之一。
  这不是完备的表达式分析；它**故意保守**：宁可多报，让人写一行理由。
· 例外：0xFFFFFFFF 作为**哨兵/超时**（无算术邻接）不报 —— 它不是簇数上界。
· 输出：逐条（文件:行 + 函数 + 原文）+ 按函数聚合的条数（判据里可数的进度指标）。

用法
----
    python verify/check_driver_no_raw_units.py                 # 正式判定（门禁用）
    python verify/check_driver_no_raw_units.py --report        # 额外打印按函数聚合
    python verify/check_driver_no_raw_units.py --selftest      # 判据自检（合成夹具，双向）

自检为什么必须有：一个永远绿的判据比没有判据更坏（本仓已吃过「静默假绿」的亏）。
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
DRIVER = REPO / "windows-driver" / "stfs_win.c"

# ── ① 单位字面量 ────────────────────────────────────────────────────────────
UNIT_RE = re.compile(r"(?<![\w.])(512|4096|16384|65536)(?:u|ull|UL|ull)?(?![\w.])"
                     r"|(?<![\w.])0xFFFFFFFF(?![\w.])")
ARITH_NEIGHBOR = set("*/%+-<>=&|^")
EXEMPT_RE = re.compile(r"unit-literal:\s*(os-nav|line-format|buffer|policy|diag)\b"
                       r"[ \t]*([^\s*/][^*/\n]{5,})")

# ── ② 我们语义字段上的算术 ──────────────────────────────────────────────────
SEMANTIC_RE = re.compile(
    r"(?:->\s*(?:cluster_size|nclusters|cluster_sectors|max_clusters)|"
    r"\bd->sectors\b|\bpayload_bytes\b|\bpayload\b|"
    r"\b(?:cluster_sectors|part_off_lba|cs|spc2?)\b(?!\s*->)|"
    r"\bgeo\s*->\s*(?:sector_bytes|cluster_head_bytes|max_clusters|cluster_size))")

# 强制类型转换在「谁被运算」这件事上是噪音：`(uint64_t)d->sectors * 2` 里被乘的是
# `d->sectors`，不是那个转换。先剥掉 casts 再看邻接，才不会被括号骗过去。
CAST_RE = re.compile(
    r"\(\s*(?:const\s+)?(?:u?int(?:8|16|32|64)_t|unsigned(?:\s+\w+)?|signed(?:\s+\w+)?|"
    r"ULONG64|ULONG|LONG64|LONG|ULONGLONG|LONGLONG|DWORD|WORD|BYTE|UCHAR|USHORT|SHORT|CHAR|"
    r"WCHAR|size_t|uintptr_t|INT64|UINT64|UINT32|INT32|UINT8|INT8)\s*\)")

OPERAND_END = set("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_)]")


def _prev_nonspace(line: str, i: int) -> int:
    j = i - 1
    while j >= 0 and line[j] in " \t":
        j -= 1
    return j


def _next_nonspace(line: str, i: int) -> int:
    j = i
    n = len(line)
    while j < n and line[j] in " \t":
        j += 1
    return j


def _binary_arith_at(line: str, opi: int) -> bool:
    """位置 opi 的算符是否为二元算术/位运算（区分一元 *p / &x / -x）。"""
    ch = line[opi]
    if ch not in "+-*/%&|^<>":
        return False
    if ch in "<>" and (opi + 1 >= len(line) or line[opi + 1] != ch):
        return False   # 单个 < > 是比较，不是移位
    if ch in "&|" and opi + 1 < len(line) and line[opi + 1] == ch:
        return False   # && / ||
    j = _prev_nonspace(line, opi)
    if j < 0 or line[j] not in OPERAND_END:
        return False   # 一元
    return True


def _identifier_in_binary_arith(code_line: str) -> bool:
    """本行是否有「我们的语义标识符」直接参与二元算术/位运算。

    判据是**邻接**，不是「同现」：`StfsWinFmtAppendU(dst, at, cap - 1u, d->part_off_lba)`
    里 `cap - 1u` 是 OS 缓冲算术、`d->part_off_lba` 只是被传参 —— 不该红。
    """
    line = CAST_RE.sub(" ", code_line)
    for m in SEMANTIC_RE.finditer(line):
        j = _prev_nonspace(line, m.start())
        if j >= 0 and line[j] in "+-*/%&|^<>" and _binary_arith_at(line, j):
            return True
        k = _next_nonspace(line, m.end())
        if k < len(line) and line[k] in "+-*/%&|^<>":
            if line[k] in "<>":
                if k + 1 < len(line) and line[k + 1] == line[k]:
                    return True
            elif line[k] in "&|":
                if not (k + 1 < len(line) and line[k + 1] == line[k]):
                    return True
            else:
                return True
    return False


def strip_comments(text: str) -> str:
    """去掉 // 与 /* */（保留换行，行号不变）；字符串/字符字面量原样保留。"""
    out = []
    i, n = 0, len(text)
    while i < n:
        ch = text[i]
        if ch == "/" and i + 1 < n and text[i + 1] == "*":
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("\n" * text.count("\n", i, j))
            i = j
        elif ch == "/" and i + 1 < n and text[i + 1] == "/":
            j = text.find("\n", i)
            j = n if j < 0 else j
            i = j
        elif ch in '"\'':
            q = ch
            out.append(ch)
            i += 1
            while i < n:
                if text[i] == "\\":
                    out.append(text[i:i + 2])
                    i += 2
                    continue
                out.append(text[i])
                if text[i] == q:
                    i += 1
                    break
                i += 1
        else:
            out.append(ch)
            i += 1
    return "".join(out)


FUNC_HEAD = re.compile(r"^(?:static\s+)?[A-Za-z_][\w\s\*]*?\b([A-Za-z_]\w*)\s*\([^;]*$")


def _unit_hits(code_line: str) -> list[str]:
    """返回本行**参与算术**的单位字面量（去重）。"""
    found = []
    for m in UNIT_RE.finditer(code_line):
        lit = m.group(0)
        j = m.start() - 1
        while j >= 0 and code_line[j] in " \t":
            j -= 1
        left = code_line[j] if j >= 0 else ""
        k = m.end()
        while k < len(code_line) and code_line[k] in " \t":
            k += 1
        right = code_line[k] if k < len(code_line) else ""
        hit = (left in ARITH_NEIGHBOR) or (right in ARITH_NEIGHBOR)
        # 0xFFFFFFFF 只在**算术**里才算簇数上界；== / != 的等值比较是哨兵判断
        # （超时值、未初始化标记），不是我们的事实。
        if lit == "0xFFFFFFFF" and (left == "=" or right == "="):
            hit = False
        if hit and lit not in found:
            found.append(lit)
    return found

def scan(text: str) -> tuple[list[dict], list[dict]]:
    """返回 (违反①, 违反②)。text 是**原文**（用来读豁免标记与原文输出）。"""
    raw_lines = text.split("\n")
    code_lines = strip_comments(text).split("\n")
    cur = "<file-scope>"
    v1, v2 = [], []
    for i, code in enumerate(code_lines, 1):
        raw = raw_lines[i - 1] if i - 1 < len(raw_lines) else ""
        st = code.strip()
        if st and not code[0].isspace():
            m = FUNC_HEAD.match(st)
            if m and "{" not in st:
                cur = m.group(1)
        if not st:
            continue
        units = _unit_hits(code)
        if units and not EXEMPT_RE.search(raw):
            v1.append({"line": i, "func": cur, "what": ", ".join(units), "text": st[:160]})
        # ①与②**互相独立**：一行可以同时犯两样（例如 cs / 512u）。豁免只对①有效；
        # 「在我们自己的字段上做算术」永远红。
        if _identifier_in_binary_arith(code):
            v2.append({"line": i, "func": cur, "what": "语义字段算术", "text": st[:160]})
    return v1, v2

def report(v1: list[dict], v2: list[dict], by_func: bool) -> None:
    print("== ① 单位字面量参与算术（应为 0；线格式/OS 形状请写 unit-literal: <类别> <理由>）")
    for v in v1:
        print("  RED  %s:%d  [%s]  %s  <<< %s" % (DRIVER.name, v["line"], v["func"], v["what"], v["text"]))
    print("== ② 我们语义字段上的算术（必须 = 0，豁免不适用）")
    for v in v2:
        print("  RED  %s:%d  [%s]  %s" % (DRIVER.name, v["line"], v["func"], v["text"]))
    if by_func:
        agg: dict[str, int] = {}
        for v in v1 + v2:
            agg[v["func"]] = agg.get(v["func"], 0) + 1
        print("== 按入口聚合（单位算术/策略判断条数；目标 0）")
        for k, n in sorted(agg.items(), key=lambda kv: -kv[1]):
            print("  %-40s %d" % (k, n))


def selftest() -> int:
    """合成夹具：正例必须被抓、负例必须不误报、豁免类别必须合法。"""
    pos = '\n'.join([
        "static void F(void) {",
        "    uint64_t a = n / 512u;                       /* 正例①：裸单位除法 */",
        "    uint64_t b = lba * 512ull;                   /* 正例①：裸单位乘法 */",
        "    uint32_t c = cs / 512u;                      /* 正例①+②：单位+语义字段 */",
        "    uint32_t spc = d->cluster_size / 512u;       /* 正例② */",
        "    uint8_t buf[512];                            /* 正例①：数组维度（也要理由） */",
        "    if (cs == 4096u) { c = 1u; }                 /* 正例①：与字面量比较 */",
        "}",
        "static void G(void) {",
        "    uint64_t t = payload - 8u;                   /* 正例②：载荷算术 */",
        "    a += (uint64_t)seg->sectors / spc;           /* 正例②：搬回去的 14 行 */",
        "}",
    ])
    neg = '\n'.join([
        "static void H(void) {",
        "    uint8_t vbr[STFS_SECTOR_BYTES];              /* 负例①：契约宏，不是字面量 */",
        "    uint64_t n = geo->clusters_from_segments(seg, 1u, cs, 0u, &out); /* 负例② */",
        "    if (v == 0xFFFFFFFF) { x = 1; }              /* 负例③：哨兵，无算术邻接 */",
        "    for (c = 0u; c < d->alloc.nclusters; c++) { } /* 负例④：循环边界（比较符） */",
        "}",
    ])
    ok = True
    v1, v2 = scan(pos)
    if len(v1) < 5:
        print("  FAIL 正例① 抓得不够：%d（期望 >=5）" % len(v1)); ok = False
    if len(v2) < 3:
        print("  FAIL 正例② 抓得不够：%d（期望 >=3）" % len(v2)); ok = False
    v1n, v2n = scan(neg)
    if v1n:
        print("  FAIL 负例被误报①：%s" % v1n); ok = False
    if v2n:
        print("  FAIL 负例被误报②：%s" % v2n); ok = False
    exempt_line = ('    uint64_t b = 0xFFFFFFFFull / 512ull;         '
                   '/* unit-literal: line-format ledger 固定 LBA */')
    v1e, _ = scan("static void I(void) {\n" + exempt_line + "\n}\n")
    if v1e:
        print("  FAIL 带理由的豁免仍被判红：%s" % v1e); ok = False
    bad_reason = ('    uint64_t b = 0xFFFFFFFFull / 512ull;         '
                  '/* unit-literal: 随便写 */')
    v1b, _ = scan("static void J(void) {\n" + bad_reason + "\n}\n")
    if not v1b:
        print("  FAIL 豁免类别不合法时没有判红"); ok = False
    print("  %s 自检：%s" % ("OK  " if ok else "FAIL",
                            "判据有牙（正例必红 / 负例不误报 / 豁免需类别）" if ok else "见上"))
    return 0 if ok else 1


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--selftest", action="store_true")
    ap.add_argument("--report", action="store_true")
    ap.add_argument("--file", default=str(DRIVER))
    args = ap.parse_args()
    if args.selftest:
        return selftest()
    p = Path(args.file)
    if not p.is_file():
        print("RED  找不到驱动源：%s" % p)
        return 1
    v1, v2 = scan(p.read_text(encoding="utf-8", errors="replace"))
    report(v1, v2, args.report)
    total = len(v1) + len(v2)
    print("== 合计：① %d 条  ② %d 条  总 %d 条" % (len(v1), len(v2), total))
    if total:
        print("判定：红（几何/单位算术仍在驱动里；逐条改问 geo_ops 或写一行理由）")
        return 1
    print("判定：绿（驱动里没有单位字面量算术，也没有我们语义字段上的算术）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
