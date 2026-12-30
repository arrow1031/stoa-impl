#!/usr/bin/env python3
# -*- coding: utf-8 -*-
'''变异自测：无判据必须红，有判据必须绿；外加 0x08 / token 交集 / 下标误当声明 / 跨行 四个回归。'''
import os, pathlib, shutil, subprocess, sys, tempfile
# 临时目录统一走 verify/_tmpdir.py（0700 在受限令牌下不可用；见 verify/check_selftest_tmp.py）
# **自举**（统一写法，2026-11-13 Lead 派单）：`import _tmpdir` 只在"脚本目录恰好在 sys.path[0]"
# 时成立；被 `runpy`/别的包装器从别处调用就会 `ModuleNotFoundError`（drv-win 已经被咬过一次）。
# 这类"只在某种跑法下才炸"的缺陷靠人记不住 ⇒ 由 `check_selftest_tmp.py` 扫全仓强制。
import sys as _sys
import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir
ROOT = pathlib.Path(__file__).resolve().parent.parent
SCAN = ROOT/'verify'/'check_memcpy_bounds.py'

BAD = 'void f(void){unsigned char buf[64]; unsigned n=9; memcpy(buf, src, n);}\n'
#: 10 行填充：把"入口判据"与"调用点"拉开到 8 行窗口之外（测函数作用域的放宽）
FILLER = '  n += 0u;\n'
FILLER10 = FILLER * 10
GOOD = 'void f(void){unsigned char buf[64]; unsigned n=9; if (n > sizeof(buf)) return; memcpy(buf, src, n);}\n'

#: (名字, 源码, 期望 rc 是否 0, 说明)
CASES = [
    ('无判据必红', BAD, False, ''),
    ('有判据必绿', GOOD, True, ''),
    ('判据变量在上一行、len 带类型转换（file.c:5098 形态）',
     'static void f(void){unsigned char dbuf[64]; unsigned plen=9;\n'
     '  if (plen > (unsigned)sizeof(dbuf)) { return; }\n'
     '  (void)memcpy(dbuf, src, (size_t)plen);}\n', True,
     '上一版把词边界写成 0x08 ⇒ 这一形态永远判红'),
    ('同一形态去掉判据必须红',
     'static void f(void){unsigned char dbuf[64]; unsigned plen=9;\n'
     '  (void)memcpy(dbuf, src, (size_t)plen);}\n', False,
     '防"判据被删了还绿"'),
    ('下标表达式不得当成"声明了一个小数组"',
     'static void f(void){unsigned char buf[64]; unsigned char *p = 0; unsigned n=9;\n'
     '  p[STFS_META_OBJECT_HEAD_BYTES] = 1u;\n'
     '  if (n > sizeof(buf)) return;\n'
     '  memcpy(buf, src, n);}\n', True,
     '上一版把 p[STFS_...] 当成 p 是 72 字节数组，制造整片假红'),
    ('跨行 memcpy 带判据必须绿',
     'static void f(void){unsigned char buf[64]; unsigned n=9;\n'
     '  if (n > sizeof(buf)) return;\n'
     '  memcpy(buf,\n         src,\n         n);}\n', True,
     '上一版只认单行调用 ⇒ 40 包漏了 8 处真调用'),
    ('跨行 memcpy 无判据必须红',
     'static void f(void){unsigned char buf[64]; unsigned n=9;\n'
     '  memcpy(buf,\n         src,\n         n);}\n', False, ''),
    ('注释里提到 memcpy 不算调用',
     'static void f(void){unsigned char buf[64];\n'
     '  /* 历史写法：memcpy(buf, src, n) 曾越界 */\n'
     '  (void)buf;}\n', True,
     '注释计数会让"覆盖 X 处"虚高'),
    ('len 为 sizeof 是合法形态',
     'static void f(void){unsigned char buf[64]; memcpy(buf, src, sizeof(buf));}\n', True, ''),
    ('成员数组的目的对象是链尾（ws->dbuf）',
     'struct ws { unsigned char dbuf[64]; };\n'
     'static void f(struct ws *w, unsigned plen){ if (plen > sizeof(w->dbuf)) return;\n'
     '  memcpy(w->dbuf, src, (size_t)plen);}\n', True, ''),
    ('入口先决条件（强判据、离调用点 > 8 行）也必须算有判据',
     'static void f(void){unsigned char buf[64]; unsigned n=9;\n'
     '  if (n > (unsigned)sizeof(buf)) { return; }\n'
     + FILLER10 +
     '  memcpy(buf, src, n);}\n', True,
     '函数入口的边界判据与"紧贴调用点"同样有约束力（仍限本函数内）'),
    ('但强判据比的是**别的数组** ⇒ 仍然必须红（不得串味）',
     'static void f(void){unsigned char buf[64]; unsigned char other[8]; unsigned n=9;\n'
     '  if (n > (unsigned)sizeof(other)) { return; }\n'
     + FILLER10 +
     '  memcpy(buf, src, n);}\n', False,
     '放宽到"整函数"后最容易吞掉的就是这一类'),
    ('弱判据放到 > 8 行 ⇒ 必须红（弱判据只认 8 行窗口）',
     'static void f(void){unsigned char buf[64]; unsigned n=9; unsigned cap=64u;\n'
     '  if (n > cap) { return; }\n'
     + FILLER10 +
     '  memcpy(buf, src, n);}\n', False,
     '同一个变量在别处比过 ≠ 这里安全'),
    ('弱判据在 8 行内 ⇒ 绿（参数 buf_len 形态）',
     'static void f(unsigned char *src, unsigned n, unsigned buf_len){\n'
     '  unsigned char buf[64];\n'
     '  if (buf_len < n) { return; }\n'
     '  memcpy(buf, src, n);}\n', True, ''),
]


