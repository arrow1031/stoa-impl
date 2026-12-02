#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build_stfs_use.py — 宿主「设备承载模式」使用工具（`tools/stfs_use`）的构建
============================================================================
归属：`stoa-impl/tools/`（共享工程工具，归底层/协调）。

与 `tools/build.py` / `tools/build_d0_mkfs.py` 同一纪律：
    · `tools/` **不是开发包动作**（无 AC-*、不进 run_all），是宿主程序（可用 heap/printf）；
    · 但它只经**公开面**调用 20/30/40（不碰包内头，唯一例外见下）；
    · 源集合走共享库的**依赖解析**（`resolve_dependencies`）⇒ 每源恰好编译一次，
      与合练基座同一份权威（`10-公共约定` §14.1）。

**与既有两个构建脚本的唯一差别**：本工具要读物理盘，故链接闭包另加
`tools/stfs_physdisk.c`（**真盘护栏的唯一实现点**；`d0_mkfs` 也是链接它，
本工具**不新写第二套物理访问**）。`stfs_physdisk.c` 在非 Windows 上只编出
`NOT_SUPPORTED` 桩，故本构建在 Linux/macOS 上同样成立（CI 会编它）。

用法：
    python tools/build_stfs_use.py            # 构建到 tools/build/stfs_use[.exe]
    python tools/build_stfs_use.py --clean
    python tools/build_stfs_use.py --print-sources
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
import stfs_pkg as pkg  # noqa: E402

# 工具用到哪些实现包（其 sources + link_only 的**去重并集**就是链接闭包）
TOOL_PKGS = ("D0-卷与分区管理", "20-兼容层与安全路径", "30-存储抽象层",
             "40-元数据引擎", "50-日志体系与恢复", "70-文件块与分配")
# 70 的加入（批 70-F）：空闲空间权威归包 70 的**有状态分配器**，本工具的空闲面
# （`host.alloc_clusters`/`free_clusters`/`query_states`/`space_used`）全部接到它上面，
# 此前的"位图替身"已**同批移除** ⇒ 必须把 70 编进链接闭包，否则工具连不起来。
# D0 里参与本工具的源：**公开面**。`tools/stfs_physdisk.c`（真盘护栏的唯一实现点，
# 本工具只链接、不重写）用 D0 的 `d0_part_table.h` 做"分区数来源②（扇区 0 字节级解析）"，
# 故必须与 `build_d0_mkfs.py` 取**同一份** D0 源子集，不另造第二份解析。
# 不含 d0_volume.c（卷管理动作，本工具用不到）。
# 2026-11-11：补 d0_selfdesc.c —— D0 的 d0_format.c 现在调 d0_selfdesc_verify()（自述校验，
# 规则⑤的唯一实现点），而本表是**手工维护的子集** ⇒ 漏一个内部依赖只在**链接期**暴露
# （实测：lld-link undefined symbol d0_selfdesc_verify）。build_d0_mkfs.py 的同名表早已含它，
# 两处必须一致（本文件 :50 的注释就是这条纪律）。
D0_TOOL_SOURCES = ("d0_format.c", "d0_part_table.c", "d0_guid.c", "d0_geometry.c",
                   "d0_selfdesc.c")
# 20 里**不进**本工具闭包的源：UEFI 平台包装（宿主工具用不到，且 UEFI 类型头在宿主
# 编译下不可用）。
SKIP_SOURCES = {"20-兼容层与安全路径/safepath_platform_uefi.c"}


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
        if name == "D0-卷与分区管理":
            wanted |= {f"{name}/{s}" for s in D0_TOOL_SOURCES}
        else:
            wanted |= {f"{name}/{s}" for s in spec.sources}
        wanted |= set(spec.link_only)
    wanted -= SKIP_SOURCES
    unknown = wanted - set(graph.dedup_sources)
    if unknown:
        raise SystemExit("以下源不在依赖图中：" + "、".join(sorted(unknown)))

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
    # ★ 2026-11-13：排障用**可重复**的 -D 透传（原来只能手改脚本，而手改脚本会在
    #   "工具新鲜度"判据上留下'脚本坏了'的假象——上次就是这么误导人的）。
    #   用法：--define STFS_META_TRACE_CORRUPT --define FOO=1
    #   ⚠️ 带 -D 编出来的产物**不是门禁基线**：排障完请不带 --define 重编一次，
    #   否则门禁测的是"带追踪的工具"，与登记口径不符。
    ap.add_argument("--define", action="append", default=[], metavar="NAME[=VAL]",
                    help="额外 -D（排障用；带它编出的产物不是门禁基线）")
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
    os.environ["ZIG_GLOBAL_CACHE_DIR"] = str(build / "zig-cache")
    os.environ["ZIG_LOCAL_CACHE_DIR"] = os.environ["ZIG_GLOBAL_CACHE_DIR"]

    exe = build / ("stfs_use" + (".exe" if os.name == "nt" else ""))
    # 工具本体＝入口 + **真盘护栏的唯一实现点**（`stfs_physdisk.c`，与 d0_mkfs 同一份）。
    tool_srcs = [str(HERE / "stfs_use.c"), str(HERE / "stfs_physdisk.c")]
    extra = [f"-D{d}" for d in a.define]
    if extra:
        print("⚠️  带额外 -D 构建（排障档，**不是**门禁基线）：" + " ".join(extra))
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
           "-Wno-unused-function",
           *extra,
           "-I", str(HERE), *inc,
           "-o", str(exe), *tool_srcs, *srcs]
    print(f"=== 构建 {exe.name}：{len(srcs)} 个源（去重后）+ 工具本体"
          f"（{len(tool_srcs)} 个源） ===")
    proc = subprocess.run(cmd)
    if proc.returncode != 0:
        return proc.returncode
    print(f"OK  {exe}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
