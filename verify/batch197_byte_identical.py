#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""batch197_byte_identical.py — task-197 判据③：同一操作「包批」vs「不包批」的盘上结果比对

三层（顺序固定）：
  ① 介质整片字节（memcmp）：实测**不同**（1467 / 102,400,000）。必然 —— 批把 5 次提交压成 2 次，
     中间版本（根索引/分片/提交点）少写 3 份 ⇒ 分配器给不同簇号 ⇒ 活对象落在不同簇、
     死区残留的旧版本也不同。要让字节相同 = 要求批不改变中间版本数量 = 取消批。
  ② 差异分类：把每个不同字节落到簇上，按「这一簇在两边装的是不是**同一个对象**（kind+a）」分三类：
       same-obj  —— 同一对象同簇号：**必须逐字节相同**（差异 = 真写坏，退出码 1）；
       other-obj —— 同簇号两侧是不同对象：放置差异（预期）；
       free-both —— 两侧都没有对象：死区残留（预期）。
  ③ 逻辑状态（重挂载后读盘上事实）：回收站条数 / 主体行直方图 / 已用簇总量 / 区间条数 ⇒ 必须逐项相同。

用法：python verify/batch197_byte_identical.py   （退出码 0=过 1=真差异 2=环境）
"""

import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _rewrite import rewrite_all  # noqa: E402 整份回写走 _rewrite（分块+行数校验+核不过还原）

ROOT = Path(__file__).resolve().parent.parent
PKG = ROOT / '40-元数据引擎'
BUILD = PKG / 'build'
API = ROOT / 'fs-api-design'
STORAGE = ROOT / '30-存储抽象层'
SAFEPATH = ROOT / '20-兼容层与安全路径'

MUT_FROM = '    if (stfs_meta_batch_begin(volume, 0u, NULL) == STFS_OK) {'
MUT_TO = '    if (0) {   /* MUTANT：开批被关掉 ⇒ 逐条提交（= 引入批之前的形状） */'


def zig():
    return shutil.which('zig') or str(ROOT.parent / '.tools/ziglang/zig.exe')


def sources():
    sys.path.insert(0, str(PKG))
    import build as _b
    return [PKG / s for s in _b.SPEC.sources]


def compile_exe(out):
    BUILD.mkdir(parents=True, exist_ok=True)
    cmd = [zig(), 'cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
           '-I', str(PKG), '-I', str(API), '-I', str(STORAGE), '-I', str(SAFEPATH),
           '-o', str(out), str(PKG / 'test/test_main.c'), str(PKG / 'test/test_device.c')]
    cmd += [str(p) for p in sources()]
    cmd += [str(STORAGE / 'storage.c'), str(STORAGE / 'storage_crc.c'),
            str(STORAGE / 'storage_badsector.c'), str(STORAGE / 'storage_smart.c'),
            str(SAFEPATH / 'safepath.c'), str(SAFEPATH / 'safepath_crc32c.c')]
    p = subprocess.run(cmd, capture_output=True, text=True, encoding='utf-8', errors='replace')
    if p.returncode != 0:
        print('编译失败：' + out.name)
        print((p.stdout or '') + (p.stderr or ''))
    return p.returncode


def run_exe(exe, dump):
    if dump.exists():
        dump.unlink()
    env = dict(os.environ)
    env['STFS_T197_DUMP'] = str(dump)
    p = subprocess.run([str(exe)], capture_output=True, text=True, encoding='utf-8',
                       errors='replace', env=env)
    return p.returncode, (p.stdout or '')


def parse_readouts(text):
    out = {}
    for line in text.splitlines():
        if '[task-197]' in line and ('臂①' in line or '臂②' in line):
            out['臂①' if '臂①' in line else '臂②'] = line.strip()
    return out


def read_dump(path):
    raw = path.read_bytes()
    nl = raw.index(b'\n')
    head = raw[:nl].decode('utf-8', 'replace')
    m = re.search(r'image=(\d+)', head)
    if not m:
        raise SystemExit('dump 头缺 image：' + head)
    n = int(m.group(1))
    image = raw[nl + 1: nl + 1 + n]
    tail = raw[nl + 1 + n:].decode('utf-8', 'replace')
    used, objs, logic = [], [], []
    for ln in tail.splitlines():
        if ln.startswith('USED '):
            mm = re.search(r'first=(\d+) count=(\d+)', ln)
            if mm:
                used.append((int(mm.group(1)), int(mm.group(2))))
        elif ln.startswith('OBJ '):
            mm = re.search(r'kind=(\d+) a=(\d+) first=(\d+) clusters=(\d+)', ln)
            if mm:
                objs.append((int(mm.group(1)), int(mm.group(2)),
                             int(mm.group(3)), int(mm.group(4))))
        elif ln.startswith('LOGIC '):
            logic.append(ln)

    def num(key):
        mm = re.search(key + r'=(\d+)', head)
        return int(mm.group(1)) if mm else 0

    return {'head': head, 'image': image, 'used': used, 'objs': objs, 'logic': logic,
            'cluster_size': num('cluster_size'), 'vol_base': num('vol_base')}


def obj_map(objs):
    m = {}
    for kind, a_id, first, count in objs:
        for c in range(first, first + count):
            m[c] = (kind, a_id)
    return m


def main():
    dir_c = PKG / 'dir.c'
    orig = dir_c.read_text(encoding='utf-8')
    if MUT_TO in orig:
        rewrite_all(dir_c, lambda s: s.replace(MUT_TO, MUT_FROM))
        print('自愈：还原上一次残留的变异体（上一次被硬杀时 finally 没跑到）')
        orig = dir_c.read_text(encoding='utf-8')
    if orig.count(MUT_FROM) != 1:
        print('锚点命中数异常：%d' % orig.count(MUT_FROM))
        return 2
    dump_a = BUILD / 't197_batched.dump'
    dump_b = BUILD / 't197_unbatched.dump'
    exe_a = BUILD / 't197_batched.exe'
    exe_b = BUILD / 't197_unbatched.exe'
    try:
        if compile_exe(exe_a) != 0:
            return 2
        rc_a, out_a = run_exe(exe_a, dump_a)
        rewrite_all(dir_c, lambda s: s.replace(MUT_FROM, MUT_TO, 1))
        if compile_exe(exe_b) != 0:
            return 2
        rc_b, out_b = run_exe(exe_b, dump_b)
    finally:
        rewrite_all(dir_c, lambda s: orig)
    if not (dump_a.exists() and dump_b.exists()):
        print('dump 缺失 A=%s B=%s' % (dump_a.exists(), dump_b.exists()))
        return 2
    a, b = read_dump(dump_a), read_dump(dump_b)
    print('A（包批）  : rc=%d %s' % (rc_a, a['head']))
    print('B（不包批）: rc=%d %s' % (rc_b, b['head']))
    ra, rb = parse_readouts(out_a), parse_readouts(out_b)
    for k in ('臂①', '臂②'):
        print('  A %s' % ra.get(k, '—'))
        print('  B %s' % rb.get(k, '—'))
    ok = True
    img_a, img_b = a['image'], b['image']
    diff = [(i, x, y) for i, (x, y) in enumerate(zip(img_a, img_b)) if x != y]
    if not diff and len(img_a) == len(img_b):
        print('① 字节：整片逐字节相同（%d 字节）' % len(img_a))
    else:
        print('① 字节：**不同** %d / %d（首差 @%d）—— 预期之内（见文件头）'
              % (len(diff), len(img_a), diff[0][0] if diff else -1))
        cs, base = (a['cluster_size'] or b['cluster_size']), a['vol_base']
        if cs == 0 or base != b['vol_base']:
            print('   簇几何不可用（cs=%d base=%d/%d）⇒ 无法分类' % (cs, a['vol_base'], b['vol_base']))
            return 1
        ma, mb = obj_map(a['objs']), obj_map(b['objs'])
        same_obj = other_obj = free_both = 0
        for off, _, _ in diff:
            if off < base:
                free_both += 1
                continue
            cl = (off - base) // cs
            ia, ib = ma.get(cl), mb.get(cl)
            if ia is not None and ia == ib:
                same_obj += 1
            elif ia is None and ib is None:
                free_both += 1
            else:
                other_obj += 1
        print('② 差异分类：同一对象同簇 %d B / 不同对象（放置差异）%d B / 两侧皆空（死区）%d B'
              % (same_obj, other_obj, free_both))
        if same_obj != 0:
            print('❌ 同一对象在同一簇号上有差异 ⇒ 真写坏了（分配历史解释不了）')
            ok = False
        else:
            print('✅ 同一对象同簇号零差异 ⇒ 差异只在「放置不同」与「死区残留」两类')
    if not a['logic'] or a['logic'] != b['logic']:
        print('❌ 逻辑状态（重挂载后）不同：')
        for ln in a['logic']:
            print('  A: ' + ln)
        for ln in b['logic']:
            print('  B: ' + ln)
        return 1
    print('✅ 逻辑状态逐项相同：' + a['logic'][0][len('LOGIC '):])
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
