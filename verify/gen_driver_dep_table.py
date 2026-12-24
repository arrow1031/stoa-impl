#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""gen_driver_dep_table.py —— 生成 `windows-driver/README.md` §0b 的「驱动依赖面」表。

为什么要有这张表（票 #22 / D10 文档漂移，2026-12-09）：
  2026-11-11 那版 §0b **手抄**了四个数字（`stfs_query_interface` 0 命中 / 6 个包根头 /
  44 个包内符号 / 约 100 个调用点）。B5 收口（2026-11-13）后这些**全部不成立**，
  却一直挂在驱动主 README 的第一屏，还被当成「驱动绕过公开 ABI」的原始依据引用。
  手抄的数字不会自己红 ⇒ 改成从源码现算，并把复核命令写进表里。

判据（三个数，全部现算；**注释与字符串字面量不计**）：
  ① `stfs_query_interface` 的命中点：哪几处是注释、哪几处是真调用；
  ② 落在包/契约目录的 `#include "..."`：几处、各是什么、是否在条件编译里；
  ③ 驱动引用的 `stfs_*` 符号（去重）：多少在 ABI 头（`stfs.h` 及其 include 的
     `stfs_kernel_types.h`）、多少是 A0 集成层公开函数、多少落在**其余包目录**（= 包内）。

用法：
    python verify/gen_driver_dep_table.py            # 就地更新 README 里的生成块
    python verify/gen_driver_dep_table.py --check    # 只比对；README 与源码不一致 ⇒ rc=1
    python verify/gen_driver_dep_table.py --stdout   # 只打印，不动文件

口径边界（如实）：
  · 这是**文本判据**：宏拼出的名字、`-I` 藏起来的头看不见；`#ifdef` 只记「最近一层条件」，
    不做真预处理求值（某条件默认构建到底开不开，仍要人判 —— 表里如实写成「条件 xxx」）。
  · 只判「现在引了什么」，不判「该不该调」：允许面/债务归属归 B5 台账
    （`verify/driver-internal-debt.txt`）与 `verify/driver_no_pkg_includes.py`。
  · **已接门禁**（2026-12-14，`gate_all.py` 第 1 步，`--check` 只校验不写文件）。
    为什么要接：本脚本与 `abi_baseline.py` 是同一个病 —— 「按需检查」等于**没有防线**。
    2026-12-14 实测它在 HEAD 上**红着**（README 块还写着 2026-12-09 的行号 `:3959`，源码已 `:4767`），
    而没有任何一条自动判据会因此红。接法见 `gate_all.py` 里那段的注释（容忍度 = 0）。
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DRV = ROOT / 'windows-driver'
SRC = DRV / 'stfs_win.c'
README = DRV / 'README.md'
BEGIN = '<!-- GEN:driver-dep-surface:begin'
END = '<!-- GEN:driver-dep-surface:end -->'

TOKEN = re.compile(r'\bstfs_[A-Za-z0-9_]+\b')
PKG_DIR = re.compile(r'^(?:[0-9]{2}|[ABD]0)-')
GUARD = re.compile(r'^\s*#\s*(ifdef|ifndef|if)\b\s*(.*)$')
ENDIF = re.compile(r'^\s*#\s*endif\b')

#: 允许面（与 verify/driver_no_pkg_includes.py 的 ALLOW_* 同口径；改一处必须改两处）
ALLOW_DIRS = {
    'fs-api-design': 'ABI 契约',
    'A0-Windows集成层': 'A0 集成层公开头',
    'windows-driver': '驱动自有头',
}
ALLOW_PREFIXES = {('cement', 'include'): '水泥契约'}


def strip_comments(text: str) -> str:
    """抹掉注释与字符串/字符字面量，**保留换行与字符偏移**（行号才能和 grep 对上）。

    为什么必须抹字符串：`"stfs_use"` / `L"stfs_"` 这类字面量不是「引用了符号」，
    数进去就是虚高。旧口径 44 / 59 两个数字的分歧正来自「算不算注释与字面量」。
    """
    out = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ''
        if c == '/' and nxt == '*':
            j = text.find('*/', i + 2)
            j = n if j < 0 else j + 2
            out.append(''.join('\n' if ch == '\n' else ' ' for ch in text[i:j]))
            i = j
        elif c == '/' and nxt == '/':
            j = text.find('\n', i + 2)
            j = n if j < 0 else j
            out.append(' ' * (j - i))
            i = j
        elif c in ('"', "'"):
            quote = c
            j = i + 1
            while j < n and text[j] != quote:
                if text[j] == '\\':
                    j += 1
                j += 1
            j = min(j + 1, n)
            out.append(''.join('\n' if ch == '\n' else ' ' for ch in text[i:j]))
            i = j
        else:
            out.append(c)
            i += 1
    return ''.join(out)


