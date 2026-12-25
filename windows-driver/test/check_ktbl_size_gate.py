#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""check_ktbl_size_gate.py — 静态判据：驱动里**不许**再出现「与自身期望精确相等」的
内核子表尺寸判据，且必须留着两条正向锚点（容量入参 / 握手判定）。

为什么要有它：task-188 的根因不是某一行写错，而是**这种写法**本身 ——
`d->ktbl.struct_size != (uint32_t)sizeof(stfs_kernel_v1_t)` 把「库加了成员」与
「库坏了」判成同一件事，而且判到它时越界写已经发生。人能记得住一次，记不住每一代。

两个容易踩的坑（本脚本已处理）：
  ① **注释会命中自己**：注释里为了讲清旧写法，名字必然出现 ⇒ 先剥注释再匹配。
  ② **判据只查不改也不算数**：`--mutate` 把旧写法注回一份临时副本，**必须变红**；
    同时干净副本必须绿（否则"永远红"与"永远绿"一样没用）。

跑法：`python windows-driver/test/check_ktbl_size_gate.py [--mutate]`
"""
import argparse
import re
import sys
import os
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
WD = REPO / "windows-driver"

# 扫描面：驱动自己的源码与头（不含 build/、不含 test/ 的夹具）
SCAN = sorted([p for p in WD.glob("*.c")] + [p for p in WD.glob("*.h")])

# 禁止的形状：把内核子表尺寸与「编译期期望」做相等/不等比较
FORBIDDEN = [
    (re.compile(r"struct_size\s*(==|!=)\s*\(?\s*uint32_t\s*\)?\s*sizeof\s*\(\s*stfs_kernel_v1_t\s*\)"),
     "内核子表尺寸与 sizeof(stfs_kernel_v1_t) 精确比较"),
    (re.compile(r"sizeof\s*\(\s*stfs_kernel_v1_t\s*\)\s*(==|!=)"),
     "sizeof(stfs_kernel_v1_t) 与常量精确比较（静态断言形式也在此列）"),
    (re.compile(r"ktbl\s*\.\s*struct_size\s*(==|!=)"),
     "ktbl.struct_size 与任何期望值精确比较"),
]

# 正向锚点：光删掉旧判据不够，必须真的走了握手
ANCHORS = [
    (re.compile(r"stfs_win_ktbl_judge\s*\(\s*&\s*d->ktbl"),
     "取表后必须调用 stfs_win_ktbl_judge(&d->ktbl, ...) 做三态判定"),
    (re.compile(r"d->ktbl\.struct_size\s*=\s*\(uint32_t\)\s*sizeof\s*\(\s*d->ktbl\s*\)"),
     "调用 kernel() 之前必须把 struct_size 填成自己的容量（容量入参）"),
]


def strip_comments(text: str) -> str:
    out = []
    i, n = 0, len(text)
    state = 0  # 0=code 1=line comment 2=block comment 3=string 4=char
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == 0:
            if c == "/" and nxt == "/":
                state = 1; i += 2; continue
            if c == "/" and nxt == "*":
                state = 2; i += 2; continue
            if c == '"':
                state = 3; out.append(c); i += 1; continue
            if c == "'":
                state = 4; out.append(c); i += 1; continue
            out.append(c); i += 1; continue
        if state == 1:
            if c == "\n":
                state = 0; out.append(c)
            i += 1; continue
        if state == 2:
            if c == "*" and nxt == "/":
                state = 0; i += 2; continue
            if c == "\n":
                out.append(c)
            i += 1; continue
        if state == 3:
            out.append(c)
            if c == "\\" and nxt:
                out.append(nxt); i += 2; continue
            if c == '"':
                state = 0
            i += 1; continue
        if state == 4:
            out.append(c)
            if c == "\\" and nxt:
                out.append(nxt); i += 2; continue
            if c == "'":
                state = 0
            i += 1; continue
    return "".join(out)


def line_of(text: str, pos: int) -> int:
    return text.count("\n", 0, pos) + 1


def scan_file(path: Path):
    raw = path.read_text(encoding="utf-8", errors="replace")
    code = strip_comments(raw)
    problems = []
    for rx, why in FORBIDDEN:
        for m in rx.finditer(code):
            problems.append((path, line_of(code, m.start()), why, m.group(0)))
    return problems, code


def run(scan_root: Path, driver: Path) -> int:
    problems = []
    files = sorted([p for p in scan_root.glob("*.c")] + [p for p in scan_root.glob("*.h")])
    driver_code = None
    for p in files:
        probs, code = scan_file(p)
        problems.extend(probs)
        if p.name == driver.name:
            driver_code = code
    # 正向锚点只在驱动主文件上要求（判定逻辑可以住在头里）
    if driver_code is None:
        print(f"FAIL 找不到驱动主文件 {driver}")
        return 1
    missing = [(why) for rx, why in ANCHORS if not rx.search(driver_code)]

    for path, ln, why, frag in problems:
        # 变异自证时文件在临时目录里（**仓库之外**），`relative_to` 会抛 ValueError ——
        # 判据脚本自己崩掉和"判据红"是两件事，必须分开：能相对就相对，不能就印绝对路径。
        try:
            rel = path.relative_to(REPO)
        except ValueError:
            rel = path
        print(f"FAIL {rel}:{ln}  {why}：{frag.strip()}")
    for why in missing:
        print(f"FAIL {driver.name}  缺正向锚点：{why}")
    if problems or missing:
        return 1
    print(f"PASS  ktbl 尺寸判据静态门禁（{len(files)} 个文件：无精确相等、两条锚点在场）")
    return 0


def mutate_self_test(scan_root: Path, driver: Path) -> int:
    """把旧写法注回一份临时副本 ⇒ 门禁必须变红；干净副本必须绿。

    临时目录走 `verify/_tmpdir.py`（全仓唯一实现）：本机 Low-IL python 的 `tempfile` 用 0700 建目录，
    在受限令牌下连子目录都建不出来（WinError 5）——**门禁会「自己崩」而不是「判红」**，
    而崩掉的门禁看起来像环境问题、被人顺手跳过，等于没接。所以统一走那个文件。
    """
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "verify"))
    import _tmpdir as _td  # noqa: E402  （路径要到运行时才知道）
    try:
        with _td.tmpdir("stfs-ktbl-gate-") as tmp:
            return _mutate_self_test_in(Path(tmp), driver)
    except _td.TmpdirUnavailable as e:
        return _td.report_unavailable("check_ktbl_size_gate --mutate", str(e))


def _mutate_self_test_in(tmp: Path, driver: Path) -> int:
    if True:
        clean = tmp / driver.name
        clean.write_text(driver.read_text(encoding="utf-8", errors="replace"), encoding="utf-8")
        rc_clean = run(tmp, clean)
        mut = tmp / driver.name
        src = mut.read_text(encoding="utf-8", errors="replace")
        needle = "kchk.verdict == STFS_WIN_KTBL_BAD"
        if needle not in src:
            print(f"FAIL 变异自证找不到注入点：{needle}")
            return 1
        mutated = src.replace(
            needle,
            "d->ktbl.struct_size != (uint32_t)sizeof(stfs_kernel_v1_t) || " + needle,
            1)
        mut.write_text(mutated, encoding="utf-8")
        rc_mut = run(tmp, mut)
    ok = (rc_clean == 0 and rc_mut != 0)
    if ok:
        print("PASS  变异自证：干净副本绿、注入旧写法后红")
        return 0
    print(f"FAIL  变异自证不成立（干净 rc={rc_clean} / 变异 rc={rc_mut}）")
    return 1


def main() -> int:
    ap = argparse.ArgumentParser(description="内核子表尺寸判据静态门禁")
    ap.add_argument("--mutate", action="store_true", help="附加变异自证（干净绿 / 注入红）")
    args = ap.parse_args()
    driver = WD / "stfs_win.c"
    rc = run(WD, driver)
    if args.mutate:
        rc |= mutate_self_test(WD, driver)
    return rc


if __name__ == "__main__":
    sys.exit(main())
