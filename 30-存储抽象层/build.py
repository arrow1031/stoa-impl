#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build.py — 动作 30（存储抽象层）构建 / 测试 / 静态检查
============================================================================
本文件只是**适配器**：六阶段构建与静态检查的实现在共享库
`verify/stfs_pkg.py`（实现仓基础设施，所有实现包复用）。

用法：
    python build.py                 # 构建 + 跑全部测试与检查
    python build.py --clean         # 先清 build/ 再构建
    python build.py --skip-tests    # 只编译与静态检查

依赖：Python ≥ 3.8；zig（ZIG 环境变量 / PATH / <仓库根>/.tools/ziglang/）；
      stfs.h（fs-api-design 子模块：git submodule update --init）。

与包 20 的差异（本包依赖包 20，见 meta 仓开发包的依赖表）：
    includes  —— 把 `20-兼容层与安全路径/` 加进 -I，直接 include 其冻结头
                 （`safepath.h` / `stfs_disk_layout.h`），不自建副本；
    link_only —— 测试要真跑包 20 的 L4 实现（扇区读写 + CRC32C + 入口表），
                 但那是包 20 的交付面，不计入本包的源与扫描清单。
"""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "verify"))
import stfs_pkg as pkg  # noqa: E402

_SAFEPATH_DIR = "20-兼容层与安全路径"

SPEC = pkg.PackageSpec(
    name="30-存储抽象层",
    sources=[
        "storage.c",
        "storage_crc.c",
        "storage_badsector.c",
        "storage_smart.c",
        # ★2026-12-16（几何与单位算术归库）：纯函数 TU —— 簇/扇区/字节换算、簇数上界、
        #   拒绝分类的唯一实现点。freestanding（无 IO / 无 libc / 不依赖 40），
        #   故同时进 uefi_sources，供 B0 与未来的 Linux 薄层直接复用。
        "stfs_geo.c",
    ],
    headers=["storage.h", "stfs_storage_layout.h", "stfs_geo.h"],
    # SSD 小优化 S2（TRIM/UNMAP）的取证用例在**独立 TU**里：
    # 由 test_main.c 的 run_test() 调 `stfs_test_discard_s2_run()` 并回填计数。
    tests=["test/test_main.c", "test/test_device.c", "test/test_discard_s2.c",
           "test/test_geo.c", "test/test_reentrant.c"],
    # 四份实现都保持 freestanding 可编译（零 libc 依赖）：B0 的只读路径将来可复用
    uefi_sources=[
        "storage.c",
        "storage_crc.c",
        "storage_badsector.c",
        "storage_smart.c",
        "stfs_geo.c",
    ],
    # B6（一块对一库、多系统同库）：opt-in 静态库产物 —— 同一份源码出 Windows/Linux/UEFI 三库。
    # 落点与命名见 `verify/stfs_pkg.py` 文件头；本项**只影响构建产物**，功能源码零改动。
    lib_targets=["windows-x86_64", "linux-x86_64", "uefi-x86_64"],
    includes=[_SAFEPATH_DIR, "verify/fixtures"],
    link_only=[
        f"{_SAFEPATH_DIR}/safepath.c",
        f"{_SAFEPATH_DIR}/safepath_crc32c.c",
    ],
    ac_prefix="AC-30",
    ac_first=1,
    ac_last=19,
    # —— 本包定义的磁盘格式（簇头 CRC32C + 分区级坏道位图）——
    format_header="stfs_storage_layout.h",
    format_constants={
        "STFS_STORAGE_FORMAT_VERSION": "1",
        "STFS_ST_SECTOR_BYTES": "512",
        "STFS_STORAGE_CLUSTER_HEAD_BYTES": "8",
        "STFS_STORAGE_DEFAULT_CLUSTER_SIZE": "4096",
        "STFS_STORAGE_MIN_CLUSTER_SIZE": "4096",
        "STFS_STORAGE_MAX_CLUSTER_SIZE": "65536",
        "STFS_STORAGE_MAX_SEGMENTS": "4",
        "STFS_STORAGE_EMERGENCY_RESERVE_PERMYRIAD": "500",
        "STFS_STORAGE_PERMYRIAD_BASE": "10000",
        "STFS_STORAGE_DEFAULT_DATA_START_LBA": "67393",
        "STFS_STORAGE_BITMAP_COVER_SECTORS": "4096",
        "STFS_STORAGE_BITMAP_BITS_BYTES": "512",
        "STFS_STORAGE_BITMAP_SHARD_SECTORS": "2",
        "STFS_STORAGE_BITMAP_HEADER_SECTORS": "1",
        "STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES": "1024",
    },
    struct_sizes=[
        ("stfs_storage_cluster_head_t", 8, "簇头部"),
        ("stfs_storage_bitmap_header_t", 72, "坏道位图头部"),
        ("stfs_storage_bitmap_shard_t", 1024, "坏道位图分片"),
    ],
    # 尺寸锚定规范常量而非字面量（AC 与 README 都以常量为准）
    size_anchor=("stfs_storage_bitmap_shard_t", "STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES"),
    # 本包特有的陈旧引用（全局黑名单见 stfs_pkg.DEFAULT_STALE）
    stale_tokens=(),
    meta_doc="30-存储抽象层/开发包.md",
)

if __name__ == "__main__":
    sys.exit(pkg.build_cli(SPEC, Path(__file__).resolve().parent))
