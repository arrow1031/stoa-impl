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
        "batch.c",
        "snapshot.c",
        "subvol.c",
        "subject.c",
        "handles.c",
        "names.c",
        "attrs.c",
        "attrs_sd.c",
        "dirhead.c",
        "dir.c",
        "view.c",
        "file.c",
        "predict.c",
        "event.c",
        "lock.c",
        "quota.c",
        "usn.c",
        "refcount.c",
        "refcount_store.c",
        # ★task-227：v4 压缩引擎并入 40（格式/语义的唯一实现点 —— 原 C0 独立小库）。
        #   chunk_read/chunk_write/lz4_block/chunk_index = map3 读写路径；chunk_sched = 空闲作业调度
        #   （驱动 D39 worker 的 tick 调用方）；chunk_handoff = 移交状态机（批准闸门）。
        "chunk_index.c",
        "chunk_read.c",
        "chunk_write.c",
        "chunk_sched.c",
        "chunk_handoff.c",
        "compress_queue.c",
        "lz4_block.c",
        # ★task-226：分配器位图快照（v5 尾追加 used_bitmap_cluster/clusters + crc32c_tail）。
        "used_bitmap.c",
    ],
    headers=["meta.h", "meta_internal.h", "stfs_meta_layout.h"],
      internal_headers=["meta_internal.h", "predict_internal.h", "chunk_index_internal.h", "chunk_read_internal.h", "chunk_write_internal.h",
                        "chunk_sched_internal.h", "chunk_handoff_internal.h", "lz4_block_internal.h",
                        "map3_internal.h"],
    tests=["test/test_main.c", "test/test_device.c"],
    # 六份实现都保持 freestanding 可编译（零 libc 依赖）：B0 的只读路径将来可复用
    uefi_sources=[
        "ledger.c",
        "txn.c",
        "cow.c",
        "batch.c",
        "snapshot.c",
        "subvol.c",
        "subject.c",
        "handles.c",
        "names.c",
        "attrs.c",
        "attrs_sd.c",
        "dirhead.c",
        "dir.c",
        "view.c",
        "file.c",
        "predict.c",
        "event.c",
        "lock.c",
        "quota.c",
        "usn.c",
        "refcount.c",
        "refcount_store.c",
        "used_bitmap.c",
        # ★2026-12-20（vm_smoke UEFI 探针红）：236a/compress 后 file.c 在 UEFI 构建下也引用
        #   chunk_* / lz4（stfs_meta_file_compress_handoff / file_cm_page_decode 等）⇒ 六源进 uefi_sources。
        "chunk_index.c",
        "chunk_read.c",
        "chunk_write.c",
        "chunk_sched.c",
        "chunk_handoff.c",
        "lz4_block.c",
        # ★2026-12-20（vm_smoke UEFI 探针红 2/2）：task-242 的 compress_queue.c 只进了 SPEC.sources；
        #   ledger.c:3551/3594 与 file.c:10201 引用 stfs_meta_compress_queue / stfs_meta_compress_job ⇒ 进 uefi_sources。
        "compress_queue.c",
    ],
    # B6（一块对一库、多系统同库）：opt-in 静态库产物 —— 同一份源码出 Windows/Linux/UEFI 三库。
    # 落点与命名见 `verify/stfs_pkg.py` 文件头；本项**只影响构建产物**，功能源码零改动。
    lib_targets=["windows-x86_64", "linux-x86_64", "uefi-x86_64"],
    includes=[_STORAGE_DIR, _SAFEPATH_DIR],
    link_only=[
        f"{_STORAGE_DIR}/storage.c",
        f"{_STORAGE_DIR}/storage_crc.c",
        f"{_STORAGE_DIR}/storage_badsector.c",
        f"{_STORAGE_DIR}/stfs_geo.c",
        f"{_STORAGE_DIR}/storage_smart.c",
        f"{_SAFEPATH_DIR}/safepath.c",
        f"{_SAFEPATH_DIR}/safepath_crc32c.c",
        # ★task-200：卷头 v3（格式化写它、认卷先判它；判定唯一实现在 20）
        f"{_SAFEPATH_DIR}/stfs_volhead.c",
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
        "STFS_META_FORMAT_VERSION": "5",
        "STFS_META_OBJ_ID_FIRST": "1",
        "STFS_META_LEDGER_EXT_BYTES": "288",
        "STFS_META_LEDGER_EXT_V4_BYTES": "264",
        "STFS_META_REFCOUNT_ENTRY_BYTES": "16",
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
        ("stfs_meta_ledger_ext_t", 288, "总账扩展记录（v5：尾追加已用簇位图快照指针 + crc32c_tail）"),
        ("stfs_meta_used_bitmap_head_t", 56, "已用簇位图快照头（v5）"),
        ("stfs_meta_used_bitmap_chunk_t", 16, "位图分块表条目（task-237）"),
        ("stfs_meta_refcount_entry_t", 16, "引用计数条目（盘上与内存同形）"),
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
# v1.30.0（2026-12-16）：租约自识别三例（hint=0 旧行为 / 同 hint 自识别 / 不同 hint 仍互斥）。
_LEASE_TEST_SOURCE = "test/test_lease_hint.c"
# ★task-227/236a/245：map3 压缩映射读/移交/改写/截断/extent/PACK 成员移交/收纳/clone（判据+变异见 docs §10/§11）。
_COMPRESS_TEST_SOURCE = "test/test_compress.c"
# ★task-241：批准记录**盘上 64 B 格式**（编解码 + 读回校验；纯函数）。
_APPROVAL_TEST_SOURCE = "test/test_approval_record.c"
# ★task-242（236d）：压缩待压作业队列表 + 与 csg_tick 的喂数/消费回路。
_QUEUE_TEST_SOURCE = "test/test_compress_queue.c"


def _extra_test_stage(pkg_root: Path, src_rel: str, label: str) -> int:
    import os
    import subprocess

    repo_root = pkg_root.parent
    src = pkg_root / src_rel
    if not src.is_file():
        print(f"\n=== [附加] {label}：缺 {src_rel} ===")
        return 2

    zig = pkg.find_zig(repo_root)
    if zig is None:
        print(f"\n=== [附加] {label}：找不到 zig（ZIG / PATH / .tools）===")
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
    print(f"\n=== [附加] {label}（独立可执行文件）===")
    proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8",
                          errors="replace")
    if proc.returncode != 0:
        print((proc.stdout or "") + (proc.stderr or ""))
        print(f"  FAIL  {label}编译/链接失败")
        return 1
    run = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8",
                         errors="replace")
    out = (run.stdout or "") + (run.stderr or "")
    if out.strip():
        print(out.rstrip())
    if run.returncode != 0:
        print(f"  FAIL  {label}未通过")
        return 1
    print(f"  OK    {label}通过")
    return 0


