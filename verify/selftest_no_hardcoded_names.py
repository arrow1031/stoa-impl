#!/usr/bin/env python3
# -*- coding: utf-8 -*-
'''自测：门禁有牙——常量头镜像名改一字，门禁必须红。'''
import os, pathlib, shutil, subprocess, sys, tempfile
ROOT = pathlib.Path(__file__).resolve().parent.parent
GATE = ROOT/'verify'/'check_no_hardcoded_names.py'; HDR = ROOT/'windows-driver'/'stfs_names.h'
def run(env=None):
    e = dict(os.environ); e.update(env or {})
    p = subprocess.run([sys.executable, str(GATE)], capture_output=True, text=True, env=e)
    return p.returncode, (p.stdout or '') + (p.stderr or '')
rc0, out0 = run()
import re as _re
# 临时目录统一走 verify/_tmpdir.py（0700 在受限令牌下不可用；见 verify/check_selftest_tmp.py）
# **自举**（统一写法，2026-11-13 Lead 派单）：`import _tmpdir` 只在"脚本目录恰好在 sys.path[0]"
# 时成立；被 `runpy`/别的包装器从别处调用就会 `ModuleNotFoundError`（drv-win 已经被咬过一次）。
# 这类"只在某种跑法下才炸"的缺陷靠人记不住 ⇒ 由 `check_selftest_tmp.py` 扫全仓强制。
import sys as _sys
import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir
def hits(o):
    m=_re.search(r'HITS=(\d+)', o)
    return int(m.group(1)) if m else -1
n0=hits(out0); ok0 = n0 >= 0
tmp = pathlib.Path(_tmpdir.mk_tmpdir()); mut = tmp/'stfs_names.h'
mut.write_text(HDR.read_text(encoding='utf-8').replace('stfs-fsd.sys','stfs-fsd-x.sys'), encoding='utf-8')
rc1, out1 = run({'STFS_NAMES_HDR': str(mut)}); n1=hits(out1); ok1 = (n1 > n0)
shutil.rmtree(tmp, ignore_errors=True)
print('  [%s] 基线 HITS=%d' % ('OK' if ok0 else 'FAIL', n0))
print('  [%s] 变异后 HITS=%d（必须 > %d）' % ('OK' if ok1 else 'FAIL', n1, n0))
ok2 = ('stfs-fsd-' in out1) or ('fsdUniq' in out1)
print('  [%s] 唯一名形态被覆盖（out1 含 stfs-fsd- 或 fsdUniq）' % ('OK' if ok2 else 'FAIL'))
print('RESULT: %s' % ('PASS' if (ok0 and ok1 and ok2) else 'FAIL'))
sys.exit(0 if (ok0 and ok1 and ok2) else 1)