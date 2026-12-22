#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build.py — 动作 50（日志体系与恢复）构建 / 测试 / 静态检查
============================================================================
本文件只是**适配器**：六阶段构建与静态检查的实现在共享库
`verify/stfs_pkg.py`（实现仓基础设施，所有实现包复用）。**新包不写构建逻辑。**

用法：
    python build.py                 # 构建 + 跑全部测试与检查
    python build.py --clean         # 先清 build/ 再构建
    python build.py --skip-tests    # 只编译与静态检查

依赖：Python ≥ 3.8；zig（ZIG 环境变量 / PATH / <仓库根>/.tools/ziglang/）；
      stfs.h（fs-api-design 子模块：git submodule update --init）。

本批（环节2 第三批）的声明要点：
    includes  —— 把 `20`/`30`/`40` 加进 -I，直接 include 它们的冻结头
                 （`safepath.h` / `stfs_disk_layout.h` / `storage.h` /
                  `stfs_storage_layout.h` / `meta.h` / `stfs_meta_layout.h`），
                 另加 `verify/fixtures`（**共用夹具**：卷参数唯一来源）。
    link_only —— 测试要真跑包 30 的存储层（簇读写 + 几何）与包 20 的
                 L4（扇区 IO + CRC32C）以及包 40 的总账装载/降级链；
                 它们**不算本包的交付面**，一个源只有一个所有者（公共约定 §14）。
    sources   —— **只列本批真的落盘的文件**（开发包里的文件清单是目标形态，
                 未落盘的源写进 sources 会让构建直接失败）。
