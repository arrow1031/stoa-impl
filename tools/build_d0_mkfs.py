#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build_d0_mkfs.py — 宿主格式化工具（`tools/d0_mkfs`）的构建
============================================================================
归属：`stoa-impl/tools/`（共享工程工具，归底层/统筹）。

为什么单独一个构建脚本、而不走 `PackageSpec` 六阶段：
    `tools/` **不是开发包动作**（没有 AC-*、不进 `run_all` 的逐包验收），
    它是**宿主程序**：允许 heap/printf，也不需要 UEFI 双编译与冻结核验。
    但它**必须**：
      · 只经公开面调用 D0/20/30/40/50（不碰包内头）；
      · 源集合走共享库的**依赖解析**（`resolve_dependencies`）⇒ 每源恰好编译一次，
        与合练基座同一份权威——不自己拼清单（`10-公共约定` §14.1）。

与 `tools/build.py` 的关系：同一份闭包源码集合，**另加 D0 的公开面**
（`D0-卷与分区管理/d0_format.c` / `d0_part_table.c` / `d0_guid.c` / `d0_geometry.c`）。
D0 的这几个源是 `D0` 包 `SPEC.sources` 的子集 ⇒ 仍然"每源恰好编译一次"，
不产生第二份实现。

用法：
    python tools/build_d0_mkfs.py            # 构建到 tools/build/d0_mkfs[.exe]
    python tools/build_d0_mkfs.py --clean
    python tools/build_d0_mkfs.py --print-sources
"""

from __future__ import annotations

import argparse
import hashlib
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
TOOL_PKGS = ("D0-卷与分区管理", "20-兼容层与安全路径", "30-存储抽象层",
             "40-元数据引擎", "50-日志体系与恢复")
# D0 里参与本工具的源：**公开面**（卷结构摆位/产出 + 分区表 + GUID + 几何）。
# 不含 d0_volume.c（卷管理动作，格式化路径用不到）。
D0_TOOL_SOURCES = ("d0_format.c", "d0_part_table.c", "d0_guid.c", "d0_geometry.c",
                   "d0_selfdesc.c",
                   # 1a：marker 构造/自校验 + 补全动作的输入检查（纯函数，--resume 用）。
                   "d0_format_marker.c")
#: D0 里**本工具不链接**的源（带理由；`tools/_srctable.py` 要求 D0 每个自有源二选一：
#: 进链接表，或进排除表并写理由）。
D0_TOOL_EXCLUDED = _srctable.D0_VOLUME_ACTION
#: 20 里不进本工具闭包的源（UEFI 平台包装）—— 理由与其余工具同一处。
SKIP_SOURCES = _srctable.SKIP_UEFI_PLATFORM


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
        script="tools/build_d0_mkfs.py")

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


def inputs_fingerprint(srcs, inc, extra):
    """内容指纹：闭包全部 .c 源 + 所有 -I 目录内的 *.h + 工具本体源 + 编译参数。

    修构建陈旧：zig cc 单次直编不保证感知头文件变化（实测：改 d0_selfdesc.h 的
    STFS_VOLHEAD_MAGIC/头文件常量后重跑本脚本 rc=0 但 exe 未重链；R-05 已删 D0_VBR_OEM_ID）。这里把内容 hash（不用时间戳，
    避免触摸/检出造成假变更或漏变更）落盘在 build 目录，任一源/头/参数内容变化即
    失效重建。
    """
    h = hashlib.sha256()
    files = [Path(s) for s in srcs]
    files += [HERE / "d0_mkfs.c", HERE / "stfs_physdisk.c", HERE / "d0_mkfs_gpt_proof.c",
              HERE / "d0_mkfs_gpt_locate.c", HERE / "d0_mkfs_gpt_proof.h",
              HERE / "d0_mkfs_gpt_locate.h", Path(__file__)]
    hdrs = []
    for i in range(0, len(inc) - 1, 2):
        d = Path(inc[i + 1])
        if d.is_dir():
            hdrs.extend(sorted(d.glob("*.h")))
    seen = set()
    for f in files + hdrs:
        rp = f.resolve()
        if rp in seen or not rp.is_file():
            continue
        seen.add(rp)
        h.update(str(rp).encode())
        h.update(rp.read_bytes())
    for x in extra:
        h.update(x.encode())
    return h.hexdigest()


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

    # 优化档：**默认不翻**（与各包 build.py 同一纪律，见 OPT_ARG_HELP）。
    opt_flags = [f"-O{a.opt}"] if a.opt else []
    opt_tag = f"_o{a.opt}" if a.opt else ""
    # ★2026-12-09：产物落点可用 STFS_BUILD_OUT 指定。本机安全策略会让写 tools/build/*.exe
    #   直接 PermissionError（文件不只读、也没被占用），硬编码落点等于这条构建不可用。
    _out = os.environ.get("STFS_BUILD_OUT")
    exe = Path(_out) if _out else build / ("d0_mkfs" + opt_tag + (".exe" if os.name == "nt" else ""))
    # 工具本体（**两个源**：入口 + 物理盘访问/真盘护栏）。`stfs_physdisk.c` 走非 Windows
    # 分支时只编出 `NOT_SUPPORTED` 桩，故本构建在 Linux/macOS 上同样成立（CI 会编它）。
    tool_srcs = [str(HERE / "d0_mkfs.c"), str(HERE / "stfs_physdisk.c"),
                 str(HERE / "d0_mkfs_gpt_proof.c"), str(HERE / "d0_mkfs_gpt_locate.c")]
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
           "-Wno-unused-function", *opt_flags,
           "-I", str(HERE), *inc,
           "-o", str(exe), *tool_srcs, *srcs]
    # 头文件依赖感知（修"假绿"根因）：内容指纹未变且 exe 存在 → 跳过；
    # 否则先删旧 exe 再重建（构建失败时绝不留陈旧 exe，失败即红而非假绿）。
    hash_file = build / ("d0_mkfs" + opt_tag + ".hash")
    fp = inputs_fingerprint(srcs, inc, cmd[1:])
    if exe.is_file() and hash_file.is_file() and hash_file.read_text().strip() == fp:
        # ★2026-12-03：跳过重建时必须**刷新 mtime**。
        #   门禁的"工具新鲜度"判据是**按 mtime** 比的（产物不得早于链接闭包里的任何源），
        #   而这里按**内容指纹**跳过 ⇒ 源改了但产物字节没变时 mtime 停在旧值 ⇒
        #   判据永远判"陈旧"，人被迫反复重跑门禁（实测：一次 1.5 小时）。
        #   touch 不是撒谎：此刻若真重编，产出的就是这些字节。
        import os as _os
        import time as _time

        _os.utime(exe, (_time.time(), _time.time()))
        print(f"最新  {exe}（源/头/参数内容指纹未变，跳过重建；mtime 已刷新以对齐门禁判据）")
        return 0
    if exe.exists():
        exe.unlink()
    print(f"=== 构建 {exe.name}：{len(srcs)} 个源（去重后）+ 工具本体"
          f"（{len(tool_srcs)} 个源）{('  -O' + a.opt) if a.opt else '  （未指定优化档）'} ===")
    proc = subprocess.run(cmd)
    if proc.returncode != 0:
        return proc.returncode
    hash_file.write_text(fp + "\n")
    print(f"OK  {exe}")
    return 0


if __name__ == "__main__":
    sys.exit(main())