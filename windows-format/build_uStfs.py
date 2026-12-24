#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build_uStfs.py — 构建 uStfs.dll（Windows 格式化引擎薄 provider）
============================================================================
为什么薄：格式化实现只有一份（tools/d0_mkfs.c 的 mk_format + D0 的 d0_format_volume）。
本 DLL 用 **unity 包含** 复用那份源码（uStfs.c 里 #include "../tools/d0_mkfs.c"，
只把 main 改名），**不复制**任何格式化逻辑；工具侧改签名时本构建立即失败。

源闭包**不自己拼清单**：直接复用 tools/build_d0_mkfs.py 的 source_closure()
（同一份 verify/stfs_pkg.py 依赖解析 ⇒ 每源恰好编译一次、与 d0_mkfs 同一权威）。

用法：
    python windows-format/build_uStfs.py                 # 构建到 windows-format/build/uStfs.dll
    python windows-format/build_uStfs.py --print-sources
    python windows-format/build_uStfs.py --clean
"""

from __future__ import annotations

import argparse
import hashlib
import os
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
sys.path.insert(0, str(REPO / "verify"))
sys.path.insert(0, str(REPO / "tools"))

import stfs_pkg as pkg            # noqa: E402
import build_d0_mkfs as mkbuild   # noqa: E402  （只 import，不改它）

BUILD = Path(os.environ.get("STFS_FORMAT_BUILD_DIR", str(HERE / "build")))  # 2026-12-16: 可重定向（本机 ACL 拒 python 写本目录）
DLL_NAME = "uStfs.dll"


def plan(defines: list[str]) -> tuple[list[str], list[str], list[str]]:
    """返回 (源文件列表, -I 列表, 完整命令行)。"""
    srcs, inc = mkbuild.source_closure()
    # d0_mkfs.c 通过 unity include 进 uStfs.c，**不再单独编译**（否则 main/静态符号重复）。
    srcs = [s for s in srcs if Path(s).name != "d0_mkfs.c"]
    srcs.append(str(REPO / "tools" / "stfs_physdisk.c"))   # 物理盘访问（链接期需要）
    # ★2026-12-15（task-177）：3ae6c5e 把 d0_mkfs.c 的 GPT 写后自证/按 GPT 定位拆成独立
    #   源（d0_mkfs.c 只 include 头并调用 mk_gpt_postwrite_proof / mk_gpt_sim_bad_backup /
    #   mk_find_partition_gpt）。unity 只含 d0_mkfs.c 不带它们 ⇒ 不列这 2 源就 lld 报
    #   undefined symbol。与 build_d0_mkfs.py 的 tool_srcs 同一份链接单元。
    srcs.append(str(REPO / "tools" / "d0_mkfs_gpt_proof.c"))
    srcs.append(str(REPO / "tools" / "d0_mkfs_gpt_locate.c"))
    zig = pkg.find_zig(REPO)
    if not zig:
        raise SystemExit("找不到 zig：设 ZIG / 放进 PATH / 放到 <仓库根>/.tools/ziglang/")
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
           "-O2", "-shared", "-target", "x86_64-windows-gnu",
           "-I", str(HERE), "-I", str(REPO / "tools"), *inc]
    for d in defines:
        cmd.append("-D" + d)
    cmd += ["-o", str(BUILD / DLL_NAME), str(HERE / "uStfs.c"), *srcs]
    return srcs, inc, cmd


def fingerprint(cmd: list[str], srcs: list[str], inc: list[str]) -> str:
    """内容指纹（源+头+参数）：修 zig cc 不感知头文件变化的陈旧问题。"""
    h = hashlib.sha256()
    files = [Path(s) for s in srcs] + [HERE / "uStfs.c", Path(__file__)]
    for i in range(0, len(inc) - 1, 2):
        d = Path(inc[i + 1])
        if d.is_dir():
            files += sorted(d.glob("*.h"))
    for f in files:
        if f.is_file():
            h.update(f.name.encode())
            h.update(f.read_bytes())
    h.update(" ".join(cmd[1:]).encode())
    return h.hexdigest()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--defines", nargs="*", default=[], help="额外的 -D（ABI 变体等）")
    ap.add_argument("--print-sources", action="store_true")
    ap.add_argument("--clean", action="store_true")
    ap.add_argument("--force", action="store_true")
    a = ap.parse_args()

    srcs, inc, cmd = plan(a.defines)
    if a.print_sources:
        print("源（%d）：" % len(srcs))
        for s in srcs:
            print("  " + s)
        print("命令行：")
        print("  " + " ".join(cmd))
        return 0
    if a.clean:
        BUILD.mkdir(parents=True, exist_ok=True)
        for f in BUILD.glob("*"):
            if f.is_file():
                f.unlink()
        print("已清理 " + str(BUILD))
        return 0

    import subprocess
    BUILD.mkdir(parents=True, exist_ok=True)
    os.environ["ZIG_GLOBAL_CACHE_DIR"] = os.environ.get("STFS_ZIG_GLOBAL_CACHE", str(BUILD / "zig-cache"))
    dll = BUILD / DLL_NAME
    fp_file = BUILD / (DLL_NAME + ".hash")
    fp = fingerprint(cmd, srcs, inc)
    if not a.force and dll.is_file() and fp_file.is_file() and fp_file.read_text().strip() == fp:
        print("最新  %s（内容指纹未变，跳过重建）" % dll)
        return 0
    if dll.exists():
        dll.unlink()
    print("=== 构建 %s：%d 个闭包源 + uStfs.c（unity 含 d0_mkfs.c）===" % (DLL_NAME, len(srcs)))
    proc = subprocess.run(cmd)
    if proc.returncode != 0:
        print("[FAIL] 编译失败 rc=%d" % proc.returncode)
        return proc.returncode
    fp_file.write_text(fp + "\n", encoding="utf-8")
    print("OK  %s  (%d B)" % (dll, dll.stat().st_size))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