def line_of(text: str, pos: int) -> int:
    return text.count('\n', 0, pos) + 1


def guard_at(src: str) -> dict:
    """每行所在的**最近一层** #if/#ifdef 条件（近似：不做真预处理求值）。"""
    stack = []
    per = {}
    for i, line in enumerate(src.splitlines(), 1):
        m = GUARD.match(line)
        if m:
            cond = m.group(2).strip() or m.group(1)
            per[i] = stack[-1] if stack else None
            stack.append(cond)
            continue
        if ENDIF.match(line):
            if stack:
                stack.pop()
            per[i] = stack[-1] if stack else None
            continue
        per[i] = stack[-1] if stack else None
    return per


def resolve_inc(inc: str, base: Path):
    """把 `#include "..."` 解析成仓库里的真实文件。

    驱动用的头是 `-I` 引的（不在 .c 的同目录）⇒ 前三个基准找不到时按 basename 全仓找，
    **只认唯一命中**：名字撞车（两个同名头）就如实返回 None（记「未解析」，不猜）。
    """
    for cand in (base / inc, DRV / inc, ROOT / inc):
        if cand.is_file():
            return cand
    hits = [p for p in ROOT.rglob(Path(inc).name)
            if p.is_file() and 'build' not in p.parts and 'zig-cache' not in p.parts and '.git' not in p.parts]
    return hits[0] if len(hits) == 1 else None


def inc_kind(path: Path) -> str:
    try:
        parts = path.resolve().relative_to(ROOT).parts
    except ValueError:
        return '仓库外（疑第三方/WDK）'
    if not parts:
        return '未解析'
    if parts[0] in ALLOW_DIRS:
        return ALLOW_DIRS[parts[0]]
    if len(parts) >= 2 and tuple(parts[:2]) in ALLOW_PREFIXES:
        return ALLOW_PREFIXES[tuple(parts[:2])]
    if PKG_DIR.match(parts[0]):
        return '包内头'
    return '仓库内其它目录'


def tokens_of(path: Path) -> set:
    if not path.is_file():
        return set()
    return set(TOKEN.findall(strip_comments(path.read_text(encoding='utf-8', errors='replace'))))


def abi_surface() -> set:
    """ABI 允许面 = stfs.h + 它在引号里 include 的兄弟头（当前是 stfs_kernel_types.h）。"""
    h = ROOT / 'fs-api-design' / 'stfs.h'
    out = tokens_of(h)
    if h.is_file():
        txt = h.read_text(encoding='utf-8', errors='replace')
        for m in re.finditer(r'^\s*#\s*include\s+"([^"]+)"', txt, re.M):
            p = resolve_inc(m.group(1), h.parent)
            if p is not None and inc_kind(p) == 'ABI 契约':
                out |= tokens_of(p)
    return out


