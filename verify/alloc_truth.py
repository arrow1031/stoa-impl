#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""alloc_truth.py —— 「分配器账目」静态判据（lib-50-60-70 结论 + Lead 2026-11-12 三条裁定）。

要防的错：`free = total_clusters − Σ(alloc_walk 的 cluster_count)` **两个方向都错**
（DELAYED/BAD/保留区无主体 ⇒ 被算空闲；表根/RESERVED 有主体但不可分配），
而 05 适配器把 `aggregates_valid` 全置 0 ⇒ 这式子**连算都算不出来**。

**判据只认事实，不认字面**（Lead 裁定 A/B/C，逐条落进代码）：
① **按调用点判**（裁定 A）：定义与注释不是消费者。**「文件里出现某个词」不是事实，「某处调了它」才是。**
② **只拦推导式**（裁定 B）：`= 0u` 是规定动作（契约：填不出的位置 0 且对应计数置 0）⇒ 放行；
   `= <表达式>`（含 `-`、含别的字段）⇒ 红。否则下一个人会以为"写 0 就是作弊"。
③ **探针是仪器**（裁定 C）：只覆盖 `tools/*_probe.c`，① 不适用、② 仍适用。
   **不许**写成"tools/ 下全部豁免"—— 否则把生产代码挪进 tools/ 就能绕过判据。
④ **计数读取必须与 `aggregates_valid` 同函数共现**（Lead 给的消费侧合法表达）：
   读 `out->free_clusters/used_clusters/total_clusters/delayed_clusters` 的函数必须同函数读 valid。

`incomplete` **不做判据**（Lead 裁定）：语义是"少报"，复用会把正常卷判成坏卷，只作文档纪律。

**方法论（Lead 2026-11-12，写进判据注释以免下一个人重犯）**：
> 判据里凡是按**字符串**（字段名 / 符号名）匹配的地方，都要问一句
> 「**这个名字在这个文件里是不是指同一个东西**」。
今晚四次假红/假绿（`flush_ex` 撞车、`alloc_walk` 语义不同、`free_clusters` 同名不同义、
`total_clusters` 同名不同义）**全部源于此**。本判据的落地方式：
  · ④ 只认 **`stfs_alloc_walk_result_t` 类型的接收者**（先解析声明/形参名，再查 `name.field`/`name->field`）；
  · ① 排除**定义了 `stfs_meta_alloc_walk*` 的文件**（提供者不是消费者），且按**是否定义**判、不按文件名硬编码。
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path
# 临时目录统一走 verify/_tmpdir.py（0700 在受限令牌下不可用；见 verify/check_selftest_tmp.py）
# **自举**（统一写法，2026-11-13 Lead 派单）：`import _tmpdir` 只在"脚本目录恰好在 sys.path[0]"
# 时成立；被 `runpy`/别的包装器从别处调用就会 `ModuleNotFoundError`（drv-win 已经被咬过一次）。
# 这类"只在某种跑法下才炸"的缺陷靠人记不住 ⇒ 由 `check_selftest_tmp.py` 扫全仓强制。
import sys as _sys
import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir

REPO = Path(__file__).resolve().parent.parent
EXEMPT = REPO / "verify" / "alloc-truth-exempt.txt"
SKIP_PARTS = ("build", "zig-cache", ".git", "__pycache__", ".link-smoke", ".coexist")

WALK_NAMES = ("stfs_meta_alloc_walk", "alloc_walk")
COUNT_FIELDS = ("free_clusters", "used_clusters", "total_clusters", "delayed_clusters")
VALID = re.compile(r"\baggregates_valid\b")
ZERO_LIT = re.compile(r"^\s*\(?\s*0[uUlL]*\s*\)?\s*;?\s*$")
SUB_DERIVE = re.compile(r"\btotal_clusters\s*-|(?<![A-Za-z0-9_])-\s*entry_count\b")

PASS = 0
FAIL = 0


def check(cond: bool, label: str, detail: str = "") -> None:
    global PASS, FAIL
    if cond:
        PASS += 1
        print(f"  OK    {label}")
    else:
        FAIL += 1
        print(f"  FAIL  {label}" + (f"  —— {detail}" if detail else ""))


