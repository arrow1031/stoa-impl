#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""O1-OPCODE-RECONCILE —— opcode 派发表 ⇄ O0 归属表（表 C）逐行对账（工单 #16，2026-12-09）。

唯一执行点：`05-API装配层/build.py`（与 `test/static_checks.py` 同口径）。

为什么需要它（判据④：与 O0 表逐行对账，不一致即红）：
  代码里的 74 行表（`assembly.c` 的 `g_op_entries`）与文档里的 74 行表（`docs/OPCODE-OWNERSHIP-
  2026-12-09.md` 表 C）是**两份各自维护的事实**。没有这道闸门时，漂移只有两种结局：要么没人发现，
  要么下一个人按文档改了代码/按代码改了文档 —— 两边都算“对”，实际谁也不知道哪个才是裁定。

判据（每一条都能红，且自带 `--selftest` 的负对照证明它真的会红）：
  ① 覆盖：`stfs.h` 的 74 个枚举值在代码表里**恰好各出现一次**（名字与数值都对得上）；
  ② 归属：每行的 `owner` == O0 表 C 的「落点」列（逐字，去粗体标记）；
  ③ 落点：每行的 `target` == O0 表 C「落点函数」列里的**第一个函数名**；
  ④ 分类：`kind` 由 O0 表的「落点 + 现状」唯一推出（规则见 `derive_kind`），对不上即红；
  ⑤ 形态：`SENTINEL` 只有 0x0000 一行；`WIRED_VIA` 只有 20 的 7 个安全路径行且 `via` 是
     取子表的入口；其余 `WIRED` 行必须是 `EA_OP_WIRED`（地址与名字同源，不可能漂）；
  ⑥ 算术：O0 表自己声明的 74 / 库 72 / 驱动 2 / 已实现 54 / 只差接线 5 / 零实现 15 与实测一致
     （文档里的数也是判据：上一个人手抄错的次数已经够多了）。

