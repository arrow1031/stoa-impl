#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build.py — 宿主侧镜像工具（`tools/`）的构建
============================================================================
归属：`stoa-impl/tools/`（共享工程工具，归底层/统筹）。

为什么单独一个构建脚本、而不走 `PackageSpec` 六阶段：
    `tools/` **不是开发包动作**（没有 AC-*、不进 `run_all` 的逐包验收），
    它是**宿主程序**：允许 heap/printf，也不需要 UEFI 双编译与冻结核验。
    但它**必须**：
      · 只经公开面调用 20/30/40/50（不碰包内头）；
      · 源集合走共享库的**依赖解析**（`resolve_dependencies`）⇒ 每源恰好编译一次，
        与合练基座同一份权威——不自己拼清单（`10-公共约定` §14.1）。

用法：
    python tools/build.py            # 构建到 tools/build/stfs_image[.exe]
    python tools/build.py --clean    # 先清 build/
    python tools/build.py --print-sources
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

# 工具用到哪些实现包（其 sources + link_only 的**去重并集**就是链接闭包）
TOOL_PKGS = ("20-兼容层与安全路径", "30-存储抽象层", "40-元数据引擎", "50-日志体系与恢复")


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
    unknown = wanted - set(graph.dedup_sources)
    if unknown:
        raise SystemExit("以下源不在依赖图中：" + "、".join(sorted(unknown)))

    # **构建前对账**（2026-12-14）：本脚本不维护手工子集（整包 sources 全收），这条是
    # 防将来有人加子集时又"静默漏"一只源 —— 漏了在编译前就被点名。
    _srctable.enforce(TOOL_PKGS, by_name, wanted, script="tools/build.py")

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
    ap.add_argument("--print-sources", action="store_true")
    pkg.add_opt_argument(ap)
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

    # 优化档：**默认不翻**（与各包 build.py 同一纪律）。宿主工具是"发布形态"，
    # 但翻默认档要等 -O2 对照步全绿后再定，故此处只提供显式 `--opt`。
    opt_flags = [f"-O{a.opt}"] if a.opt else []
    opt_tag = f"_o{a.opt}" if a.opt else ""
    # 2026-12-16: 同 build_stfs_use.py——产物落点可用 STFS_BUILD_OUT 指定（本机 tools/build 的 ACL 拒 python 写）
    _out = os.environ.get("STFS_BUILD_OUT")
    exe = Path(_out) if _out else build / ("stfs_image" + opt_tag + (".exe" if os.name == "nt" else ""))
    _real_out = exe
    if not _out:
        exe = exe.with_name(exe.name + ".new")
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", *opt_flags,
           "-I", str(HERE), *inc,
           "-o", str(exe), str(HERE / "stfs_image.c"), *srcs]
    print(f"=== 构建 {exe.name}：{len(srcs)} 个源（去重后）+ 工具本体"
          f"{('  -O' + a.opt) if a.opt else '  （未指定优化档）'} ===")
    proc = subprocess.run(cmd)
    if proc.returncode != 0:
        return proc.returncode
    if not _out:
        import shutil
        try:
            shutil.copyfile(exe, _real_out)
        except PermissionError:
            subprocess.run(["powershell", "-NoProfile", "-Command", "Copy-Item -Force '%s' '%s'" % (exe, _real_out)], check=True)
        exe = _real_out
    print(f"OK  {exe}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