def strip_comments_keep_lines(t: str) -> list[str]:
    """剥注释但**保留行号**（行号也是证据：错行号会把下一个人送错地方）。"""
    out, in_blk = [], False
    for line in t.splitlines():
        buf, j = [], 0
        while j < len(line):
            if in_blk:
                k = line.find("*/", j)
                if k < 0:
                    j = len(line)
                    continue
                in_blk, j = False, k + 2
                continue
            if line.startswith("/*", j):
                k = line.find("*/", j + 2)
                if k < 0:
                    in_blk, j = True, len(line)
                    continue
                j = k + 2
                continue
            if line.startswith("//", j):
                break
            buf.append(line[j])
            j += 1
        out.append("".join(buf))
    return out


def is_definition_or_decl(lines: list[str], i: int) -> bool:
    """这一行是**定义头**或**声明**吗（都不是"调用"）。"""
    s = lines[i].strip()
    if not s:
        return True
    if s.endswith(";"):
        # **调用语句也以 ; 结尾**（`return f(...);` / `x = f(...);`）—— 只有"以类型开头、
        # 且不带 return/赋值/控制流"的才是声明（这条我第一版写错过，自检 ① 当场抓住）。
        if re.search(r"(?<![A-Za-z0-9_])(return|if|while|for|switch)\b|=|\(void\)", s):
            return False
        return True
    if re.match(r"^[A-Za-z_][A-Za-z0-9_ \t\*]*\b[A-Za-z_][A-Za-z0-9_]*\s*\(", s) \
            and "=" not in s.split("(")[0]:
        for k in range(i + 1, min(i + 4, len(lines))):
            if lines[k].strip():
                if lines[k].strip().startswith("{"):
                    return True
                break
        if "{" in s.split(")")[-1]:
            return True
    return False


def call_lines(lines: list[str], names: tuple[str, ...]) -> list[int]:
    """只认**调用**（剥注释后；排除定义头与声明）。"""
    hits = []
    for i, line in enumerate(lines):
        if re.search(r"->alloc_walk\s*\(", line):
            hits.append(i + 1)
            continue
        for nm in names:
            if nm == "alloc_walk":
                continue
            if not re.search(r"(?<![A-Za-z0-9_])" + re.escape(nm) + r"\s*\(", line):
                continue
            if is_definition_or_decl(lines, i):
                continue
            hits.append(i + 1)
            break
    return hits


def functions_of(lines: list[str]) -> list[tuple[int, int]]:
    """按花括号深度切函数体，返回 [(起行, 止行)]（1-based，含端点）。"""
    spans, depth, start = [], 0, None
    for i, line in enumerate(lines, 1):
        opens, closes = line.count("{"), line.count("}")
        if start is None and opens > depth:
            start = i
        depth += opens - closes
        if start is not None and depth <= 0:
            spans.append((start, i))
            start, depth = None, 0
    return spans


def load_exempt(path: Path) -> dict[str, str]:
    out: dict[str, str] = {}
    if not path.exists():
        return out
    for ln in path.read_text(encoding="utf-8", errors="replace").splitlines():
        s = ln.lstrip(chr(0xFEFF)).strip()
        if not s or s.startswith("#"):
            continue
        key, _, reason = s.partition("#")
        out[key.strip()] = reason.strip()
    return out


def is_instrument(rel: str) -> bool:
    """裁定 C：**只有** `tools/*_probe.c` 是仪器。**不许**扩成"tools/ 下全部"。"""
    return rel.startswith("tools/") and rel.endswith("_probe.c")


def _files(root: Path):
    for p in root.rglob("*"):
        if not p.is_file() or p.suffix != ".c":
            continue
        if any(any(s in part for s in SKIP_PARTS) for part in p.parts):
            continue
        rel = p.relative_to(root).as_posix()
        if "/test/" in rel or rel.startswith("test/"):
            continue
        if rel.startswith("70-文件块与分配/") or rel.startswith("fs-api-design/"):
            continue
        yield p

