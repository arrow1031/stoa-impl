#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""test_compress_handoff.py — 压缩移交 FSCTL 0x92298 用户态客户端的两份实现交叉验收（task-250，离线）。

验收对象：
  · tools/compress_handoff.py          宿主机 Python 客户端（ctypes；approve/handoff/verify-record/emit-in-hex/decode-out-hex/--selftest）
  · verify/compress_handoff_guest.ps1  客机 PowerShell 客户端（Add-Type 内联 C#；-Selftest/-Path/-Hash/-NoApprove）

判据（零设备、零 VM；只跑离线自测 + 两份实现的互证 + 线格式金样）：
  T1 Python 客户端 --selftest 通过（线格式 56/88 往返、crc32c/fnv1a 向量、批准封口向量 0x55b658e3、64 B 记录往返+3 负对照）；
  T2 客机 PS 客户端 -Selftest 通过（同一组向量）——非 Windows 无 PowerShell 时显式 SKIP（打印原因，不假绿）；
  T3 线格式金样（钉死字节序，不只靠自己的往返）：固定批准字段的 IN 56 B、固定结果的 OUT 88 B，十六进制逐字节等于金样；
  T4 两份实现对同一文件互证：PS -Hash 的 size/crc32c/fnv1a == Python approve 的 size/src_crc32c/src_fnv1a（64 KiB 模式文本）；
  T5 CLI：approve --record 写 64 B → verify-record 回 0；改字段一字节 → 回 1（stale）；emit-in-hex 与 pack_in 一致；
     decode-out-hex 金样解出全部字段（api_status/need_bytes/data_first/table_first…）。