def _frame_size_stage(pkg_root: Path) -> int:
    """驱动共享构建口径的栈帧自检（H-12 / task-34，2026-12-31）。

    口径与 `windows-driver/drvbuild.py` 对共享 `40-元数据引擎/file.c` 的生产编译逐项对齐：
      · 默认优化级（**不带 -O**，即 -O0；-O2 下栈帧判据会静默失去牙）；
      · 目标 `x86_64-windows-msvc` + `-mcpu=baseline` + 同一组 freestanding/代码生成 flags；
      · `-Wno-everything` 后只打开 `-Wframe-larger-than=2048 -Werror=frame-larger-than`；
      · 只检查 `file.c` 这一个源（驱动共享构建的 `SHARED_STACK_LIMITED` 也只管它）。
    背景（b1319 编译失败）：fbd714b 在 file_map_emit_write_shard/batch_queue 栈上放了
    file_map_shard_t（≈3.4KB/1.6KB）——40 自己 build.py 没带该判据、测试也没暴露，
    直到驱动共享构建才红。这里产物写 build/frame-check 后删除，超限即 FAIL。
    """
    import os
    import subprocess

    repo_root = pkg_root.parent
    zig = pkg.find_zig(repo_root)
    if zig is None:
        print("\n=== [自检] 栈帧上限：找不到 zig（ZIG / PATH / .tools）===")
        return 2
    build_dir = pkg_root / "build" / "frame-check"
    build_dir.mkdir(parents=True, exist_ok=True)
    api = (repo_root / "fs-api-design").resolve()
    inc = ["-I", str(pkg_root), "-I", str(api), "-I", str((repo_root / "verify" / "fixtures").resolve())]
    for dep in SPEC.includes:
        inc += ["-I", str((repo_root / dep).resolve())]
    env = os.environ.copy()
    env.setdefault("ZIG_GLOBAL_CACHE_DIR", str(pkg_root / "build" / "zig-cache"))
    env.setdefault("ZIG_LOCAL_CACHE_DIR", env["ZIG_GLOBAL_CACHE_DIR"])
    cflags = ["-target", "x86_64-windows-msvc", "-mcpu=baseline", "-c", "-ffreestanding",
              "-fno-builtin", "-fno-stack-protector", "-mno-red-zone", "-fno-sanitize=all",
              "-Wno-everything", "-D_WIN64", "-Wframe-larger-than=2048",
              "-Werror=frame-larger-than"]
    out = build_dir / "file.o"
    print("\n=== [自检] 40/file.c 栈帧上限 2048 B（驱动共享构建口径：-O0 + x86_64-windows-msvc）===")
    cmd = [zig, "cc", *cflags, *inc, "-o", str(out), str(pkg_root / "file.c")]
    proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8",
                          errors="replace", env=env)
    try:
        out.unlink()
    except OSError:
        pass
    try:
        build_dir.rmdir()
    except OSError:
        pass
    if proc.returncode != 0:
        print("  FAIL  40-元数据引擎/file.c 栈帧超限（驱动共享构建会失败）：")
        print(((proc.stdout or "") + (proc.stderr or "")).rstrip())
        return 1
    print("  OK    40-元数据引擎/file.c 在驱动共享构建口径下栈帧全部 <= 2048 B")
    return 0


if __name__ == "__main__":
    _rc = pkg.build_cli(SPEC, Path(__file__).resolve().parent)
    if _rc == 0:
        _rc = _frame_size_stage(Path(__file__).resolve().parent)
    if _rc == 0 and "--skip-tests" not in sys.argv:
        _root = Path(__file__).resolve().parent
        _rc = _extra_test_stage(_root, _CAPACITY_TEST_SOURCE, "容量批次自测")
        if _rc == 0:
            _rc = _extra_test_stage(_root, _LEASE_TEST_SOURCE, "租约自识别三例")
        if _rc == 0:
            _rc = _extra_test_stage(_root, _COMPRESS_TEST_SOURCE, "map3 读/移交/改写/extent/PACK/收纳/clone（task-227/236a/245）")
        if _rc == 0:
            _rc = _extra_test_stage(_root, _APPROVAL_TEST_SOURCE, "批准记录落盘格式（task-241）")
        if _rc == 0:
            _rc = _extra_test_stage(_root, _QUEUE_TEST_SOURCE, "待压作业队列（task-242）")
    sys.exit(_rc)