def walk_result_receivers(lines: list[str]) -> set[str]:
    """**按类型**取接收者名（Lead 2026-11-12 裁定）：只认 `stfs_alloc_walk_result_t` 的变量。

    为什么必须按类型（**同名 ≠ 同义**）：`free_clusters` / `total_clusters` / `used_clusters`
    在 **70 的 `stfs_blk_alloc_diag_t`** 与 **API 的 walk result** 里是两个东西 ——
    70 是分配器权威，它自己算 free 是**本职**；按字段名匹配就会把 70 的消费者全判红。
    今晚四次假红/假绿都源于"按字符串匹配却没问这个名字在这里是不是指同一个东西"。
    """
    names: set[str] = set()
    for ln in lines:
        for m in re.finditer(r"\bstfs_alloc_walk_result_t\s*\*?\s*([A-Za-z_][A-Za-z0-9_]*)", ln):
            names.add(m.group(1))
        for m in re.finditer(r"\bconst\s+stfs_alloc_walk_result_t\s*\*\s*([A-Za-z_][A-Za-z0-9_]*)", ln):
            names.add(m.group(1))
    names.discard("t")          # typedef 本身
    return names


def provider_defines_walk(lines: list[str]) -> bool:
    """本文件是否**定义**了 `stfs_meta_alloc_walk*`（提供者不是消费者）。

    按"是否定义了这些符号"判，**不按文件名硬编码**（Lead 裁定）—— 硬编码文件名会在
    下次搬文件时静默失效。
    """
    for i, ln in enumerate(lines):
        if not re.search(r"(?<![A-Za-z0-9_])stfs_meta_alloc_walk[A-Za-z0-9_]*\s*\(", ln):
            continue
        # 注意：这里**不能**用 `is_definition_or_decl()` —— 那个函数对"定义头"也返回 True
        # （它的用途是"判断这行不是调用"）。判断"是不是定义"要单独看：
        # 名字出现 + 不以 `;` 结尾 + 本行或紧随其后的非空行有 `{`。
        if ln.strip().endswith(";"):
            continue                      # 纯声明，不是定义
        if "{" in ln.split(")")[-1]:
            return True
        for k in range(i + 1, min(i + 4, len(lines))):
            if lines[k].strip():
                if lines[k].strip().startswith("{"):
                    return True
                break
    return False


def scan(root: Path, exempt: dict[str, str]) -> dict:
    unpaired, derived, exempted, walk_files = [], [], [], []
    scanned = 0
    for p in _files(root):
        scanned += 1
        rel = p.relative_to(root).as_posix()
        try:
            lines = strip_comments_keep_lines(p.read_text(encoding="utf-8", errors="replace"))
        except OSError:
            continue
        provider = provider_defines_walk(lines)
        receivers = walk_result_receivers(lines)
        spans = functions_of(lines)
        # ① 升到**函数级**：调用 walk 的那个函数，必须同函数内读 aggregates_valid
        cl = call_lines(lines, WALK_NAMES)
        if cl:
            walk_files.append(rel)
            if not provider and not is_instrument(rel):
                for ln_no in cl:
                    span = next(((a, b) for (a, b) in spans if a <= ln_no <= b), None)
                    if span is None:
                        continue
                    body = chr(10).join(lines[span[0] - 1:span[1]])
                    if not VALID.search(body):
                        unpaired.append((f"{rel}（函数体 {span[0]}-{span[1]}）", [f"alloc_walk@{ln_no}"]))
        # ② 推导式（裁定 B：字面量 0 放行）
        for i, line in enumerate(lines, 1):
            hit = None
            if SUB_DERIVE.search(line):
                hit = "拿 total_clusters/entry_count 做减法推 free"
            else:
                m = re.search(r"\bdelayed_clusters\s*=\s*(.+)$", line)
                if m and not ZERO_LIT.match(m.group(1)):
                    hit = "把 delayed_clusters 赋成非零表达式（推 free）"
            if not hit:
                continue
            key = f"{rel}:{i}"
            if key in exempt and exempt[key]:
                exempted.append(f"{key}（豁免：{exempt[key]}）")
                continue
            derived.append((key, hit, line.strip()[:90]))
        # ④ **按类型**判：只查 stfs_alloc_walk_result_t 的接收者（同名 ≠ 同义）
        if receivers:
            pats = [re.compile(r"(?<![A-Za-z0-9_])" + re.escape(n) + r"\s*(?:\.|->)\s*(" +
                               "|".join(COUNT_FIELDS) + r")\b") for n in sorted(receivers)]
            for (a, b) in spans:
                body = chr(10).join(lines[a - 1:b])
                reads = sorted({m.group(1) for pat in pats for m in pat.finditer(body)})
                if reads and not VALID.search(body):
                    unpaired.append((f"{rel}（函数体 {a}-{b}）", reads))
    return {"scanned": scanned, "walk_files": walk_files, "unpaired": unpaired,
            "derived": derived, "exempted": exempted}


