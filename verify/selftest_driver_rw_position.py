#!/usr/bin/env python3
"""Execute mechanically extracted production Read/Write with Windows-offset mocks.
Not a VM or core filesystem substitute. --self-test must kill every mutation.
"""
from pathlib import Path
import argparse
import subprocess
import tempfile
from selftest_driver_io import find_zig, slice_function
# 临时目录统一走 verify/_tmpdir.py（0700 在受限令牌下不可用；见 verify/check_selftest_tmp.py）
# **自举**（统一写法，2026-11-13 任务安排）：`import _tmpdir` 只在"脚本目录恰好在 sys.path[0]"
# 时成立；被 `runpy`/别的包装器从别处调用就会 `ModuleNotFoundError`（drv-win 已经被咬过一次）。
# 这类"只在某种跑法下才炸"的缺陷靠人记不住 ⇒ 由 `check_selftest_tmp.py` 扫全仓强制。
import sys as _sys
import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir

ROOT = Path(__file__).resolve().parent.parent

def run(source, tmp, name, zig):
    parts = [(ROOT / 'verify/mock_win_driver_rw_position.h').read_text(encoding='utf-8')]
    for fn in ('StfsWinSetIoPosition', 'StfsWinRead', 'StfsWinWrite'):
        part = slice_function(source, fn)
        if part is None:
            raise RuntimeError('missing production function ' + fn)
        parts += ['\n#line %d "production-stfs_win.c"\n' % part.line, part.text]
    parts += [(ROOT / 'verify/test_driver_rw_position.inc.c').read_text(encoding='utf-8')]
    src, exe = tmp / (name + '.c'), tmp / (name + '.exe')
    src.write_text('\n'.join(parts), encoding='utf-8')
    c = subprocess.run([str(zig), 'cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', str(ROOT), str(src), '-o', str(exe)], capture_output=True, text=True)
    if c.returncode:
        raise RuntimeError('compile failure: ' + c.stderr)
    p = subprocess.run([str(exe)], capture_output=True, text=True)
    print(name + ': ' + p.stdout.strip())
    return p.returncode

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--self-test', action='store_true')
    ns = ap.parse_args()
    zig = find_zig()
    if not zig:
        raise RuntimeError('Zig required')
    source = (ROOT / 'windows-driver/stfs_win.c').read_text(encoding='utf-8-sig')
    with _tmpdir.tmpdir(prefix='stfs_rw_position_') as d:
        tmp = Path(d)
        if run(source, tmp, 'real', zig):
            return 1
        if ns.self_test:
            mutations = (
                ('lost_pointer', 'fo->CurrentByteOffset.QuadPart = (LONGLONG)next;', '(void)next;'),
                ('read_ignores_irp', 'ro.offset        = off;', 'ro.offset        = f->position;'),
                ('append_stale_size', 'off = at.size_bytes;', 'off = f->size;'),
                ('async_moves_pointer', '(fo->Flags & FO_SYNCHRONOUS_IO) != 0u', '1'),
                ('paging_moves_pointer', '(flags & IRP_PAGING_IO) == 0u', '(flags & 0u) == 0u'),
                # ★件218：WRITE 的 -1 哨兵已并入 StfsWinResolveOffset（READ/WRITE 一处实现），
                #   但“追加写”的 EOF 解析仍在 lib_lock 内按原始 ByteOffset 判定 ——
                #   锚点取那一处（改它才是真的把“追加”变成按 0 偏移写）。
                ('unsigned_append', 'if (sp->Parameters.Write.ByteOffset.QuadPart == -1ll) {',
                 'if (sp->Parameters.Write.ByteOffset.QuadPart == 0xFFFFFFFFll) {'),
            )
            for name, old, new in mutations:
                if source.count(old) != 1:
                    raise RuntimeError('mutation anchor changed: ' + name)
                if run(source.replace(old, new, 1), tmp, name, zig) == 0:
                    raise RuntimeError('surviving mutation: ' + name)
            print('RW_POSITION mutations=6 caught=6')
    return 0

if __name__ == '__main__':
    raise SystemExit(main())