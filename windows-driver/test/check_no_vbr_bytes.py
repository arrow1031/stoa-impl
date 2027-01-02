#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""check_no_vbr_bytes.py — 静态判据：驱动里**不许**再出现「盘上 VBR 布局」这份知识。

为什么要有它（2026-12-16，驱动薄层化 ①）：
  驱动原本在 5 处自己判「首扇区像不像我们的」——`STFS_WIN_VBR_OEM_OFFSET 3u` +
  `StfsWinOemHint()`（4 字节）/ `StfsWinOemHintStrict()`（8 字节 + 55 AA）。那等于把
  `D0-卷与分区管理/d0_selfdesc.h` 的 `D0_VBR_OFF_*` 抄了第二遍：布局一改，D0 编译期红、
  **驱动不会**，现象是「认盘静默失准」而不是「代码分叉了」。判断现在归 D0
  （`d0_selfdesc.c::d0_selfdesc_vbr_class`），经内核子表成员 `vbr_class` 取用。

两个容易踩的坑（本脚本已处理）：
  ① **注释会命中自己**：注释里为了讲清旧写法，名字必然出现（本文件就写了）⇒ 先剥注释再匹配。
  ② **判据只查不改也不算数**：`--mutate` 把旧写法注回一份临时副本，**必须变红**；
     同时干净副本必须绿（否则「永远红」与「永远绿」一样没用）。

不在扫描面上的东西（写在这里，免得被当成漏判）：
  · **MBR / GPT 的 55 AA**（`StfsWinClaimBasePick` / `StfsWinClaimTableBase` / 盘枚举）：
    那是**平台**分区表结构，不是我们的盘上格式；驱动当然要知道「MBR 签名在哪」。
    本判据只针对 **StFS VBR**（OEM 名字 / 8 字节名 / VBR 自己的签名 + 偏移）。
  · 注释与文档：剥掉后再匹配。

跑法：`python windows-driver/test/check_no_vbr_bytes.py [--mutate]`
"""
import argparse
import pathlib as _pl
import re
import sys
from pathlib import Path

sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "verify"))
import _tmpdir  # noqa: E402 临时目录唯一实现

REPO = Path(__file__).resolve().parents[2]
WD = REPO / "windows-driver"

# 扫描面：驱动自己的源码与头（不含 build/、不含 test/ 的夹具）
SCAN = sorted([p for p in WD.glob("*.c")] + [p for p in WD.glob("*.h")])

# 禁止的形状：StFS VBR 的**布局知识**（偏移 / 名字字面量 / 片内签名配对）
FORBIDDEN = [
    (re.compile(r"STFS_WIN_VBR_OEM"),
     "旧值宏 STFS_WIN_VBR_OEM_OFFSET（VBR OEM 偏移）回潮"),
    (re.compile(r"STFS_WIN_VBR_PARTIAL"),
     "旧 PARTIAL 档回潮（R-05 后 D0 只认 v3 STFSHEAD，无 PARTIAL）"),
    (re.compile(r"StfsWinVbrRejectHint"),
     "旧 RejectHint 包装回潮（PARTIAL 判据已退役，直接用 DefinitelyNot）"),
    (re.compile(r"StfsWinOemHint"),
     "旧判据函数 StfsWinOemHint / StfsWinOemHintStrict 回潮"),
    (re.compile(r'"STFS    "'),
     "旧 v2 8 字节 OEM 名字字面量（R-05 已删；驱动只认 v3 STFSHEAD，经 vbr_class 问 D0）"),
    (re.compile(r"'S'\s*,\s*'T'\s*,\s*'F'\s*,\s*'S'"),
     "4 字节 OEM 名字逐字节比较（同上）"),
    (re.compile(r"D0_VBR_OFF_"),
     "VBR 字段偏移常量（驱动不许命名盘上偏移；归类请用 vbr_class）"),
]

# 正向锚点：光删掉旧判据不够，必须真的在问库
ANCHORS = [
    (re.compile(r"static\s+uint32_t\s+StfsWinVbrClassOf\s*\("),
     "必须存在 StfsWinVbrClassOf()（取表 + 一次库调用）"),
]


def strip_comments(text: str) -> str:
    """剥 // 与 /* */（保留字符串字面量：本判据要抓的就是字面量）。"""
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
            out.append(c)
        elif state == 1:
            if c == "\n":
                state = 0; out.append(c)
        elif state == 2:
            if c == "*" and nxt == "/":
                state = 0; i += 2; continue
        elif state == 3:
            out.append(c)
            if c == "\\":
                if nxt:
                    out.append(nxt); i += 2; continue
            elif c == '"':
                state = 0
        else:
            out.append(c)
            if c == "\\":
                if nxt:
                    out.append(nxt); i += 2; continue
            elif c == "'":
                state = 0
        i += 1
    return "".join(out)