def run(root):
    e = dict(os.environ); e['STFS_SCAN_ROOT'] = str(root)
    p = subprocess.run([sys.executable, str(SCAN)], capture_output=True, text=True, env=e)
    return p.returncode, (p.stdout or '')


fails = 0
for name, src, want_ok, why in CASES:
    tmp = pathlib.Path(_tmpdir.mk_tmpdir())
    try:
        (tmp/'c.c').write_text(src, encoding='utf-8')
        rc, out = run(tmp)
        ok = (rc == 0) == want_ok
        if not ok:
            fails += 1
        print('  [%s] %s (rc=%d, 期望 %s)%s'
              % ('OK' if ok else 'FAIL', name, rc,
                 '绿' if want_ok else '红', '' if ok else '  <- ' + why))
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

# 0x08 回归：把词边界改回控制字节后，"判据在上一行"那一形态必须变红（判据形同不存在）。
# 变异脚本必须落在 verify/ 旁边 —— 它 import 同目录的 stfs_pkg，放 tmp/ 会因 import 失败 rc=2，
# 那样"红"是假绿（我第一版就踩了这个：rc=2 被当成抓到）。
alt = SCAN.parent/'.selftest_broken_scan.py'
tmp = pathlib.Path(_tmpdir.mk_tmpdir())
try:
    src = SCAN.read_text(encoding='utf-8')
    broken = src.replace('(?<![A-Za-z0-9_])', chr(8)).replace('(?![A-Za-z0-9_])', chr(8))
    if broken == src:
        print('  [SKIP] 0x08 回归：脚本里已无显式边界标记，无法构造变异')
    else:
        alt.write_text(broken, encoding='utf-8')
        d = tmp/'c'
        d.mkdir()
        (d/'c.c').write_text(CASES[2][1], encoding='utf-8')
        e = dict(os.environ); e['STFS_SCAN_ROOT'] = str(d)
        p = subprocess.run([sys.executable, str(alt)], capture_output=True, text=True, env=e)
        # 期望 rc==1（该形态被误判为无判据）；rc==2 说明变异脚本没跑起来 ⇒ 不能算抓到
        ok = (p.returncode == 1)
        if not ok:
            fails += 1
        print('  [%s] 自测变异：边界标记写成 0x08 ⇒ 该形态必须被误判为红 (rc=%d, 期望 1)%s'
              % ('OK' if ok else 'FAIL', p.returncode,
                 '' if ok else '  <- rc=2 表示变异脚本没跑起来，不能算"抓到"'))
finally:
    if alt.exists():
        alt.unlink()
    shutil.rmtree(tmp, ignore_errors=True)

print('RESULT: %s' % ('PASS' if fails == 0 else 'FAIL'))
sys.exit(0 if fails == 0 else 1)