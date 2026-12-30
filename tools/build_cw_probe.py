#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""build_cw_probe.py — 构建 tools/cw_probe（v4 压缩写侧**显式发起**入口，诊断探针）。

只编 C0 的四个源（chunk_write / chunk_read / chunk_index / lz4_block）：探针不碰 30/40/05，
也不需要设备；产物落点可用 STFS_BUILD_OUT 指定。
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
    # task-234：六源已在 40（task-227 迁入）→ 与 build_ch_probe.py 同口径改指 40-元数据引擎/。
    eng = REPO / '40-元数据引擎'
    srcs = [eng / 'chunk_write.c', eng / 'chunk_read.c', eng / 'chunk_index.c',
            eng / 'lz4_block.c']
    zig = pkg.find_zig(REPO)
    if not zig:
        raise SystemExit('找不到 zig')
    out = os.environ.get('STFS_BUILD_OUT')
    exe = Path(out) if out else HERE / 'build' / ('cw_probe' + ('.exe' if os.name == 'nt' else ''))
    exe.parent.mkdir(parents=True, exist_ok=True)
    os.environ.setdefault('ZIG_GLOBAL_CACHE_DIR', str(HERE / 'build' / 'zig-cache'))
    os.environ.setdefault('ZIG_LOCAL_CACHE_DIR', os.environ['ZIG_GLOBAL_CACHE_DIR'])
    cmd = [zig, 'cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-O2',
           '-I', str(eng), '-o', str(exe), str(HERE / 'cw_probe.c'), *[str(s) for s in srcs]]
    print(f'=== 构建 {exe.name}：{len(srcs)} 个 40 压缩引擎源 + 探针本体 ===')
    return subprocess.run(cmd).returncode


if __name__ == '__main__':
    sys.exit(main())