def scan(root: Path, files, verbose: bool = False):
    """返回 (问题列表, 锚点命中数)。root 决定读哪一份源码（变异自证时读临时副本）。"""
    problems = []
    anchors = 0
    for p in files:
        try:
            raw = p.read_text(encoding="utf-8", errors="replace")
        except OSError as e:
            problems.append((p.name, 0, f"读不了：{e}"))
            continue
        code = strip_comments(raw)
        for pat, why in FORBIDDEN:
            for m in pat.finditer(code):
                line = code.count("\n", 0, m.start()) + 1
                problems.append((p.name, line, f"{why}（命中 `{m.group(0)}`）"))
        for pat, why in ANCHORS:
            if pat.search(code):
                anchors += 1
        if verbose:
            print(f"  · {p.name}: {len(code)} B（剥注释后）")
    return problems, anchors


def mutate_copy(src: Path) -> str:
    """把旧写法注回一份副本（**只注回一处**：弱判据函数 + 它的值宏）。"""
    text = src.read_text(encoding="utf-8")
    old = """
#define STFS_WIN_VBR_OEM_OFFSET 3u
static BOOLEAN StfsWinOemHint(const uint8_t *sec, uint32_t bytes)
{
    if (sec == NULL || bytes < (uint32_t)(STFS_WIN_VBR_OEM_OFFSET + 4u)) {
        return FALSE;
    }
    return (sec[3] == (uint8_t)'S' && sec[4] == (uint8_t)'T' &&
            sec[5] == (uint8_t)'F' && sec[6] == (uint8_t)'S') ? TRUE : FALSE;
}
"""
    return text + "\n" + old


def main() -> int:
    ap = argparse.ArgumentParser(description="驱动内不得再出现 StFS VBR 布局知识")
    ap.add_argument("--mutate", action="store_true", help="变异自证：注回旧写法必须变红")
    a = ap.parse_args()

    if not SCAN:
        print("FAIL 扫描面为空（windows-driver/*.c|*.h 一个都没找到）")
        return 2

    problems, anchors = scan(WD, SCAN)
    for name, line, why in problems:
        print(f"VIOLATION {name}:{line}: {why}")
    if anchors < 1:
        print("VIOLATION windows-driver: 缺正向锚点 StfsWinVbrClassOf()（判断必须真的问库）")
    ok = (not problems) and anchors >= 1
    print(f"{'OK' if ok else 'FAIL'} 扫描 {len(SCAN)} 个文件；违规 {len(problems)} 处；正向锚点 {anchors} 个")

    if a.mutate:
        with _tmpdir.tmpdir("stfs-drvchk-") as td:
            mdir = Path(td)
            for p in SCAN:
                body = mutate_copy(p) if p.suffix == ".c" else p.read_text(encoding="utf-8", errors="replace")
                (mdir / p.name).write_text(body, encoding="utf-8")
            mfiles = sorted(mdir.glob("*.c")) + sorted(mdir.glob("*.h"))
            mproblems, manchors = scan(mdir, mfiles)
            red = bool(mproblems) or manchors < 1
            print(f"变异自证：注回旧写法后违规 {len(mproblems)} 处 ⇒ {'RED（预期）' if red else 'GREEN（判据没牙！）'}")
            if not red:
                ok = False
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
