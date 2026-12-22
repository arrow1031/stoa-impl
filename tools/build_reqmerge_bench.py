#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build_reqmerge_bench.py — 判据② 顺序请求合并的离线测量夹具（tools/reqmerge_bench.c）
============================================================================
归属：tools/（宿主工具；不是开发包动作、不进 run_all）。

与 build_stfs_use.py 同一纪律：源集合走共享库的依赖解析（每源恰好编译一次）。
本夹具只调 **30 的公开面**，所以链接闭包只取 20 + 30（不牵连 40/50/70/05）。

用法：
    python tools/build_reqmerge_bench.py
    python tools/build_reqmerge_bench.py --clean
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
from pathlib import Path

import _builddir
import _srctable  # 手工源表对账（tools/_srctable.py，唯一实现）

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
VERIFY = REPO / "verify"
sys.path.insert(0, str(VERIFY))
import stfs_pkg as pkg  # noqa: E402

TOOL_PKGS = ("20-兼容层与安全路径", "30-存储抽象层")
SKIP_SOURCES = _srctable.SKIP_UEFI_PLATFORM


def source_closure():
    specs, skipped = pkg.collect_specs(REPO)
    by_name = dict(specs)
    for name, why in skipped:
        print(f"  （跳过 {name}：{why}）")
    graph = pkg.resolve_dependencies(specs)
    if not graph.ok:
        raise SystemExit("依赖权属校验未通过：\n  - " + "\n  - ".join(graph.violations))
    wanted = set()
    for name in TOOL_PKGS:
        wanted |= {f"{name}/{s}" for s in by_name[name].sources}
        wanted |= set(by_name[name].link_only)
    wanted -= set(SKIP_SOURCES)
    srcs = sorted({str((REPO / s).resolve()) for s in wanted})
    api = pkg.find_api_dir(REPO / TOOL_PKGS[0])
    if not api:
        raise SystemExit("找不到 stfs.h（fs-api-design 子模块）：git submodule update --init")
    inc = ["-I", api]
    for name in TOOL_PKGS:
        inc += ["-I", str(REPO / name)]
        for dep in by_name[name].includes:
            inc += ["-I", str(REPO / dep)]
    return srcs, inc


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--clean", action="store_true")
    a = ap.parse_args()

    srcs, inc = source_closure()
    zig = pkg.find_zig(REPO)
    if not zig:
        raise SystemExit("找不到 zig：设 ZIG / 放进 PATH / 放到 <仓库根>/.tools/ziglang/")

    build = HERE / "build"
    if a.clean:
        _builddir.reset(build)
    build.mkdir(parents=True, exist_ok=True)
    os.environ["ZIG_GLOBAL_CACHE_DIR"] = str(build / "zig-cache")
    os.environ["ZIG_LOCAL_CACHE_DIR"] = os.environ["ZIG_GLOBAL_CACHE_DIR"]

    exe = build / ("reqmerge_bench" + (".exe" if os.name == "nt" else ""))
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
           "-Wno-unused-function",
           "-I", str(HERE), *inc,
           "-o", str(exe), str(HERE / "reqmerge_bench.c"), *srcs]
    print(f"=== 构建 {exe.name}：{len(srcs)} 个源（去重后）+ 夹具本体 ===")
    if subprocess.run(cmd).returncode != 0:
        return 1
    print(f"OK  {exe}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
