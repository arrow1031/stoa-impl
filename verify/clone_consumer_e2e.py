#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""clone_consumer_e2e.py — task-51（I5）clone 产品消费者判据。

判据分两段：
  A. 宿主真跑（tools/stfs_use）；覆盖 40 的实现与工具消费者：
     FULL 克隆子卷（--clone-full）→ --subvol <id> 挂载读回逐字节一致；
     COW 默认（--clone-full 缺省）→ rc=-4 NOT_SUPPORTED 且子卷数不变；
     克隆后改写原卷文件 → 克隆侧内容不变（FULL 是复制，不共享）。
  B. 驱动/05 源码存在性（本机不碰 VM ⇒ 静态，不冒充运行时）：
     驱动 FSCTL 0x92288 定义 / 分派 / StfsWinSnapshotClone → d->api->snapshot_clone
     → 05 的 ea_snapshot_clone（assembly.c）→ 40 的 stfs_meta_snapshot_clone。

用法：
    python verify/clone_consumer_e2e.py
    python verify/clone_consumer_e2e.py --no-build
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


def run(argv: list) -> subprocess.CompletedProcess:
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
        f.truncate(DISK_SECTORS * 512)


def use(img: Path, *args: str) -> subprocess.CompletedProcess:
    return run([USE, '--image', img, '--start-lba', START_LBA,
                '--count-sectors', PART_SECTORS, *args])


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument('--no-build', action='store_true')
    a = ap.parse_args()
    if not a.no_build:
        build()
    if not USE.exists() or not MKFS.exists():
        print(f'缺少构建产物：{USE} / {MKFS}（先构建：python tools/build_stfs_use.py 等）')
        return 1
    work, why = _tmpdir.try_mk_tmpdir(prefix='stfs-clone-e2e-')
    if work is None:
        return _tmpdir.report_unavailable('clone_consumer_e2e', why)
    try:
        img = work / 'v.img'
        src = work / 'src.bin'
        back = work / 'back.bin'
        src.write_bytes(bytes(((i * 7 + 3) & 0xFF) for i in range(8192)))
        make_image(img)
        r = run([MKFS, '--whole-disk', '--image', img, '--start-lba', START_LBA,
                 '--count-sectors', PART_SECTORS, '--label', 'CLONE-T'])
        check(r.returncode == 0 and 'D0_MKFS_OK' in r.stdout, '镜像格式化 D0_MKFS_OK')
        r = use(img, 'mkdir', '/d')
        check(r.returncode == 0, 'mkdir /d')
        r = use(img, 'put', '/d/f.bin', src)
        check(r.returncode == 0 and 'rc=0 (OK)' in r.stdout, 'put /d/f.bin 8192 B', r.stdout)

        print('== ① 建快照 + FULL 克隆子卷 ==')
        r = use(img, 'snapshot', 'create', 'snap1')
        m = re.search(r'snapshot create:.*\bid=(\d+)\b.*\brc=0 \(OK\)', r.stdout)
        check(m is not None, 'snapshot create snap1 rc=0', r.stdout + r.stderr)
        snap_id = m.group(1) if m else '0'
        r = use(img, 'snapshot', 'clone', snap_id, 'clone1', '--clone-full')
        cm = re.search(r'snapshot clone:.*\bsubvol=(\d+)\b.*\bcopied_clusters=(\d+)\b.*\bshared_clusters=(\d+)\b.*\brc=0 \(OK\)', r.stdout)
        check(cm is not None, 'snapshot clone FULL rc=0（05/40 建克隆子卷）', r.stdout + r.stderr)
        subvol_id = cm.group(1) if cm else '0'
        copied = int(cm.group(2)) if cm else -1
        shared = int(cm.group(3)) if cm else -1
        check(copied > 0, f'FULL 克隆 copied_clusters>0（实测 {copied}）')
        check(shared == 0, f'FULL 克隆 shared_clusters==0（实测 {shared}）')

        print('== ② 克隆子卷读回（--subvol 视图挂载）逐字节一致 ==')
        r = use(img, '--subvol', subvol_id, 'getfile', '/d/f.bin', back)
        check(r.returncode == 0 and 'getfile_result: OK' in r.stdout, '克隆侧 getfile OK', r.stdout)
        data_src = src.read_bytes()
        data_back = back.read_bytes() if back.exists() else b''
        check(len(data_back) == len(data_src) and data_back == data_src,
              '克隆侧读回 8192 B 与源逐字节一致（FULL 复制）')

        print('== ③ 变异隔离：原卷改写后克隆侧不变 ==')
        src2 = work / 'src2.bin'
        src2.write_bytes(bytes(((i * 11 + 5) & 0xFF) for i in range(8192)))
        r = use(img, 'put', '/d/f.bin', src2)
        check(r.returncode == 0, '原卷改写 /d/f.bin rc=0', r.stdout)
        back2 = work / 'back2.bin'
        r = use(img, '--subvol', subvol_id, 'getfile', '/d/f.bin', back2)
        data_back2 = back2.read_bytes() if back2.exists() else b''
        check(r.returncode == 0 and data_back2 == data_src,
              '原卷改写后克隆侧仍读回旧内容（未被污染）', r.stdout)

        print('== ④ COW 如实拒 -4（默认模式，负对照） ==')
        r = use(img, 'snapshot', 'subvols')
        nm = re.search(r'subvol list: rc=0 \(OK\) count=(\d+)', r.stdout)
        n_before = int(nm.group(1)) if nm else -1
        r = use(img, 'snapshot', 'clone', snap_id, 'cow1')
        check(re.search(r'snapshot clone:.*\brc=-4 \(NOT_SUPPORTED\)', r.stdout) is not None,
              'COW 克隆 rc=-4 NOT_SUPPORTED（本版无引用计数）', r.stdout + r.stderr)
        r = use(img, 'snapshot', 'subvols')
        nm2 = re.search(r'subvol list: rc=0 \(OK\) count=(\d+)', r.stdout)
        n_after = int(nm2.group(1)) if nm2 else -2
        check(n_before == 1 and n_after == n_before,
              f'COW 被拒后子卷数不变（{n_before}->{n_after}，不留半个子卷）')

        print('== ⑤ 驱动 / 05 / 40 接线（源码存在性，非运行时） ==')
        win = (REPO / 'windows-driver' / 'stfs_win.c').read_text(encoding='utf-8')
        check('STFS_FSCTL_SNAPSHOT_CLONE 0x00092288u' in win,
              'Windows 驱动定义 FSCTL 0x92288（静态）')
        check('code == STFS_FSCTL_SNAPSHOT_CLONE' in win,
              'Windows StfsWinFsControl 分派 FSCTL 0x92288（静态）')
        fm = re.search(r'static NTSTATUS StfsWinSnapshotClone\(.*?\n\}', win, re.S)
        fbody = fm.group(0) if fm else ''
        check(('d->api->snapshot_clone(d->vol, (stfs_snapshot_id_t)in.source,' in fbody) or ('STFS_OP_SNAPSHOT_CLONE' in fbody and 'StfsWinEaCall' in fbody),
              '驱动调用点 d->api->snapshot_clone（05 公开主表 → 40）（静态）')
        check('StfsWinLibCallEnter(d, TRUE)' in fbody and 'ExReleaseResourceLite(&d->lib_lock)' in fbody,
              '驱动调用在卷级 lib_lock 下串行（静态）')
        check('RtlCopyMemory(&in, sbuf, sizeof(in));' in fbody,
              'METHOD_BUFFERED 先拷走入参再写输出（静态）')
        check('in.target_subvol[ni]' in fbody and 'STATUS_INVALID_PARAMETER' in fbody,
              '目标子卷名 NUL 终止检查（静态）')
        asm = (REPO / '05-API装配层' / 'assembly.c').read_text(encoding='utf-8')
        check('.snapshot_clone    = ea_snapshot_clone,' in asm,
              '05 主表挂 ea_snapshot_clone（静态）')
        am = re.search(r'static stfs_status_t ea_snapshot_clone\(.*?\n\}', asm, re.S)
        check(am is not None and 'stfs_meta_snapshot_clone' in am.group(0),
              '05 ea_snapshot_clone → 40 stfs_meta_snapshot_clone（静态）')
        snapc = (REPO / '40-元数据引擎' / 'snapshot.c').read_text(encoding='utf-8')
        check('return STFS_ERR_NOT_SUPPORTED;' in snapc and 'mode == (uint32_t)STFS_CLONE_COW' in snapc,
              '40 COW 克隆在任何状态改动前如实拒 -4（静态）')
    finally:
        shutil.rmtree(work, ignore_errors=True)

    print(f'SUMMARY clone_consumer verdict={"PASS" if FAIL == 0 else "FAIL"} checks={PASS + FAIL} passed={PASS} failed={FAIL}')
    return 0 if FAIL == 0 else 1


if __name__ == '__main__':
    raise SystemExit(main())
