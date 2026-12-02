#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build.py — 动作 60（跨文件区）构建 / 测试 / 静态检查
============================================================================
本文件只是**适配器**：六阶段构建与静态检查的实现在共享库
`verify/stfs_pkg.py`（实现仓基础设施，所有实现包复用）。**新包不写构建逻辑。**

用法：
    python build.py                 # 构建 + 跑全部测试与检查
    python build.py --clean         # 先清 build/ 再构建
    python build.py --skip-tests    # 只编译与静态检查

本包声明要点：
    sources   —— **只列本项目真的落盘的文件**。
    ac_first  —— 本包**从 `.1` 起**：批 60-A 做 `AC-60.5`/`.6`/`.7`（权威判定三件套），
                 批 60-B 做 `AC-60.1`/`.2`/`.3`（分发管线），
                 批 60-C 做 `AC-60.4`/`.8`/`.9`（恢复表与移交窗口），
                 批 60-D 做 `AC-60.10`/`.11`/`.12`（移交原子性 / 区满 / 回收顺序）。
    ac_last   —— 区间 `[ac_first, ac_last]` 必须**逐条** `[x]`（防"挑着标"）。
"""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "verify"))
import stfs_pkg as pkg  # noqa: E402

SPEC = pkg.PackageSpec(
    name="60-跨文件区",
    sources=[
        "authority.c",
        "crossfile.c",
        "crossfile_atomic.c",
        "distribute.c",
        "recover_crossfile.c",
        "window.c",
        # AC-60.13：跨文件区日志区（盘上留痕 + 权威状态源）
        "xf_log.c",
    ],
    headers=["stfs_crossfile.h"],
    tests=[
        "test/test_authority.c",
        "test/test_distribute.c",
        "test/test_recover.c",
        "test/test_window.c",
        "test/test_xf_log.c",
    ],
    # 判定层 / 恢复表 / 窗口 / 分发层 / 移交原子层均保持 freestanding 可编译（零 libc 依赖）
    uefi_sources=[
        "authority.c",
        "crossfile.c",
        "crossfile_atomic.c",
        "distribute.c",
        "recover_crossfile.c",
        "window.c",
        "xf_log.c",
    ],
    includes=[],
    link_only=[],
    ac_prefix="AC-60",
    # 窗口 = **[1,13]**：批 60-D 做 `.10/.11/.12`；批 60-E 做 `.13`（盘上留痕 + 权威状态源）。
    ac_first=1,
    ac_last=13,
    # 测试二进制就是本包 AC 的证据源 ⇒ 要求逐条标记（阶段 3 会核对）
    ac_markers_required=True,
    # 批 60-E 起**定义**盘上格式：日志区头 + 32 B 记录（AC-60.13）。
    # 与 README 对拍：每个常量的**值**必须出现在 README.md 里（防文档与格式漂移）。
    format_header="stfs_crossfile.h",
    format_constants={
        "STFS_XF_LOG_FORMAT_VERSION": "1",
        "STFS_XF_LOG_REC_BYTES": "32",
        "STFS_XF_LOG_HEAD_BYTES": "64",
        "STFS_XF_LOG_SLOT_MAX": "64",
        "STFS_XF_REC_STATE_COMMITTED": "0",
        "STFS_XF_REC_STATE_DISTRIBUTED": "1",
        "STFS_XF_REC_STATE_CONFIRMED": "2",
        "STFS_XF_REC_STATE_COMPLETED": "3",
        "STFS_XF_REC_STATE_DANGLING": "4",
        "STFS_XF_REC_STATE_COUNT": "5",
    },
    struct_sizes=[],
    size_anchor=None,
    stale_tokens=(),
    meta_doc="60-跨文件区/开发包.md",
    # —— B6 库纪律（维护者架构：**一块对一库、多系统同库**）——
    # 一份源 → 每系统一份等价库：build/lib/60-<os>-<arch>.<ext>
    # （windows-x86_64.lib / linux-x86_64.a / uefi-x86_64.a；纯归档 zig ar，不链接）
    lib_targets=["windows-x86_64", "linux-x86_64", "uefi-x86_64"],
)

if __name__ == "__main__":
    sys.exit(pkg.build_cli(SPEC, Path(__file__).resolve().parent))