def judge(root: Path = REPO, quiet: bool = False) -> int:
    exempt = load_exempt(EXEMPT)
    r = scan(root, exempt)
    if not quiet:
        print("=== 分配器账目判据（调用点共现 + 推导式禁令）===")
        print(f"  扫描 {r['scanned']} 个消费者 .c；含 alloc_walk 调用 {len(r['walk_files'])} 个；"
              f"豁免 {len(r['exempted'])} 条")
    check(not r["unpaired"],
          "①④ 读 alloc_walk / 四个计数的函数必须同函数读 aggregates_valid",
          f"{len(r['unpaired'])} 处：" + "；".join(f"{f}:{x}" for f, x in r["unpaired"][:4]))
    check(not r["derived"],
          "② 不许推导式推 free（字面量 0 放行）",
          f"{len(r['derived'])} 处：" + "；".join(f"{k}（{w}）" for k, w, _ in r["derived"][:4]))
    for f, x in r["unpaired"][:10]:
        print(f"        RED {f} —— 涉及 {x} 但同函数/同文件无 aggregates_valid")
    for k, w, txt in r["derived"][:10]:
        print(f"        RED {k} —— {w} ｜ {txt}")
    for e in r["exempted"][:10]:
        print(f"        --  {e}")
    return 0 if FAIL == 0 else 1


