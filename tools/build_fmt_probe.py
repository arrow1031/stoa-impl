#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""build_fmt_probe.py — 构建 tools/fmt_api_probe（库面 volume_format 离线探针）。

复用 build_d0_mkfs.py 的**同一份**闭包解析（不自己拼源清单），只换工具本体源。
产物落点可用 STFS_BUILD_OUT 指定（本机安全策略可能不允许写 tools/build/*.exe）。
"""
import os
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import build_d0_mkfs as b  # noqa: E402
import stfs_pkg as pkg      # noqa: E402


def main() -> int:
    srcs, inc = b.source_closure()
    zig = pkg.find_zig(b.REPO)
    if not zig:
        raise SystemExit('找不到 zig')
    out = os.environ.get('STFS_BUILD_OUT')
    exe = Path(out) if out else HERE / 'build' / ('fmt_api_probe' + ('.exe' if os.name == 'nt' else ''))
    exe.parent.mkdir(parents=True, exist_ok=True)
    os.environ.setdefault('ZIG_GLOBAL_CACHE_DIR', str(HERE / 'build' / 'zig-cache'))
    os.environ.setdefault('ZIG_LOCAL_CACHE_DIR', os.environ['ZIG_GLOBAL_CACHE_DIR'])
    cmd = [zig, 'cc', '-std=c11', '-Wall', '-Wextra', '-Wno-unused-function',
           '-I', str(HERE), *inc, '-o', str(exe),
           str(HERE / 'fmt_api_probe.c'), *srcs]
    print(f'=== 构建 {exe.name}：{len(srcs)} 个闭包源 + 探针本体 ===')
    return subprocess_run(cmd)


def subprocess_run(cmd):
    import subprocess
    return subprocess.run(cmd).returncode


if __name__ == '__main__':
    sys.exit(main())