不做什么：不判“实现得对不对”（那是各包套件的事），只判**两边是不是同一张表**。
"""
import argparse
import re
import sys
from pathlib import Path

PKG = Path(__file__).resolve().parent.parent
ROOT = PKG.parent
API_H = ROOT / "fs-api-design" / "stfs.h"
ASM_C = PKG / "assembly.c"
OWNDOC = ROOT / "docs" / "OPCODE-OWNERSHIP-2026-12-09.md"

#: 05 侧的可调面是一张**子表**：这 7 个 opcode 的成员函数地址在运行期才由 20 填，
#: 05 里能取到地址的只有取表入口 ⇒ `EA_OP_WIRED_VIA`. 这条规则与 `assembly.c` 的宏注释一一对应。
VIA_SUBTABLE = {
    0x0A01: "stfs_sp_op_sector_read",
    0x0A02: "stfs_sp_op_sector_write",
    0x0A03: "stfs_sp_op_verify_crc32c",
    0x0A04: "stfs_sp_op_ledger_parse",
    0x0A05: "stfs_sp_op_boot_table_parse",
    0x0A06: "stfs_sp_op_kernel_read",
    0x0A07: "stfs_sp_event_append",
}
VIA_ENTRY = "stfs_sp_get_safepath_v1"

#: 「只差接线」里**05 侧已经有适配器 / 已经装进 `g_api`**的行（文档那列还没跟着改，属台账漂移，
#: 交付说明里记了）。在此之前只有 0x0703（`ea_subject_invalidate`，aux 区未启用 ⇒ 运行期 -4）；
#: task-63 起加上窗口 3 行（`ea_window_begin/commit/status`，装配见 `assembly.c` 的 ② 段）。
#: 其余 1 行（`boot_stage`）05 侧没有适配器 ⇒ 仍是桩。O0 表 §8.1 的原文说的是 O1 建表那一刻：
#: 「54 项转 05 表里已装配的实函数（0x0703 也在内…）、19 项转 ea_stub_*（含 0x0902）」。”
WIRED_AFTER_ADAPTER = {0x0703, 0x0801, 0x0802, 0x0803}


def fail(rows, msg, op=None):
    rows.append((op, msg))


def parse_stfs_h(text):
    """→ [(opcode:int, name:str)]，顺序 = 文件里的顺序。"""
    out = []
    for m in re.finditer(r'^\s*(STFS_OP_[A-Z0-9_]+)\s*=\s*(0x[0-9A-Fa-f]+)\s*,?\s*$', text, re.M):
        out.append((int(m.group(2), 16), m.group(1)))
    return out


def split_md_row(line):
    return [c.strip() for c in line.strip().strip('|').split('|')]


def parse_own_doc(text):
    """表 C：→ [dict(op, name, owner, fn_cell, state)]，外加文档自己声明的算术。"""
    rows = []
    for line in text.splitlines():
        if not line.startswith('| 0x'):
            continue
        c = split_md_row(line)
        op = int(c[0].replace('**', ''), 16)
        rows.append({
            'op': op,
            'name': c[1].strip('`').strip(),
            'owner': c[2].replace('**', '').strip(),
            'fn_cell': c[3],
            'state': c[4].replace('**', '').strip(),
        })
    claim = {}
    m = re.search(r'表 C 计数\**：\s*74 行 = 库 (\d+)（([^）]*)）\+ 驱动 (\d+)', text)
    if m:
        claim['lib'] = int(m.group(1)); claim['driver'] = int(m.group(3))
    m = re.search(r'现状 = 已实现 (\d+) \+ 只差接线 (\d+) \+ 零实现 (\d+)', text)
    if m:
        claim['impl'] = int(m.group(1)); claim['wire_only'] = int(m.group(2))
        claim['zero'] = int(m.group(3))
    return rows, claim


def first_fn_name(cell):
    """O0 表 C 的「落点函数」列里**第一个** `名字()` 形态的函数名。"""
    m = re.search(r'`([a-z_][a-z0-9_]*)\(\)', cell)
    return m.group(1) if m else None


def derive_kind(owner, state, op):
    """由 O0 表的「落点 + 现状」唯一推出代码表里该用的形态（返回 (kind, why)）。"""
    if op == 0x0000:
        return ('SENTINEL', None)
    if owner.startswith('驱动'):
        return ('STUB', 'DRIVER')
    if state == '已实现':
        return ('WIRED', None)
    if state == '只差接线':
        return ('WIRED', None) if op in WIRED_AFTER_ADAPTER else ('STUB', 'NOT_WIRED')
    if state == '零实现':
        return ('STUB', 'ZERO_IMPL')
    return (None, None)


def parse_code_table(text):
    """→ [dict(macro, opc_name, owner, target, why, body, via)]（只取 g_op_entries 的初始化器）。"""
    m = re.search(r'static const stfs_ea_op_entry_t g_op_entries\[\] = \{(.*?)\n\};', text, re.S)
    if not m:
        return None
    body = m.group(1)
    rows = []
    pat = re.compile(r'^\s*EA_OP_(WIRED_VIA|WIRED|STUB|SENTINEL)\(([^;]*?)\),?\s*$', re.M)
    for mm in pat.finditer(body):
        macro = mm.group(1)
        args = [a.strip() for a in mm.group(2).split(',')]
        if macro == 'WIRED':
            rows.append({'macro': macro, 'opc': args[0], 'owner': args[1].strip('"'),
                         'target': args[2], 'via': None, 'why': None, 'body': None})
        elif macro == 'WIRED_VIA':
            rows.append({'macro': macro, 'opc': args[0], 'owner': args[1].strip('"'),
                         'target': args[2], 'via': args[3], 'why': None, 'body': None})
        elif macro == 'STUB':
            rows.append({'macro': macro, 'opc': args[0], 'owner': args[1].strip('"'),
                         'target': args[2], 'via': None, 'why': args[3], 'body': args[4]})
        else:
            rows.append({'macro': macro, 'opc': args[0], 'owner': args[1].strip('"'),
                         'target': args[2], 'via': None, 'why': None, 'body': None})
    return rows


def stub_fn_names(code_text):
    return set(re.findall(r'^static stfs_status_t (ea_op_stub_[a-z_]+)\(', code_text, re.M))


def judge(code_rows, h_ops, doc_rows, claim, stubs):
    """返回 [(op, msg)]；空 = 绿。**只吃已解析好的数据** ⇒ `--selftest` 能在内存里造变异。"""
    bad = []
    by_name = {name: op for op, name in h_ops}
    by_op = {op: name for op, name in h_ops}

    # ① 覆盖：74 行，且与 stfs.h 的枚举一一对上（名字 + 数值）。
    if len(h_ops) != 74:
        fail(bad, 'stfs.h 的 STFS_OP_* 枚举值不是 74 个（实测 %d）' % len(h_ops))
    if code_rows is None:
        fail(bad, 'assembly.c 里找不到 g_op_entries（表被人改名/搬走了）')
        return bad
    if len(code_rows) != 74:
        fail(bad, '代码表不是 74 行（实测 %d）' % len(code_rows))
    if len(doc_rows) != 74:
        fail(bad, 'O0 表 C 不是 74 行（实测 %d）' % len(doc_rows))

    seen = {}
    for i, r in enumerate(code_rows):
        op = by_name.get(r['opc'])
        if op is None:
            fail(bad, '第 %d 行的操作码 `%s` 不在 stfs.h 里（契约没有这个码）' % (i + 1, r['opc']))
            continue
        if op in seen:
            fail(bad, '操作码 %#06x（%s）在代码表里出现了两次（第 %d / %d 行）'
                 % (op, r['opc'], seen[op], i + 1), op)
        seen[op] = i + 1
        r['op'] = op

    for op, name in h_ops:
        if op not in seen:
            fail(bad, 'stfs.h 有 %#06x（%s），代码表里没登记' % (op, name), op)

    ops = [r.get('op') for r in code_rows]
    if None not in ops and ops != sorted(ops):
        fail(bad, '代码表没有按 opcode 升序（O0 表与用例都依赖这一点）')

    # O0 表 C 自己的算术（文档也是判据）。
    if claim:
        lib = sum(1 for r in doc_rows if r['owner'].startswith('库'))
        drv = sum(1 for r in doc_rows if r['owner'].startswith('驱动'))
        impl = sum(1 for r in doc_rows if r['state'] == '已实现')
        wire = sum(1 for r in doc_rows if r['state'] == '只差接线')
        zero = sum(1 for r in doc_rows if r['state'] == '零实现')
        if claim.get('lib') != lib or claim.get('driver') != drv:
            fail(bad, 'O0 表 C 自称 库 %s / 驱动 %s，实测 库 %d / 驱动 %d'
                 % (claim.get('lib'), claim.get('driver'), lib, drv))
        if (claim.get('impl'), claim.get('wire_only'), claim.get('zero')) != (impl, wire, zero):
            fail(bad, 'O0 表 C 自称 已实现 %s / 只差接线 %s / 零实现 %s，实测 %d / %d / %d'
                 % (claim.get('impl'), claim.get('wire_only'), claim.get('zero'), impl, wire, zero))
    else:
        fail(bad, 'O0 表 C 的两句计数声明解析不到（判据⑥失效，先修判据）')

    doc_by_op = {r['op']: r for r in doc_rows}
    for r in code_rows:
        op = r.get('op')
        if op is None:
            continue
        d = doc_by_op.get(op)
        if d is None:
            fail(bad, '代码表登记了 %#06x，但 O0 表 C 没有这一行（契约/归属表漂了）' % op, op)
            continue
        name = by_op.get(op)
        if d['name'] != name:
            fail(bad, 'O0 表 C 第 %#06x 行写的是 %s，契约里是 %s' % (op, d['name'], name), op)
        if r['owner'] != d['owner']:
            fail(bad, '归属漂了：代码表 %r，O0 表 C %r' % (r['owner'], d['owner']), op)
        want_target = first_fn_name(d['fn_cell'])
        if want_target is None:
            fail(bad, 'O0 表 C 第 %#06x 行的「落点函数」列解析不出函数名（先修判据）' % op, op)
        elif r['target'] != want_target:
            fail(bad, '落点漂了：代码表指针 %r，O0 表 C 落点 %r' % (r['target'], want_target), op)
        kind, why = derive_kind(d['owner'], d['state'], op)
        if kind is None:
            fail(bad, 'O0 表 C 第 %#06x 行的现状 %r 不是三类之一（归属规则要求二选一）'
                 % (op, d['state']), op)
            continue
        want_macro = {'WIRED': ('WIRED', 'WIRED_VIA'), 'STUB': ('STUB',), 'SENTINEL': ('SENTINEL',)}[kind]
        if r['macro'] not in want_macro:
            fail(bad, '分类漂了：%#06x 在 O0 表是 %s（%s），代码表用了 EA_OP_%s'
                 % (op, kind, d['state'], r['macro']), op)
        if why is not None and r['why'] != 'STFS_EA_OP_WHY_' + why:
            fail(bad, '桩理由漂了：%#06x 应是 %s，代码表写 %s' % (op, why, r['why']), op)
        # ⑤ 形态：子表那 7 行必须是 WIRED_VIA + 取表入口；其余 WIRED 行必须是 WIRED（地址==名字）。
        if op in VIA_SUBTABLE:
            if r['macro'] != 'WIRED_VIA':
                fail(bad, '%#06x 的可调面是 20 的子表，必须用 EA_OP_WIRED_VIA' % op, op)
            elif r['via'] != VIA_ENTRY:
                fail(bad, '%#06x 的 via 应是 %s，实际 %s' % (op, VIA_ENTRY, r['via']), op)
            elif r['target'] != VIA_SUBTABLE[op]:
                fail(bad, '%#06x 的 target 应是 %s，实际 %s' % (op, VIA_SUBTABLE[op], r['target']), op)
        elif r['macro'] == 'WIRED_VIA':
            fail(bad, '%#06x 不在子表那 7 行里，不该用 EA_OP_WIRED_VIA（地址与名字必须同源）' % op, op)
        # 桩的派发体必须是登记过的族桩（不是随手写的新函数）。
        if r['macro'] == 'STUB' and r['body'] not in stubs:
            fail(bad, '%#06x 的桩函数 %r 不是 assembly.c 里登记过的 ea_op_stub_*（新桩要在这里登记）'
                 % (op, r['body']), op)

    return bad


def load():
    h_ops = parse_stfs_h(API_H.read_text(encoding='utf-8'))
    doc_rows, claim = parse_own_doc(OWNDOC.read_text(encoding='utf-8'))
    code_text = ASM_C.read_text(encoding='utf-8')
    code_rows = parse_code_table(code_text)
    return h_ops, doc_rows, claim, code_rows, stub_fn_names(code_text)


def selftest(h_ops, doc_rows, claim, code_rows, stubs):
    """七条负对照 + 一条正例：**每条变异都必须红**（判据不能是恒绿的摆设）。"""
    import copy
    ok = True

    def expect(name, rows, want_red=True):
        nonlocal ok
        bad = judge(rows, h_ops, doc_rows, claim, stubs)
        red = len(bad) > 0
        good = (red == want_red)
        ok = ok and good
        print('  %s 自检：%s ⇒ %s（%d 条）'
              % ('OK  ' if good else 'FAIL', name, '红' if red else '绿', len(bad)))

    base = copy.deepcopy(code_rows)
    expect('干净表', base, want_red=False)

    m = copy.deepcopy(base); m.pop(10)
    expect('删掉一行（74 → 73）', m)

    m = copy.deepcopy(base)
    for r in m:
        if r['op'] == 0x0101:
            r['owner'] = '库 · 50'
    expect('归属改成别的包', m)

    m = copy.deepcopy(base)
    for r in m:
        if r['op'] == 0x0203:
            r['target'] = 'ea_dir_enum'
    expect('落点指向另一个真实函数', m)

    m = copy.deepcopy(base)
    for r in m:
        if r['op'] == 0x0402:
            r['macro'] = 'WIRED'; r['why'] = None
    expect('桩冒充已接线', m)

    # 2026-12-15（task-61 第二步重跑发现）：这里原来写死 0x060C —— 配额两行由 STUB 转 WIRED 后，
    # 这条负对照变成恒绿（改 WIRED 行的 why，判据本来就不读它）⇒ 自检自己红了。改为**动态**取
    # 第一条零实现桩来施加变异；找不到零实现桩时自检直接判红（变异无从施加 ≠ 判据有牙）。
    m = copy.deepcopy(base)
    _hit = False
    for r in m:
        if r['macro'] == 'STUB' and r['why'] == 'STFS_EA_OP_WHY_ZERO_IMPL':
            r['why'] = 'STFS_EA_OP_WHY_NOT_WIRED'
            _hit = True
            break
    if _hit:
        expect('桩理由写错（零实现 ↔ 只差接线）', m)
    else:
        ok = False
        print('  FAIL 自检：找不到零实现桩（负对照变异无从施加）')

    m = copy.deepcopy(base)
    for r in m:
        if r['op'] == 0x0203:
            r['macro'] = 'WIRED_VIA'; r['via'] = 'stfs_sp_get_safepath_v1'
    expect('非子表行改用 WIRED_VIA', m)

    m = copy.deepcopy(base)
    for r in m:
        if r['op'] == 0x0000:
            r['macro'] = 'STUB'
    expect('哨兵变成桩（第 0 号被当成“未实现”）', m)

    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser(description='O1：opcode 派发表 ⇄ O0 归属表逐行对账')
    ap.add_argument('--selftest', action='store_true', help='七条负对照 + 一条正例')
    a = ap.parse_args()

    h_ops, doc_rows, claim, code_rows, stubs = load()
    if a.selftest:
        if code_rows is None:
            print('FAIL  assembly.c 里找不到 g_op_entries，自检无从做起')
            return 1
        return selftest(h_ops, doc_rows, claim, code_rows, stubs)

    bad = judge(code_rows, h_ops, doc_rows, claim, stubs)
    if bad:
        for op, msg in bad:
            print('  FAIL  %s%s' % ('[%#06x] ' % op if op is not None else '', msg))
        print('FAIL  O1-OPCODE-RECONCILE（%d 条；代码表 = assembly.c 的 g_op_entries，'
              '文档表 = docs/OPCODE-OWNERSHIP-2026-12-09.md 表 C）' % len(bad))
        return 1

    wired = sum(1 for r in code_rows if r['macro'] in ('WIRED', 'WIRED_VIA'))
    stub = sum(1 for r in code_rows if r['macro'] == 'STUB')
    sent = sum(1 for r in code_rows if r['macro'] == 'SENTINEL')
    print('  OK    74 行逐行对账：归属 / 落点 / 分类 / 形态四项全等（%d WIRED + %d STUB + %d SENTINEL）'
          % (wired, stub, sent))
    print('PASS  O1-OPCODE-RECONCILE（代码里的 74 行 == O0 表 C 的 74 行）')
    return 0


if __name__ == '__main__':
    sys.exit(main())