def collect() -> dict:
    src = SRC.read_text(encoding='utf-8', errors='replace')
    clean = strip_comments(src)
    per = guard_at(src)

    q_raw = [line_of(src, m.start()) for m in re.finditer(r'\bstfs_query_interface\b', src)]
    q_code = [line_of(clean, m.start()) for m in re.finditer(r'\bstfs_query_interface\b', clean)]
    q_call = [line_of(clean, m.start()) for m in re.finditer(r'\bstfs_query_interface\s*\(', clean)]
    q_comment = [x for x in q_raw if x not in q_code]

    incs = []
    for m in re.finditer(r'^\s*#\s*include\s+"([^"]+)"', src, re.M):
        ln = line_of(src, m.start())
        p = resolve_inc(m.group(1), DRV)
        incs.append({
            'line': ln,
            'name': m.group(1),
            'kind': inc_kind(p) if p is not None else '未解析',
            'guard': per.get(ln),
        })

    syms = sorted(set(TOKEN.findall(clean)))
    abi = abi_surface()
    a0 = set()
    for p in sorted((ROOT / 'A0-Windows集成层').glob('*.h')):
        a0 |= tokens_of(p)
    own = set()
    for p in sorted(DRV.glob('*.h')):
        own |= tokens_of(p)

    in_abi = [s for s in syms if s in abi]
    in_a0 = [s for s in syms if s not in abi and s in a0]
    in_own = [s for s in syms if s not in abi and s not in a0 and s in own]
    rest = [s for s in syms if s not in abi and s not in a0 and s not in own]
    return {
        'q_raw': q_raw, 'q_code': q_code, 'q_call': q_call, 'q_comment': q_comment,
        'per': per,
        'incs': incs,
        'syms': syms, 'in_abi': in_abi, 'in_a0': in_a0, 'in_own': in_own, 'rest': rest,
    }


def _locs(nums) -> str:
    return '、'.join('`:%d`' % x for x in nums)


def render(facts: dict) -> list:
    L = []
    L.append('<!-- GEN:driver-dep-surface:begin —— 由 `verify/gen_driver_dep_table.py` 从源码现算，**勿手改**（改代码后重跑；--check 会红） -->')
    L.append('')
    L.append('| # | 事实 | 实测（`windows-driver/stfs_win.c`；注释与字符串字面量不计） | 复核方式 |')
    L.append('| :-- | :--- | :--- | :--- |')

    q_note = ''
    if len(facts['q_call']) > 1:
        gs = sorted({facts['per'].get(n) for n in facts['q_call'] if facts['per'].get(n)})
        if gs:
            q_note = '；互斥分支（条件 `%s` / 默认支），运行时只走 1 支' % ' / '.join(gs)
        else:
            q_note = '；互斥分支，运行时只走 1 支'
    L.append('| 1 | 公开取表入口 `stfs_query_interface` | 全文 **%d** 处：注释 **%d**（%s）、**真调用 %d**（%s%s） | `git grep -n -w stfs_query_interface -- windows-driver/stfs_win.c` |' % (
        len(facts['q_raw']), len(facts['q_comment']), _locs(facts['q_comment']) or '无',
        len(facts['q_call']), _locs(facts['q_call']) or '无', q_note))

    pkg_hdrs = [i for i in facts['incs'] if i['kind'] != '驱动自有头']
    own_hdrs = [i for i in facts['incs'] if i['kind'] == '驱动自有头']
    parts = []
    for i in pkg_hdrs:
        g = '，条件 `%s`' % i['guard'] if i['guard'] else ''
        parts.append('`:%d` `%s`（%s%s）' % (i['line'], i['name'], i['kind'], g))
    own_txt = ''
    if own_hdrs:
        own_txt = '；另有驱动自有头 %s（不算包/契约头）' % '、'.join('`:%d` `%s`' % (i['line'], i['name']) for i in own_hdrs)
    L.append('| 2 | 包的公开/契约头 include | **%d** 处：%s%s | `python verify/driver_no_pkg_includes.py`（包内头必须 0 处） |' % (
        len(pkg_hdrs), '、'.join(parts) or '无', own_txt))

    rest = facts['rest']
    rest_txt = ''
    if rest:
        rest_txt = '；**不在允许面** %d 个（%s）' % (len(rest), '、'.join('`%s`' % s for s in rest[:12]))
    L.append('| 3 | 引用的 `stfs_*` 符号（去重） | **%d** 个：ABI 头 **%d**、A0 集成层公开函数 **%d**、驱动自有头 **%d**、**包内 %d**%s | `python windows-driver/abi_baseline.py --explain`（绕过公开 ABI 必须 0） |' % (
        len(facts['syms']), len(facts['in_abi']), len(facts['in_a0']), len(facts['in_own']), len(rest), rest_txt))

    L.append('')
    L.append('> 口径：`ABI 头` = `fs-api-design/stfs.h` 及其 include 的 `stfs_kernel_types.h`；`包内` = 落在')
    L.append('> 其余 `NN-*/A0-*/B0-*/D0-*` 包目录里的头（与 `verify/driver_no_pkg_includes.py` 的 ALLOW 口径同一套）。')
    L.append('> `--check` 会拿本节逐字比对源码：表过期 ⇒ rc=1。**已接 `gate_all.py` 第 1 步**，容忍度 0 ——')
    L.append('> 改了 `windows-driver/stfs_win.c` 的行号/引用面却没重跑本脚本，门禁直接红（修法：`python verify/gen_driver_dep_table.py`）。')
    L.append('')
    L.append(END)
    return L


