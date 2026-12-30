#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""build_ch_probe.py — 构建 tools/ch_probe（task-201 显式入口：空闲调度 + 移交协议探针）。

编 C0 的 6 个源（chunk_sched / chunk_handoff / chunk_write / chunk_read / chunk_index / lz4_block）
+ 探针本体 + 共用内存簇存储脚手架（C0/test/handoff_harness.h）。不碰 30/40/05，不需要设备。
产物落点可用 STFS_BUILD_OUT 指定。
"""
import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(REPO / 'verify'))
import stfs_pkg as pkg  # noqa: E402


def main() -> int:
    # ★task-227：压缩引擎的 6 个源已并入 40（C0 不再持有源码 —— 唯一实现点在 40-元数据引擎/）。
    eng = REPO / '40-元数据引擎'
    srcs = [eng / 'chunk_sched.c', eng / 'chunk_handoff.c', eng / 'chunk_write.c',
            eng / 'chunk_read.c', eng / 'chunk_index.c', eng / 'lz4_block.c']
    zig = pkg.find_zig(REPO)
    if not zig:
        raise SystemExit('找不到 zig')
    out = os.environ.get('STFS_BUILD_OUT')
    exe = Path(out) if out else HERE / 'build' / ('ch_probe' + ('.exe' if os.name == 'nt' else ''))
    exe.parent.mkdir(parents=True, exist_ok=True)
    os.environ.setdefault('ZIG_GLOBAL_CACHE_DIR', str(HERE / 'build' / 'zig-cache'))
    os.environ.setdefault('ZIG_LOCAL_CACHE_DIR', os.environ['ZIG_GLOBAL_CACHE_DIR'])
    cmd = [zig, 'cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-O2',
           '-I', str(eng), '-I', str(REPO / 'C0-压缩引擎' / 'test'),
           '-o', str(exe), str(HERE / 'ch_probe.c'), *[str(s) for s in srcs]]
    print(f'=== 构建 {exe.name}：{len(srcs)} 个 C0 源 + 探针本体 ===')
    return subprocess.run(cmd).returncode


if __name__ == '__main__':
    sys.exit(main())
