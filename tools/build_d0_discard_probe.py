#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build_d0_discard_probe.py — S2（TRIM/UNMAP）**接线取证探针**的构建
============================================================================
归属：`stoa-impl/tools/`（共享工程工具；**不是**开发包交付面，**不参与门禁**）。

它与 `build_d0_mkfs.py` 的关系：**同一份链接闭包**（D0 公开面 + 20/30/40/50 的
`sources` 与 `link_only` 去重并集），只是把工具本体换成 `d0_discard_probe.c`。
故不存在"第二份实现"：`d0_format_volume()` / 30 的 discard 闸门 / 20 的能力判定
都是**同一份源**编出来的。

用法：
    python tools/build_d0_discard_probe.py             # 构建到 tools/build/d0_discard_probe[.exe]
    python tools/build_d0_discard_probe.py --clean
    python tools/build_d0_discard_probe.py --print-sources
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

# 与 build_d0_mkfs.py **同一份**包清单与 D0 公开面清单（改一处必须两处同步改）。
TOOL_PKGS = ("D0-卷与分区管理", "20-兼容层与安全路径", "30-存储抽象层",
             "40-元数据引擎", "50-日志体系与恢复")
# ⚠️ 2026-11-13：漏了 d0_selfdesc.c ⇒ 链接期 undefined symbol（d0_format.c 的自述面）。
# ⚠️ 2026-12-14：**又漏** d0_format_marker.c ⇒ 链接期 undefined symbol: d0_marker_build。
#   同一类第二次 ⇒ 不再靠"加文件时顺手跑一次构建"：由 `tools/_srctable.py` 构建前对账，
#   D0 的每个自有源必须进下表或进排除表（带理由），漏 = 编译前红。
D0_TOOL_SOURCES = ("d0_format.c", "d0_part_table.c", "d0_guid.c", "d0_geometry.c",
                   "d0_selfdesc.c", "d0_format_marker.c")
#: D0 里**本工具不链接**的源（带理由）。
D0_TOOL_EXCLUDED = _srctable.D0_VOLUME_ACTION
#: 20 里不进本工具闭包的源（UEFI 平台包装）—— 理由与其余工具同一处。
SKIP_SOURCES = _srctable.SKIP_UEFI_PLATFORM

# 用 `fs-api-design/verify/consistency_check.py` 的口径做一致性双保险：
# 若哪天有人把 D0_TOOL_SOURCES 改了而这里没改，本脚本会在源集合校验时报错。
PROBE_SOURCE = "d0_discard_probe.c"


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
    wanted -= set(SKIP_SOURCES)
    unknown = wanted - set(graph.dedup_sources)
    if unknown:
        raise SystemExit("以下源不在依赖图中：" + "、".join(sorted(unknown)))

    # **构建前对账**（2026-12-14 根因解法）：漏一个源不再等链接期 undefined symbol。
    _srctable.enforce(
        TOOL_PKGS, by_name, wanted,
        excluded={**{f"D0-卷与分区管理/{k}": v for k, v in D0_TOOL_EXCLUDED.items()},
                  **SKIP_SOURCES},
        script="tools/build_d0_discard_probe.py")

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
    os.environ["ZIG_GLOBAL_CACHE_DIR"] = str(build / "zig-cache")
    os.environ["ZIG_LOCAL_CACHE_DIR"] = os.environ["ZIG_GLOBAL_CACHE_DIR"]

    exe = build / ("d0_discard_probe" + (".exe" if os.name == "nt" else ""))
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