def split_block(text: str):
    lines = text.splitlines(keepends=True)
    bi = ei = None
    for i, l in enumerate(lines):
        if l.lstrip().startswith(BEGIN):
            bi = i
        elif bi is not None and l.strip() == END:
            ei = i
            break
    return lines, bi, ei


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description='生成 windows-driver/README.md §0b 的驱动依赖面表')
    ap.add_argument('--check', action='store_true', help='只比对，不改文件；不一致 ⇒ rc=1')
    ap.add_argument('--stdout', action='store_true', help='只打印生成块，不动文件')
    ap.add_argument('--readme', default=str(README), help='目标 README（默认 windows-driver/README.md）')
    a = ap.parse_args(argv)
    # ★fail-closed（2026-12-14 实测踩到）：`fs-api-design` 是 **submodule**，新开的 `git worktree` 里
    #   默认是空目录 ⇒ `abi_surface()` 读到空集合 ⇒ 55 个符号全掉进「不在允许面」，
    #   而脚本**照样写文件、照样 rc=0**（生成出一张看着像真的、其实全错的表）。
    #   缺 ABI 契约头时整张表的两个桶（ABI 头 / 包内）都失去意义 ⇒ 直接拒绝，不猜。
    if not (ROOT / 'fs-api-design' / 'stfs.h').is_file():
        print('FAIL 找不到 ABI 契约头 `fs-api-design/stfs.h` —— 子模块没初始化？')
        print('     ⇒ 拒绝生成/校验（否则「ABI 头 0 / 不在允许面 N」会被当成事实写进 README）。')
        print('     修法：git submodule update --init fs-api-design')
        return 2
    facts = collect()
    block = render(facts)
    print('驱动依赖面（实算）：query_interface 全文 %d / 真调用 %d；包-契约头 %d；stfs_* 去重 %d（ABI %d / A0 %d / 自有 %d / 其它 %d）' % (
        len(facts['q_raw']), len(facts['q_call']),
        len([i for i in facts['incs'] if i['kind'] != '驱动自有头']),
        len(facts['syms']), len(facts['in_abi']), len(facts['in_a0']), len(facts['in_own']), len(facts['rest'])))
    if a.stdout:
        print('\n'.join(block))
        return 0

    path = Path(a.readme)
    with open(path, 'r', encoding='utf-8', newline='') as f:
        text = f.read()
    eol = '\r\n' if '\r\n' in text else '\n'
    lines, bi, ei = split_block(text)
    if bi is None or ei is None:
        print('FAIL %s 里找不到生成块标记（%s … %s）' % (path.name, BEGIN, END))
        return 2

    now = [l.rstrip('\r\n') for l in lines[bi:ei + 1]]
    if a.check:
        if now == block:
            print('OK   README 生成块与源码一致（%d 行）' % len(block))
            return 0
        print('FAIL README 生成块与源码不一致：')
        for k in range(max(len(now), len(block))):
            old = now[k] if k < len(now) else '<缺行>'
            new = block[k] if k < len(block) else '<多余行>'
            if old != new:
                print('  首处差异（块内第 %d 行）：' % (k + 1))
                print('   README: %s' % old)
                print('   现算  : %s' % new)
                break
        print('  修法：python verify/gen_driver_dep_table.py')
        return 1

    new_text = ''.join(lines[:bi]) + eol.join(block) + eol + ''.join(lines[ei + 1:])
    if new_text != text:
        with open(path, 'w', encoding='utf-8', newline='') as f:
            f.write(new_text)
        print('WROTE %s（块内 %d 行）' % (path, len(block)))
    else:
        print('UNCHANGED %s' % path)
    return 0


if __name__ == '__main__':
    sys.exit(main())
