#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build_api_write_probe.py — 「公开 API 装配卷 ⇒ 真的能写」**端到端取证探针**的构建
============================================================================
归属：`stoa-impl/tools/`（共享工程工具；**不是**开发包交付面，**不参与门禁**）。

它与 `build_d0_discard_probe.py` 的关系：**同一份做法**（源集合 = 各包 `sources` 与
`link_only` 的**去重并集**，经 `verify/stfs_pkg.py` 的依赖权属校验），只是：
  · 把工具本体换成 `api_write_probe.c`（它直接用**公开 API 面** `stfs.h`）；
  · 故闭包里必须多出**05-API装配层**（`stfs_query_interface` / `stfs_ea_host_alloc_install`）
    与**70-文件块与分配**（宿主分配通道的**唯一空闲权威**）。
不存在"第二份实现"：40 的挂载 / 70 的分配器 / D0 的格式化 / 20 的设备打开都是**同一份源**。

用法：
    python tools/build_api_write_probe.py             # 构建到 tools/build/api_write_probe[.exe]
    python tools/build_api_write_probe.py --clean
    python tools/build_api_write_probe.py --print-sources
"""

from __future__ import annotations

import argparse
import os
import shutil

import _builddir  # 符号链接安全的构建目录清理（tools/_builddir.py，唯一实现）
import _srctable  # 手工源表对账（tools/_srctable.py，唯一实现）
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
VERIFY = REPO / "verify"
sys.path.insert(0, str(VERIFY))
import stfs_pkg as pkg  # noqa: E402

# 包清单：D0（卷结构）+ 05（公开 API 装配层）+ 20/30/40/50/70（它依赖的全部实现面）。
TOOL_PKGS = ("D0-卷与分区管理", "05-API装配层", "20-兼容层与安全路径",
             "30-存储抽象层", "40-元数据引擎", "50-日志体系与恢复",
             "70-文件块与分配")
# 2026-12-14：删掉本脚本自维护的 D0 四源子集 —— 本脚本的闭包早已由 `05-API装配层` 的
# link_only 带进 D0 的全部 7 个源（d0_volume/d0_selfdesc/d0_format_marker 都在），那张
# 手工四源表是**多余的**、且早已与 build_d0_mkfs 的清单漂移（注释还写着"同一份清单"）。
# 现在 D0 走 `SPEC.sources`（整包），不再有第二处手工子集。
SKIP_SOURCES = _srctable.SKIP_UEFI_PLATFORM

PROBE_SOURCE = "api_write_probe.c"
EXE_NAME = "api_write_probe"


def source_closure() -> tuple[list[str], list[str]]:
    """返回 (源文件绝对路径列表, -I 参数列表)。源集合＝去重后的闭包。"""
    specs, skipped = pkg.collect_specs(REPO)
    by_name = dict(specs)
    missing = [p for p in TOOL_PKGS if p not in by_name]
    if missing:
        raise SystemExit("缺实现包：" + "、".join(missing))
    for name, why in skipped:
        print(f"  （跳过 {name}：{why}）")

    graph = pkg.resolve_dependencies(specs)
    if not graph.ok:
        raise SystemExit("依赖权属校验未通过：\n  - " + "\n  - ".join(graph.violations))

    wanted: set[str] = set()
    for name in TOOL_PKGS:
        spec = by_name[name]
        wanted |= {f"{name}/{s}" for s in spec.sources}
        wanted |= set(spec.link_only)
    wanted -= set(SKIP_SOURCES)
    unknown = wanted - set(graph.dedup_sources)
    if unknown:
        raise SystemExit("以下源不在依赖图中：" + "、".join(sorted(unknown)))

    # **构建前对账**（2026-12-14）：本脚本已无手工子集 ⇒ 所有源应全部分类到"链接"。
    _srctable.enforce(TOOL_PKGS, by_name, wanted, excluded=SKIP_SOURCES,
                      script="tools/build_api_write_probe.py")

    srcs = sorted({str((REPO / s).resolve()) for s in wanted})
    api = pkg.find_api_dir(REPO / TOOL_PKGS[0])
    if not api:
        raise SystemExit("找不到 stfs.h（fs-api-design 子模块）：git submodule update --init")
    inc = ["-I", api, "-I", str(REPO / "verify" / "fixtures")]
    for name in TOOL_PKGS:
        inc += ["-I", str(REPO / name)]
        for dep in by_name[name].includes:
            inc += ["-I", str(REPO / dep)]
    return srcs, inc


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--clean", action="store_true")
    ap.add_argument("--print-sources", action="store_true")
    a = ap.parse_args()

    srcs, inc = source_closure()
    if a.print_sources:
        print(f"链接闭包：{len(srcs)} 个源")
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
    os.environ["ZIG_GLOBAL_CACHE_DIR"] = os.environ.get("STFS_ZIG_GLOBAL_CACHE", str(build / "zig-cache"))
    os.environ["ZIG_LOCAL_CACHE_DIR"] = os.environ.get("STFS_ZIG_LOCAL_CACHE", os.environ["ZIG_GLOBAL_CACHE_DIR"])

    # 2026-12-16: 同 build_stfs_use.py——产物落点可用 STFS_BUILD_OUT 指定
    _out = os.environ.get("STFS_BUILD_OUT")
    exe = Path(_out) if _out else build / (EXE_NAME + (".exe" if os.name == "nt" else ""))
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
           "-Wno-unused-function",
           "-I", str(HERE), *inc,
           "-o", str(exe), str(HERE / PROBE_SOURCE), *srcs]
    print(f"=== 构建 {exe.name}：{len(srcs)} 个源（去重后）+ 探针本体 ===")
    proc = subprocess.run(cmd)
    if proc.returncode != 0:
        return proc.returncode
    print(f"OK  {exe}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