def self_test() -> int:
    """六种形态（裁定 A/B/C + ④）：改坏必须红。"""
    import tempfile
    ok_n, bad_n = 0, 0

    def chk(cond, label, detail=""):
        nonlocal ok_n, bad_n
        if cond:
            ok_n += 1
            print(f"  OK    {label}")
        else:
            bad_n += 1
            print(f"  FAIL  {label}  —— {detail}")

    with _tmpdir.tmpdir() as td:
        # **每个用例独立目录**：夹具互相污染会让"豁免/正例"这类用例假失败
        # （我第一版就踩了：上一用例留下的 total_clusters- 行把豁免用例判红）。
        _n = [0]

        def fresh():
            _n[0] += 1
            root = Path(td) / ("d%d" % _n[0])
            (root / "40-x").mkdir(parents=True)
            (root / "tools").mkdir(parents=True)
            return root

        def w(root, name, text):
            (root / name).write_text(text, encoding="utf-8")

        def one(name, text):
            """每个用例一个独立目录（防夹具互相污染）。"""
            root = fresh()
            w(root, name, text)
            return root

        root = one("40-x/a.c", "stfs_status_t stfs_meta_alloc_walk(stfs_handle_t h)\n{\n  return 0;\n}\n")
        chk(not scan(root, {})["unpaired"], "A 只有定义 ⇒ 不报（定义不是消费者）", "")
        root = one("40-x/a.c", "/* 提到 stfs_meta_alloc_walk( 只是注释 */\nint x;\n")
        chk(not scan(root, {})["unpaired"], "A 注释里提到 ⇒ 不报（剥注释）", "")
        root = one("40-x/a.c", "int f(void)\n{\n  return stfs_meta_alloc_walk(0);\n}\n")
        chk(bool(scan(root, {})["unpaired"]), "① 真调用 + 无 aggregates_valid ⇒ 红", "")
        root = one("40-x/a.c", "void f(void)\n{\n  out->delayed_clusters = 0u;\n}\n")
        chk(not scan(root, {})["derived"], "B 字面量 0 是规定动作 ⇒ 放行", "")
        root = one("40-x/a.c", "void f(void)\n{\n  out->delayed_clusters = req->clusters;\n}\n")
        chk(bool(scan(root, {})["derived"]), "B 赋成表达式 ⇒ 红", "")
        root = one("40-x/a.c", "void f(void)\n{\n  free_c = total_clusters - used;\n}\n")
        chk(bool(scan(root, {})["derived"]), "② total_clusters - … ⇒ 红", "")
        root = one("tools/x_probe.c", "int f(void)\n{\n  return stfs_meta_alloc_walk(0);\n}\n")
        chk(not scan(root, {})["unpaired"], "C tools/*_probe.c 是仪器 ⇒ ① 不适用", "")
        root = one("tools/x_probe.c", "void f(void)\n{\n  free_c = total_clusters - used;\n}\n")
        chk(bool(scan(root, {})["derived"]), "C 仪器**仍然**受 ② 约束", "")
        root = one("tools/prod.c", "int f(void)\n{\n  return stfs_meta_alloc_walk(0);\n}\n")
        chk(any("tools/prod.c" in f for f, _x in scan(root, {})["unpaired"]),
            "C tools/ 下**非** _probe.c 不享受仪器豁免", "")
        # ④ **按类型**判（同名 ≠ 同义）：只有 stfs_alloc_walk_result_t 的接收者才查
        root = one("40-x/b.c",
                   "void f(void)\n{\n  stfs_alloc_walk_result_t ar;\n  use(ar.free_clusters);\n}\n")
        chk(any("b.c" in f for f, _x in scan(root, {})["unpaired"]),
            "④ typed 接收者读 free_clusters 但同函数无 valid ⇒ 红", "")
        root = one("40-x/b.c",
                   "void f(void)\n{\n  stfs_alloc_walk_result_t ar;\n"
                   "  if (!ar.aggregates_valid) return;\n  use(ar.free_clusters);\n}\n")
        chk(not any("b.c" in f for f, _x in scan(root, {})["unpaired"]),
            "④ 同函数读了 valid ⇒ 不报（正例）", "")
        # 同名 ≠ 同义：别的类型的 free_clusters（70 的 diag）一律不查
        root = one("40-x/b.c",
                   "void f(void)\n{\n  stfs_blk_alloc_diag_t dg;\n  use(dg.free_clusters);\n}\n")
        chk(not any("b.c" in f for f, _x in scan(root, {})["unpaired"]),
            "④ 别的类型的 free_clusters（70 diag）⇒ 不查（同名≠同义）", "")
        # ① 提供者不是消费者：本文件定义了 walk ⇒ 不查 ①
        root = one("40-x/p.c",
                   "stfs_status_t stfs_meta_alloc_walk_paged(stfs_handle_t h)\n{\n"
                   "  return stfs_meta_alloc_walk(h);\n}\n")
        chk(not any("p.c" in f for f, _x in scan(root, {})["unpaired"]),
            "① 定义 walk 的文件是**提供者** ⇒ 不查 ①", "")
        root = one("40-x/c.c", "void f(void)\n{\n  free_c = total_clusters - used;\n}\n")
        chk(bool(scan(root, {})["derived"]), "豁免前 ⇒ 红", "")
        chk(not scan(root, {"40-x/c.c:3": "理由：对照基线"})["derived"], "写了理由的豁免 ⇒ 不红", "")
        chk(bool(scan(root, {"40-x/c.c:3": ""})["derived"]), "只写豁免不写理由 ⇒ 仍红", "")
    print(f"  —— alloc_truth 判据自检：通过 {ok_n}，失败 {bad_n}")
    return 0 if bad_n == 0 else 1


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()
    if a.self_test:
        return self_test()
    rc = judge()
    print(f"\n==== alloc_truth：通过 {PASS}，失败 {FAIL} ====")
    return rc


if __name__ == "__main__":
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    sys.exit(main())