"""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "verify"))
import stfs_pkg as pkg  # noqa: E402

_SAFEPATH_DIR = "20-兼容层与安全路径"
_STORAGE_DIR = "30-存储抽象层"
_META_DIR = "40-元数据引擎"
# 本批（50-B）新增：`AC-50.4` 的分配序列检查要跑在包 70 的**真实空闲池**上
#   （`stfs_alloc_pick()` 在 `70-文件块与分配/alloc.c`）。包 70 只作**依赖面**：
#   它进 `includes`（拿它的公开头 `stfs_block_alloc.h`）与 `link_only`
#   （"依赖但不属本包交付面"，公共约定 §14.1/§14.4）。
_BLOCK_DIR = "70-文件块与分配"
_FIXTURES_DIR = "verify/fixtures"

def _meta_sources():
    """照抄包 40 的 `SPEC.sources`（**唯一清单来源**，不手抄）。

    2026-12-16（件187 第二笔的连带）：本包原来**手抄** 40 的源清单，E0 批次给 40 加了
    `refcount.c` / `refcount_store.c` 却没同步 ⇒ 链接期 `undefined symbol: stfs_meta_refcount_*`。
    手抄清单是四处同型的洞（05 / 50 / D0 / A0），一律改成从 40 的 SPEC 推导：
    40 加一条源 ⇒ 本包自动跟上，不可能再漏。
    """
    import importlib.util

    p = Path(__file__).resolve().parent.parent / _META_DIR / "build.py"
    s = importlib.util.spec_from_file_location("stfs_pkg40_build", p)
    m = importlib.util.module_from_spec(s)
    s.loader.exec_module(m)
    return [f"{_META_DIR}/{n}" for n in m.SPEC.sources]


SPEC = pkg.PackageSpec(
    name="50-日志体系与恢复",
    sources=[
        "journal_layout.c",
        "journal_alloc.c",
        "layer.c",
        "recover.c",
        "checkpoint.c",
        "recover_shard.c",
        # J6/J7：L4 盘上事件日志的排空器（走 20 的 §3b 三原语；本层不解析事件区布局）。
        "event_drain.c",
    ],
    headers=["journal.h", "stfs_journal_layout.h"],
    # 测试源。**共用夹具的实现**已在 `link_only` 里声明（见下）——它不属于任何实现包，
    #   语义正是"依赖但不属本包交付面"。共享设施源由 `check_deps.py` 单独校验存在性
    #   （A/B 段的"一包一主"查不到它）。裁定见 `COORDINATION.md` §7 #35/#38。
    tests=[
        "test/test_main.c",
        "test/test_checkpoint.c",
        # 本批（50-B / 50-A）新增两条用例，各自无 main、由 test_main.c 各加一行调用：
        #   · test_alloc_seq.c     —— `AC-50.4` 分配序列检查（50 plan_alloc × 70 真实空闲池）
        #   · test_shard_partial.c —— `AC-50.11` 片内部分坏道（反应式：真实读失败只丢一个日志区）
        "test/test_alloc_seq.c",
        "test/test_shard_partial.c",
        # 本批（尾巴流 W1/W2）新增两条用例，各自无 main、由 test_main.c 各加一行调用：
        #   · test_bad_cluster_input.c —— `AC-50.11` 的**输入侧**（带坏簇来源：能查到 ⇒ 提前跳过）
        #   · test_zone_plan.c        —— `W2` 区域划分的**消费侧**（划分归 30，50 只消费）
        "test/test_bad_cluster_input.c",
        "test/test_zone_plan.c",
        # B7 收口：负向字节 fixture（头前缀 entry_stride 错 ⇒ CORRUPT，不是 NOT_SUPPORTED）。
        "test/test_b7_width.c",
        # J6/J7：L4 事件排空器（自足夹具；判据见文件头）。
        "test/test_event_drain.c",
    ],
    # 两份实现都保持 freestanding 可编译（零 libc 依赖）：B0 的只读诊断路径将来可复用
    uefi_sources=[
        "journal_layout.c",
        "journal_alloc.c",
        "layer.c",
        "recover.c",
        "checkpoint.c",
        "recover_shard.c",
        "event_drain.c",
    ],
    # B6（一块对一库、多系统同库）：opt-in 静态库产物 —— 同一份源码出 Windows/Linux/UEFI 三库。
    # 落点与命名见 `verify/stfs_pkg.py` 文件头；本项**只影响构建产物**，功能源码零改动。
    lib_targets=["windows-x86_64", "linux-x86_64", "uefi-x86_64"],
    includes=[_SAFEPATH_DIR, _STORAGE_DIR, _META_DIR, _BLOCK_DIR, _FIXTURES_DIR],
    link_only=[
        # 共享工程设施（无所有者包）：**依赖但不属本包交付面**。
        # 存在性由 `check_deps.py` 的 `check_shared_refs()` 校验（公共约定 §14.1）。
        f"{_FIXTURES_DIR}/stfs_fixture.c",
        f"{_SAFEPATH_DIR}/safepath.c",
        f"{_SAFEPATH_DIR}/safepath_crc32c.c",
        # ★task-207 连带（基点 024db5f 的六包门禁红点）：40 的 ledger.c / D0 的 d0_format.c 调
        #   stfs_volhead_*，而 05/50 的 link_only 手抄 20 的源时漏了 task-200 新增的
        #   stfs_volhead.c ⇒ 链接期 undefined symbol。补上这一条（不改产品源码）。
        f"{_SAFEPATH_DIR}/stfs_volhead.c",
        f"{_STORAGE_DIR}/storage.c",
        f"{_STORAGE_DIR}/storage_crc.c",
        f"{_STORAGE_DIR}/storage_badsector.c",
        f"{_STORAGE_DIR}/stfs_geo.c",
        f"{_STORAGE_DIR}/storage_smart.c",
        # 40 的**整份源清单**：`*_meta_sources()` 从 40 自己的 `SPEC.sources` 推导（不是手抄）。
        # 40 的 ledger.c 会调 file/dir/... 与 lock/quota/usn/refcount ⇒ 依赖面只能带齐，
        # 少一条就是链接期 undefined（历史上已栽过三次：lock / quota / usn）。
        *_meta_sources(),
        # 包 70 的分配入口（`stfs_alloc_pick()` / `stfs_alloc_cluster_usable()`）：
        #   `AC-50.4` 的序列检查必须在**70 的真实空闲池**上跑，故本包只作依赖面链接它。
        f"{_BLOCK_DIR}/alloc.c",
    ],
    ac_prefix="AC-50",
    ac_first=1,
    # ⚠️ 本批（环节2 第三批 · **检查点 / 恢复重放 / 分片扫描**）做到
    #    `AC-50.8`（检查点自上而下推进、中断后树自洽）+ `AC-50.10`（断电后重放计时）
    #    + `AC-50.11`（整片区域不可读时只丢该区域的日志）；`.9` 首批已具备。
    #    区间核验要求 `[ac_first, ac_last]` **逐条** `[x]`：这是**故意**的，
    #    它防的正是"挑着标 [x]、把没做的藏在区间外"。故 `ac_last = 11`；
    #    `AC-50.12` / `.13`（空窗口无操作、移交窗口边界）**本批不做**，
    #    在 `FREEZE.md` 里逐条登记为"未具备 / 留给下一批"。
    ac_last=11,
    # 测试二进制就是本包 AC 的证据源 ⇒ 要求逐条标记（阶段 3 会核对）
    ac_markers_required=True,
    # —— 本包定义的磁盘格式（日志区头记录 + 父日志条目）——
    format_header="stfs_journal_layout.h",
    format_constants={
        "STFS_JOURNAL_FORMAT_VERSION": "1",
        "STFS_JOURNAL_HEAD_PREFIX_BYTES": "80",
        "STFS_JOURNAL_ENTRY_AREA_OFFSET": "128",
        "STFS_JOURNAL_HEAD_CRC_TRAILER_BYTES": "4",
        "STFS_JOURNAL_PARENT_ENTRY_BYTES": "15",
        "STFS_JOURNAL_INDEX_ENTRY_BYTES": "12",
        "STFS_JOURNAL_LAYER_COUNT": "3",
        "STFS_JOURNAL_ISOLATION_MIN_CLUSTERS": "1",
        # W3：父日志条目 `type` 的**合法取值域**（三值）也是格式的一部分 ——
        # 90 的三态程序标记与它同值域（冷启动复读要能区分"未设置/显式普通/显式程序"）。
        "STFS_JOURNAL_ENTRY_TYPE_UNSET": "0",
        "STFS_JOURNAL_ENTRY_TYPE_NORMAL": "1",
        "STFS_JOURNAL_ENTRY_TYPE_PROGRAM": "2",
        # B9：`length_clusters` 由 u16 宽化为 u32（与子区 `log_clusters` 同宽）⇒
        # 一条父日志条目最多记 4294967295 簇（90 的 `AC-90.12` 落盘接线按它
        # fail-closed 判定"这段长期稳定区记得下吗"；旧的 65535 天花板取消）。
        "STFS_JOURNAL_ENTRY_MAX_LENGTH_CLUSTERS": "4294967295",
    },
    # 15 B 父日志条目与 80 B 头前缀的尺寸断言由头文件里的 STFS_STATIC_ASSERT 锁定
    struct_sizes=[
        ("stfs_journal_parent_entry_t", 15, "父日志条目"),
        ("stfs_journal_index_entry_t", 12, "通用索引条目"),
        ("stfs_journal_head_prefix_t", 80, "日志区头记录前缀"),
    ],
    # 尺寸锚定规范常量而非字面量（AC 与 README 都以常量为准）
    size_anchor=("stfs_journal_head_prefix_t", "STFS_JOURNAL_HEAD_PREFIX_BYTES"),
    # 本包特有的陈旧引用（全局黑名单见 stfs_pkg.DEFAULT_STALE）
    stale_tokens=(),
    meta_doc="50-日志体系与恢复/开发包.md",
)

if __name__ == "__main__":
    sys.exit(pkg.build_cli(SPEC, Path(__file__).resolve().parent))
