#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build.py — 动作 40（元数据引擎）构建 / 测试 / 静态检查
============================================================================
本文件只是**适配器**：六阶段构建与静态检查的实现在共享库
`verify/stfs_pkg.py`（实现仓基础设施，所有实现包复用）。

用法：
    python build.py                 # 构建 + 跑全部测试与检查
    python build.py --clean         # 先清 build/ 再构建
    python build.py --skip-tests    # 只编译与静态检查

依赖：Python ≥ 3.8；zig（ZIG 环境变量 / PATH / <仓库根>/.tools/ziglang/）；
      stfs.h（fs-api-design 子模块：git submodule update --init）。

与包 30 的差异（本包依赖包 30 与包 20）：
    includes  —— 把 `30-存储抽象层/` 与 `20-兼容层与安全路径/` 加进 -I，
                 直接 include 其冻结头（`storage.h` / `stfs_storage_layout.h` /
                 `safepath.h` / `stfs_disk_layout.h`），不自建副本；
    link_only —— 测试要真跑包 30 的存储层（簇读写 + 几何 + 坏道位图）与
                 包 20 的 L4（扇区读写 + CRC32C + 总账解析），
                 但那些是它们的交付面，不计入本包的源与扫描清单。
"""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "verify"))
import stfs_pkg as pkg  # noqa: E402

_STORAGE_DIR = "30-存储抽象层"
_SAFEPATH_DIR = "20-兼容层与安全路径"

SPEC = pkg.PackageSpec(
    name="40-元数据引擎",
    sources=[
        "ledger.c",
        "txn.c",
        "cow.c",
        "snapshot.c",
        "subvol.c",
        "subject.c",
        "handles.c",
        "names.c",
        "attrs.c",
        "dirhead.c",
        "dir.c",
        "file.c",
        "event.c",
    ],
    headers=["meta.h", "meta_internal.h", "stfs_meta_layout.h"],
    tests=["test/test_main.c", "test/test_device.c"],
    # 六份实现都保持 freestanding 可编译（零 libc 依赖）：B0 的只读路径将来可复用
    uefi_sources=[
        "ledger.c",
        "txn.c",
        "cow.c",
        "snapshot.c",
        "subvol.c",
        "subject.c",
        "handles.c",
        "names.c",
        "attrs.c",
        "dirhead.c",
        "dir.c",
        "file.c",
        "event.c",
    ],
    # B6（一块对一库、多系统同库）：opt-in 静态库产物 —— 同一份源码出 Windows/Linux/UEFI 三库。
    # 落点与命名见 `verify/stfs_pkg.py` 文件头；本项**只影响构建产物**，功能源码零改动。
    lib_targets=["windows-x86_64", "linux-x86_64", "uefi-x86_64"],
    includes=[_STORAGE_DIR, _SAFEPATH_DIR],
    link_only=[
        f"{_STORAGE_DIR}/storage.c",
        f"{_STORAGE_DIR}/storage_crc.c",
        f"{_STORAGE_DIR}/storage_badsector.c",
        f"{_STORAGE_DIR}/storage_smart.c",
        f"{_SAFEPATH_DIR}/safepath.c",
        f"{_SAFEPATH_DIR}/safepath_crc32c.c",
    ],
    ac_prefix="AC-40",
    ac_first=1,
    ac_last=13,
    # ★L5：验收矩阵「逐条 [x]」的显式豁免（不是默认关）。
    #   理由：AC-40 的勾选写在 meta 仓的开发包.md，而**该文件不在本实现仓的交付面内**
    #   （本仓只交付源码/测试/构建脚本）。当前 meta 文档缺 AC-40.13 的 [x]。
    #   撤销条件：meta 侧把 AC-40.13 勾成 [x]（或把它移出区间）后，删掉这一行即可。
    freeze_ac_exempt_reason=("meta 仓开发包.md 缺 AC-40.13 的 [x]；该文档不在本实现仓交付面内，"
                             "标记同步属 meta 侧动作"),
    # —— 本包定义的磁盘格式（总账 v2 扩展 + 元数据对象 + 三张表）——
    format_header="stfs_meta_layout.h",
    format_constants={
        "STFS_META_FORMAT_VERSION": "3",
        "STFS_META_OBJ_ID_FIRST": "1",
        "STFS_META_LEDGER_EXT_BYTES": "248",
        "STFS_META_LEDGER_EXT_SLOTS": "2",
        "STFS_META_LABEL_BYTES": "64",
        "STFS_META_NAME_BYTES": "255",
        "STFS_META_DIRENT_NAME_BYTES": "765",
        "STFS_META_SNAPSHOT_CAPACITY": "16",
        "STFS_META_SUBVOL_CAPACITY": "16",
        "STFS_META_SNAPSHOT_ENTRY_BYTES": "320",
        "STFS_META_SUBVOL_ENTRY_BYTES": "312",
        "STFS_META_JOURNAL_LIMIT_PERMYRIAD": "100",
        "STFS_META_PERMYRIAD_BASE": "10000",
        "STFS_META_CHECKPOINT_MIN_SECONDS": "1800",
        "STFS_META_CHECKPOINT_MAX_SECONDS": "3600",
        "STFS_META_OBJECT_HEAD_BYTES": "72",
        "STFS_META_OBJECT_MAX_CLUSTERS": "128",
        "STFS_META_TABLE_HEAD_BYTES": "48",
        "STFS_META_SUBJECT_ENTRY_BYTES": "128",
    },
    struct_sizes=[
        ("stfs_meta_ledger_ext_t", 248, "总账扩展记录（v3：+next_obj_id）"),
        ("stfs_meta_object_head_t", 72, "元数据对象头"),
        ("stfs_meta_table_head_t", 48, "元数据表容器头"),
        ("stfs_meta_subject_entry_t", 128, "主体表条目"),
        ("stfs_meta_snapshot_entry_t", 320, "快照表条目"),
        ("stfs_meta_subvol_entry_t", 312, "子卷表条目"),
    ],
    # 尺寸锚定规范常量而非字面量（AC 与 README 都以常量为准）
    size_anchor=("stfs_meta_ledger_ext_t", "STFS_META_LEDGER_EXT_BYTES"),
    # 本包特有的陈旧引用（全局黑名单见 stfs_pkg.DEFAULT_STALE）
    stale_tokens=(),
    meta_doc="40-元数据引擎/开发包.md",
)

# ============================================================================
# 附加阶段：容量批次自测（`test/test_capacity.c`）
# ============================================================================
#
# 为什么不放进 `SPEC.tests`：`verify/stfs_pkg.py` 的 `tests` 是"**同一个**可执行
# 文件的多份源"，而 `test/test_main.c` 里已经有 `main()`（容量批次不得改它）——
# 两份 `main()` 必然链接冲突。因此这里单独编一个可执行文件并**单独运行**：
# 退出码非零即整包构建失败（**不允许静默通过**）。
#
# 本阶段只在主阶段全绿之后跑（主阶段红了就没必要再跑附加自测）。

_CAPACITY_TEST_SOURCE = "test/test_capacity.c"


def _capacity_extra_stage(pkg_root: Path) -> int:
    import os
    import subprocess

    repo_root = pkg_root.parent
    src = pkg_root / _CAPACITY_TEST_SOURCE
    if not src.is_file():
        print(f"\n=== [附加] 容量自测：缺 {_CAPACITY_TEST_SOURCE} ===")
        return 2

    zig = pkg.find_zig(repo_root)
    if zig is None:
        print("\n=== [附加] 容量自测：找不到 zig（ZIG / PATH / .tools）===")
        return 2

    build_dir = pkg_root / "build"
    build_dir.mkdir(parents=True, exist_ok=True)
    api = (repo_root / "fs-api-design").resolve()
    inc = ["-I", str(pkg_root), "-I", str(api)]
    for dep in SPEC.includes:
        inc += ["-I", str((repo_root / dep).resolve())]

    exe_suffix = ".exe" if os.name == "nt" else ""
    exe = build_dir / f"stfs_meta_capacity_test{exe_suffix}"
    cflags = ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror"]
    objs = [str((repo_root / s).resolve()) for s in SPEC.link_only]
    cmd = [zig, *cflags, *inc, "-o", str(exe),
           str(src),
           str(pkg_root / "test/test_device.c"),   # 错误注入设备（tdev_* 的唯一实现点）
           *[str(pkg_root / s) for s in SPEC.sources],
           *objs]
    print("\n=== [附加] 容量批次自测（独立可执行文件）===")
    proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8",
                          errors="replace")
    if proc.returncode != 0:
        print((proc.stdout or "") + (proc.stderr or ""))
        print("  FAIL  容量自测编译/链接失败")
        return 1
    run = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8",
                         errors="replace")
    out = (run.stdout or "") + (run.stderr or "")
    if out.strip():
        print(out.rstrip())
    if run.returncode != 0:
        print("  FAIL  容量批次自测未通过")
        return 1
    print("  OK    容量批次自测通过")
    return 0


if __name__ == "__main__":
    _rc = pkg.build_cli(SPEC, Path(__file__).resolve().parent)
    if _rc == 0 and "--skip-tests" not in sys.argv:
        _rc = _capacity_extra_stage(Path(__file__).resolve().parent)
    sys.exit(_rc)
