#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""sparse_consumers_e2e.py — task-166 稀疏（sparse）产品路径消费者判据。

判据（三个面里能实跑的一面）：stfs_use --sparse 写全零 ⇒ stat alloc=0 且读回全 0；
不带 --sparse 的同一份数据 ⇒ alloc>0（负对照/变异自证）。
另附 Linux / Windows 驱动接线的**源码存在性**检查（本机不能起 VM、无内核树 ⇒ 只做静态核对，
不冒充运行时判据）。

用法：
    python verify/sparse_consumers_e2e.py
    python verify/sparse_consumers_e2e.py --no-build
"""
from __future__ import annotations

import argparse
import re
import shutil
import subprocess
import sys
import pathlib as _pl
from pathlib import Path

sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir  # noqa: E402

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
BUILD = REPO / 'tools' / 'build'
USE = BUILD / ('stfs_use.exe' if sys.platform == 'win32' else 'stfs_use')
MKFS = BUILD / ('d0_mkfs.exe' if sys.platform == 'win32' else 'd0_mkfs')
START_LBA = 2048
PART_SECTORS = 262144
DISK_SECTORS = 2048 + 262144 + 32768

PASS = 0
FAIL = 0


def check(cond: bool, label: str, detail: str = '') -> None:
    global PASS, FAIL
    if cond:
        PASS += 1
        print(f'  [OK]   {label}')
    else:
        FAIL += 1
        print(f'  [FAIL] {label}  {detail[-500:]}')


def run(argv: list[str]) -> subprocess.CompletedProcess:
    return subprocess.run([str(a) for a in argv], cwd=str(REPO),
                          capture_output=True, text=True, encoding='utf-8', errors='replace')


def build() -> None:
    py = sys.executable
    for script in ('tools/build_stfs_use.py', 'tools/build_d0_mkfs.py'):
        r = run([py, script])
        if r.returncode != 0:
            print(r.stdout[-2000:] + r.stderr[-2000:])
            raise SystemExit('构建失败：' + script)


def make_image(path: Path) -> None:
    with open(path, 'wb') as f:
        for _ in range((DISK_SECTORS * 512) // (1024 * 1024)):
            f.write(b'\x00' * (1024 * 1024))


def use(img: Path, *args: str) -> subprocess.CompletedProcess:
    return run([USE, '--image', img, '--start-lba', START_LBA,
                '--count-sectors', PART_SECTORS, *args])


def stat_alloc(out: str, path: str) -> int | None:
    m = re.search(r'^stat ' + re.escape(path) + r': \[FILE\] size=(\d+) alloc=(\d+)',
                  out, re.M)
    return int(m.group(2)) if m else None


def stat_size(out: str, path: str) -> int | None:
    m = re.search(r'^stat ' + re.escape(path) + r': \[FILE\] size=(\d+) alloc=(\d+)',
                  out, re.M)
    return int(m.group(1)) if m else None


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument('--no-build', action='store_true')
    a = ap.parse_args()
    if not a.no_build:
        build()
    if not Use_ok():
        return 1
    work, why = _tmpdir.try_mk_tmpdir(prefix='stfs-sparse-e2e-')
    if work is None:
        return _tmpdir.report_unavailable('sparse_consumers_e2e', why)
    try:
        img = work / 'sp.img'
        zeros_small = work / 'zeros.bin'
        zeros_big = work / 'zeros1m.bin'
        back = work / 'back.bin'
        zeros_small.write_bytes(b'\x00' * 8192)
        zeros_big.write_bytes(b'\x00' * (1024 * 1024))
        make_image(img)
        r = run([MKFS, '--whole-disk', '--image', img, '--start-lba', START_LBA,
                 '--count-sectors', PART_SECTORS, '--label', 'SPARSE-T'])
        check(r.returncode == 0 and 'D0_MKFS_OK' in r.stdout, '镜像格式化 d0_mkfs D0_MKFS_OK')
        r = use(img, 'mkdir', '/s')
        check(r.returncode == 0, 'mkdir /s')

        print('== ① tools/stfs_use --sparse：put 全零 8192 B ==')
        r = use(img, 'put', '/s/z.bin', zeros_small, '--sparse')
        check(r.returncode == 0, 'put /s/z.bin --sparse rc=0', r.stdout + r.stderr)
        r = use(img, 'stat', '/s/z.bin')
        alloc = stat_alloc(r.stdout, '/s/z.bin')
        size = stat_size(r.stdout, '/s/z.bin')
        check(size == 8192, 'stat size=8192', r.stdout)
        check(alloc == 0, 'stat alloc=0（全零块不占簇）', r.stdout)
        r = use(img, 'getfile', '/s/z.bin', back)
        check(r.returncode == 0 and 'getfile_result: OK' in r.stdout, 'getfile 读回 OK', r.stdout)
        data = back.read_bytes() if back.exists() else b''
        check(len(data) == 8192 and all(b == 0 for b in data), '读回 8192 B 全 0')

        print('== ② 负对照：不带 --sparse 的同一份全零数据 ==')
        r = use(img, 'put', '/s/n.bin', zeros_small)
        check(r.returncode == 0, 'put /s/n.bin（无 --sparse）rc=0', r.stdout + r.stderr)
        r = use(img, 'stat', '/s/n.bin')
        alloc_n = stat_alloc(r.stdout, '/s/n.bin')
        check(alloc_n is not None and alloc_n > 0, '非稀疏 alloc>0（旧行为：照常占簇）', r.stdout)

        print('== ③ putfile --sparse：1 MiB 全零流式写 ==')
        r = use(img, '--sparse', 'putfile', '/s/pf.bin', zeros_big)
        check(r.returncode == 0, 'putfile --sparse rc=0', r.stdout + r.stderr)
        r = use(img, 'stat', '/s/pf.bin')
        check(stat_size(r.stdout, '/s/pf.bin') == 1048576, 'putfile size=1048576', r.stdout)
        check(stat_alloc(r.stdout, '/s/pf.bin') == 0, 'putfile alloc=0', r.stdout)
        r = use(img, 'getfile', '/s/pf.bin', back)
        data = back.read_bytes() if back.exists() else b''
        check(r.returncode == 0 and len(data) == 1048576 and all(b == 0 for b in data),
              'putfile 读回 1 MiB 全 0', r.stdout)

        print('== ④ putpat --sparse（非零模式不应造洞）==')
        r = use(img, 'putpat', '/s/p.bin', '8192', '--seed', '7', '--sparse')
        check(r.returncode == 0, 'putpat --sparse rc=0', r.stdout + r.stderr)
        r = use(img, 'stat', '/s/p.bin')
        alloc_p = stat_alloc(r.stdout, '/s/p.bin')
        check(alloc_p is not None and alloc_p > 0, '非零模式 alloc>0（不以 --sparse 冒充洞）', r.stdout)

        print('== ⑤ Linux / Windows 驱动接线（源码存在性，非运行时） ==')
        inode = (REPO / 'linux-driver' / 'stfs_linux_inode.c').read_text(encoding='utf-8')
        m = re.search(r'static ssize_t stfs_linux_write_iter\(.*?\n\}', inode, re.S)
        body = m.group(0) if m else ''
        check(re.search(r'opts\.sparse\s*=\s*1u;', body) is not None,
              'linux-driver write_iter 置 opts.sparse=1（静态）')
        win = (REPO / 'windows-driver' / 'stfs_win.c').read_text(encoding='utf-8')
        wm = re.search(r'static NTSTATUS StfsWinWriteCore\(.*?\n\}', win, re.S)
        wbody = wm.group(0) if wm else ''
        check('wo.sparse = (f->sparse_write != 0u) ? 1u : 0u;' in wbody,
              'Windows StfsWinWriteCore 置 wo.sparse（静态）')
        check('code == FSCTL_SET_SPARSE' in win and 'FILE_ATTRIBUTE_SPARSE_FILE' in win,
              'Windows FSCTL_SET_SPARSE / FILE_ATTRIBUTE_SPARSE_FILE（静态）')
        check('f->sparse_write = 1u;' in win,
              'Windows CREATE / BasicInformation 稀疏属性 → sparse_write（静态）')
    finally:
        shutil.rmtree(work, ignore_errors=True)

    print(f'SUMMARY sparse_consumers verdict={"PASS" if FAIL == 0 else "FAIL"} checks={PASS + FAIL} passed={PASS} failed={FAIL}')
    return 0 if FAIL == 0 else 1


def Use_ok() -> bool:
    if not USE.exists():
        print(f'缺少 {USE}（先构建：python tools/build_stfs_use.py）')
        return False
    if not MKFS.exists():
        print(f'缺少 {MKFS}（先构建：python tools/build_d0_mkfs.py）')
        return False
    return True


if __name__ == '__main__':
    raise SystemExit(main())