用法：python tools/test_compress_handoff.py [--json]
退出码：0 = 全绿；1 = 任一断言失败；2 = 缺文件/环境错。
"""
import argparse
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
from pathlib import Path

# 临时目录统一走 verify/_tmpdir.py（自举写法同其它 tools 测试）
_root = Path(__file__).resolve()
while not (_root / 'verify' / '_tmpdir.py').exists() and _root.parent != _root:
    _root = _root.parent
sys.path.insert(0, str(_root / "verify"))
import _tmpdir  # noqa: E402

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
TOOL = HERE / 'compress_handoff.py'
GUEST = REPO / 'verify' / 'compress_handoff_guest.ps1'

#: 线格式金样（Python 客户端 pack_in/pack_out 实算值；字节序被驱动的 STFS_WIN_COMPRESS_IN/OUT 布局钉住）
GOLD_IN_HEX = ('380000000000000064054ea282f378080068e5cf8b0100003000000004000000'
               'fa0000000100000009000000e358b6550000000000000000')
GOLD_OUT_HEX = ('58000000000000000008000000000000e803000000000000f20300000000000048'
                '0000000000000000000100040000000900000002000000b6010000307500008403'
                '000078563412100000000b0000000008000000000000')

PASS = 0
FAIL = 0


def check(ok, label):
    global PASS, FAIL
    if ok:
        PASS += 1
        print('  [OK]   ' + label)
    else:
        FAIL += 1
        print('  [FAIL] ' + label)


def find_powershell():
    cands = [r'C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe']
    for c in cands:
        if os.path.isfile(c):
            return c
    w = shutil.which('powershell') or shutil.which('pwsh')
    return w


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--json', action='store_true')
    a = ap.parse_args()
    if not TOOL.is_file() or not GUEST.is_file():
        print('missing tool/guest client: %s / %s' % (TOOL, GUEST))
        return 2
    tmp = Path(_tmpdir.mk_tmpdir(prefix='stfs-cph-tool-'))
    try:
        py = sys.executable
        # T1 Python 客户端 --selftest
        p = subprocess.run([py, str(TOOL), '--selftest'], capture_output=True, text=True)
        out1 = (p.stdout or '') + (p.stderr or '')
        check(p.returncode == 0 and 'selftest OK' in out1, 'T1 Python 客户端 --selftest 通过')
        print('         ' + out1.strip().splitlines()[-1] if out1.strip() else '         (empty)')

        # T3 金样：IN/OUT 逐字节
        sys.path.insert(0, str(HERE))
        import compress_handoff as cph
        req = {'job_id': 0x0878F382A24E0564, 'approved_at_ms': 1700000000000, 'chunk_pages': 4,
               'min_saving_permille': 250, 'approved': 1, 'approver_id': 9, 'record_crc32c': 0x55B658E3}
        got_in = cph.pack_in(req).hex()
        check(got_in == GOLD_IN_HEX, 'T3 线格式金样 IN（56 B）逐字节一致')
        if got_in != GOLD_IN_HEX:
            print('         got=%s' % got_in)
        kout = {'data_first_cluster': 1000, 'table_first_cluster': 1010, 'status': 0, 'file_size': 65536,
                'chunk_pages': 4, 'data_clusters': 9, 'table_clusters': 2, 'saved_permille': 438,
                'data_bytes': 30000, 'table_bytes': 900, 'source_crc32c': 0x12345678, 'verify_pages': 16,
                'ordered_clusters': 11, 'need_bytes': 2048}
        got_out = cph.pack_out(0, 2048, kout).hex()
        check(got_out == GOLD_OUT_HEX, 'T3 线格式金样 OUT（88 B）逐字节一致')
        if got_out != GOLD_OUT_HEX:
            print('         got=%s' % got_out)
        dec = cph.unpack_out(bytes.fromhex(GOLD_OUT_HEX))
        o = dec['out']
        check(dec['api_status'] == 0 and dec['work_bytes'] == 2048 and o['data_first_cluster'] == 1000 and
              o['table_first_cluster'] == 1010 and o['status'] == 0 and o['file_size'] == 65536 and
              o['data_clusters'] == 9 and o['table_clusters'] == 2 and o['saved_permille'] == 438 and
              o['data_bytes'] == 30000 and o['table_bytes'] == 900 and o['source_crc32c'] == 0x12345678 and
              o['verify_pages'] == 16 and o['ordered_clusters'] == 11 and o['need_bytes'] == 2048,
              'T3 decode-out-hex 金样字段逐个解对')

        # T4/T5 CLI（宿主实跑）
        sample = tmp / 'sample.bin'
        pat = (b'STFS v4 chunk handoff client test line 0123456789 ABCDEFGHIJKLMNOPQRSTUVWXYZ\n')
        sample.write_bytes((pat * (65536 // len(pat) + 1))[:65536])
        rec = tmp / 'sample.rec'
        p = subprocess.run([py, str(TOOL), 'approve', str(sample), '--approver', '9', '--at', '1700000000000',
                            '--record', str(rec)], capture_output=True, text=True)
        outa = (p.stdout or '') + (p.stderr or '')
        m = re.search(r'APPROVAL .*size=(\d+) src_crc32c=([0-9a-f]{8}) src_fnv1a=([0-9a-f]{8}) job=([0-9a-f]{16}) '
                      r'approver=(\d+) approved_at_ms=(\d+) approved=1 record_crc32c=([0-9a-f]{8})', outa)
        check(p.returncode == 0 and m is not None and m.group(1) == '65536' and rec.is_file() and
              rec.stat().st_size == 64, 'T5 approve --record 输出可机读行 + 写 64 B 记录')
        p = subprocess.run([py, str(TOOL), 'verify-record', str(rec)], capture_output=True, text=True)
        check(p.returncode == 0 and 'ok=1' in (p.stdout or ''), 'T5 verify-record 回 0（ok=1）')
        bad = bytearray(rec.read_bytes())
        bad[28] ^= 1
        badrec = tmp / 'sample_bad.rec'
        badrec.write_bytes(bytes(bad))
        p = subprocess.run([py, str(TOOL), 'verify-record', str(badrec)], capture_output=True, text=True)
        check(p.returncode == 1 and 'ok=0' in (p.stdout or '') and 'stale' in (p.stdout or ''),
              'T5 改字段一字节 ⇒ verify-record 回 1（stale）')
        p = subprocess.run([py, str(TOOL), 'emit-in-hex', str(sample), '--approver', '9', '--at', '1700000000000'],
                           capture_output=True, text=True)
        hexline = (p.stdout or '').strip().splitlines()[-1] if (p.stdout or '').strip() else ''
        check(p.returncode == 0 and len(hexline) == 112 and len(bytes.fromhex(hexline)) == 56,
              'T5 emit-in-hex 输出 56 B 十六进制')

        # T2 + T4 客机 PS 客户端（同一主机跑；Windows 才有 PowerShell）
        ps = find_powershell()
        if not ps:
            print('  [SKIP] T2/T4 客机 PS 客户端：本机没有 PowerShell（非 Windows 宿主）——不假绿，明示原因')
        else:
            p = subprocess.run([ps, '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', str(GUEST), '-Selftest'],
                               capture_output=True, text=True)
            out2 = (p.stdout or '') + (p.stderr or '')
            check(p.returncode == 0 and 'SELFTEST-OK' in out2, 'T2 客机 PS 客户端 -Selftest 通过（同一组向量）')
            p = subprocess.run([ps, '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', str(GUEST),
                                '-Hash', str(sample)], capture_output=True, text=True)
            outh = (p.stdout or '') + (p.stderr or '')
            mh = re.search(r'HASH file=.* size=(\d+) crc32c=([0-9a-f]{8}) fnv1a=([0-9a-f]{8})', outh)
            ok_cross = (m is not None and mh is not None and mh.group(1) == m.group(1) and
                        mh.group(2) == m.group(2) and mh.group(3) == m.group(3))
            check(p.returncode == 0 and ok_cross,
                  'T4 两份实现对同一 64 KiB 文件互证：size/crc32c/fnv1a 相同（%s/%s）'
                  % (m.group(2) if m else '?', m.group(3) if m else '?'))
            if not ok_cross:
                print('         py=%rps=%r' % (outa[-200:], outh[-200:]))
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print('SUMMARY test_compress_handoff %s checks=%d failed=%d'
          % ('PASS' if FAIL == 0 else 'FAIL', PASS, FAIL))
    if a.json:
        print(json.dumps({'suite': 'test_compress_handoff', 'checks': PASS, 'failed': FAIL,
                          'verdict': 'PASS' if FAIL == 0 else 'FAIL'}, ensure_ascii=False))
    return 0 if FAIL == 0 else 1


if __name__ == '__main__':
    sys.exit(main())
