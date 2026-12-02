#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build_adversarial_probe.py — 对抗性探针（`tools/adversarial_probe.c`）的构建
============================================================================
归属：`stoa-impl/tools/`（共享工程工具，归底层/协调）。

与 `tools/build_d0_mkfs.py` 的关系：**完全同一份源闭包**（D0 + 20 + 30 + 40 + 50 的
`SPEC.sources ∪ link_only` 去重并集）——本脚本**不自己拼清单**（`10-公共约定` §14.1），
直接复用 `build_d0_mkfs.source_closure()`。因此探针与镜像工具、D0 格式化工具
**看到的库代码逐字节一致**，不存在"第二份实现"。

用法：
    python tools/build_adversarial_probe.py            # 构建到 tools/build/adversarial_probe[.exe]
    python tools/build_adversarial_probe.py --clean
    python tools/build_adversarial_probe.py --print-sources
"""

from __future__ import annotations

import argparse
import os
import shutil

import _builddir  # 符号链接安全的构建目录清理（tools/_builddir.py，唯一实现）
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
VERIFY = REPO / "verify"
sys.path.insert(0, str(VERIFY))
sys.path.insert(0, str(HERE))
import stfs_pkg as pkg            # noqa: E402
import build_d0_mkfs as base      # noqa: E402


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--clean", action="store_true")
    ap.add_argument("--print-sources", action="store_true")
    a = ap.parse_args()

    srcs, inc = base.source_closure()
    if a.print_sources:
        print(f"链接闭包（复用 build_d0_mkfs）：{len(srcs)} 个源")
        for s in srcs:
            print("    " + s.replace(str(REPO) + os.sep, ""))
        return 0

    zig = pkg.find_zig(REPO)
    if not zig:
        raise SystemExit("找不到 zig：设 ZIG / 放进 PATH / 放到 <仓库根>/.tools/ziglang/")

    build = HERE / "build"
    if a.clean:
        _builddir.reset(build)
    build.mkdir(parents=True, exist_ok=True)
    os.environ["ZIG_GLOBAL_CACHE_DIR"] = str(build / "zig-cache")
    os.environ["ZIG_LOCAL_CACHE_DIR"] = os.environ["ZIG_GLOBAL_CACHE_DIR"]

    exe = build / ("adversarial_probe" + (".exe" if os.name == "nt" else ""))
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1",
           "-I", str(HERE), *inc,
           "-o", str(exe), str(HERE / "adversarial_probe.c"), *srcs]
    print(f"=== 构建 {exe.name}：{len(srcs)} 个源（与 D0 工具同一闭包）+ 探针本体 ===")
    proc = subprocess.run(cmd)
    if proc.returncode != 0:
        return proc.returncode
    print(f"OK  {exe}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
